#include "test_framework.hpp"

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>

#include "petit/coastal/coastal_contour_tracker.hpp"
#include "petit/coastal/coastal_obstacle_avoidance.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/coastal_contour.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/image.hpp"
#include "petit/ort_session.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"

namespace fs = std::filesystem;

namespace {

// 构造确定性 1280x720 海岸帧：右侧为深蓝海面，左侧为暖色沙滩，紧贴水线附带一块暖棕近岸色块
// （用于验证 HSV segment_wooden_pier 会产生暖棕误报，但 coastal_seg.onnx 优先路径绝不能被 HSV 覆写）。
petit::Image make_beach_with_warm_brown_shore_patch_1280x720() {
    petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < 720; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < 1280; ++x) {
            std::uint8_t b = 152;
            std::uint8_t g = 186;
            std::uint8_t r = 212;
            if (x >= 720) {
                // 右侧开阔深海（低 R、高 B/G）
                b = 198;
                g = 132;
                r = 18;
            } else if (x >= 560 && x < 720 && y >= 150 && y < 380) {
                // 紧贴海面的暖棕岸边色块（落入 HSV day_wood: H~16, S~170, V~165, R-B=110）
                b = 55;
                g = 105;
                r = 165;
            }
            row[x * 3 + 0] = b;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = r;
        }
    }
    return img;
}

petit::Image make_solid_mask(int w, int h, std::uint8_t fill = 0) {
    return petit::Image(w, h, petit::PixelFormat::Gray8, fill);
}

void fill_mask_rect(petit::Image& mask, int x0, int y0, int x1, int y1, std::uint8_t val = 255) {
    const int cx0 = std::max(0, x0);
    const int cy0 = std::max(0, y0);
    const int cx1 = std::min(mask.width(), x1);
    const int cy1 = std::min(mask.height(), y1);
    for (int y = cy0; y < cy1; ++y) {
        std::uint8_t* row = mask.row(y);
        for (int x = cx0; x < cx1; ++x) {
            row[x] = val;
        }
    }
}

bool masks_equal_exact(const petit::ImageView& a, const petit::ImageView& b) {
    if (a.width() != b.width() || a.height() != b.height() || a.channels() != b.channels()) {
        return false;
    }
    const int w = a.width();
    const int h = a.height();
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* ra = a.row(y);
        const std::uint8_t* rb = b.row(y);
        for (int x = 0; x < w; ++x) {
            if ((ra[x] != 0) != (rb[x] != 0)) {
                return false;
            }
        }
    }
    return true;
}

fs::path resolve_repo_resource_dir() {
#ifdef PETIT_REPO_RESOURCE_DIR
    return fs::path(PETIT_REPO_RESOURCE_DIR);
#else
    return fs::path(__FILE__).parent_path().parent_path().parent_path() / "resource/resource";
#endif
}

} // namespace

// 1. 首条红灯用例：coastal_seg.onnx 优先管线零 HSV 覆写 + 同帧逐层对齐 + 显式禁用回退区分。
PETIT_TEST(v10_s3_onnx_pier_not_overridden_by_hsv_and_tight_shore_guidance) {
    const fs::path repo_res = resolve_repo_resource_dir();
    const fs::path seg_model = repo_res / "model/coastal/coastal_seg.onnx";
    EXPECT_TRUE(fs::is_regular_file(seg_model));
    EXPECT_TRUE(petit::OrtRuntime::instance().available());

    petit::CoastalSegmenterAI seg_ai;
    std::string load_err;
    EXPECT_TRUE(seg_ai.load(seg_model, 2, &load_err));
    EXPECT_TRUE(seg_ai.ready());

    petit::CoordMapper mapper(1280, 720);
    const petit::Image frame = make_beach_with_warm_brown_shore_patch_1280x720();

    // 先核对 CoastalSegmenterAI 原始推理元信息与原图坐标回映射。
    const auto raw_seg = seg_ai.segment(frame.view(), 320, 180, 0.50, 0.50);
    EXPECT_TRUE(raw_seg.has_value());
    EXPECT_TRUE(raw_seg->from_onnx);
    EXPECT_EQ(raw_seg->src_width, 1280);
    EXPECT_EQ(raw_seg->src_height, 720);
    EXPECT_EQ(raw_seg->grid_width, petit::CoastalSegmenterAI::kInputW);
    EXPECT_EQ(raw_seg->grid_height, petit::CoastalSegmenterAI::kInputH);
    EXPECT_TRUE(raw_seg->land_ratio >= 0.0 && raw_seg->land_ratio <= 1.0);
    EXPECT_TRUE(raw_seg->ocean_ratio + raw_seg->pier_ratio + raw_seg->land_ratio >= 0.99);

    const petit::Point src_center =
        petit::CoastalSegmenterAI::map_mask_point_to_source(159.5, 89.5, 320, 180, 1280, 720);
    EXPECT_NEAR(src_center.x, 640, 2);
    EXPECT_NEAR(src_center.y, 360, 2);

    // 构造理论基准：仅对 ONNX 输出施加手机 HUD 遮罩（严禁混入任何 HSV 码头/海面覆写）。
    const petit::Image hud_valid = petit::build_hud_valid_mask_small(320, 180, false, &mapper);
    petit::Image expected_ocean = raw_seg->ocean_mask.clone();
    petit::Image expected_pier = raw_seg->pier_mask.clone();
    for (int y = 0; y < 180; ++y) {
        const std::uint8_t* vr = hud_valid.row(y);
        std::uint8_t* orow = expected_ocean.row(y);
        std::uint8_t* prow = expected_pier.row(y);
        for (int x = 0; x < 320; ++x) {
            if (vr[x] == 0) {
                orow[x] = 0;
                prow[x] = 0;
            }
        }
    }

    // 验证纯 HSV 在同一帧的暖棕块上确实会检出假码头（从而确保以下 ONNX 断言具有真实鉴别力）。
    const petit::CoastalSceneSegment disabled_scene =
        petit::segment_coastal_scene(frame.view(), &seg_ai, &mapper, /*allow_onnx=*/false);
    EXPECT_FALSE(disabled_scene.used_coastal_seg_onnx);
    EXPECT_FALSE(disabled_scene.from_onnx);
    EXPECT_EQ(disabled_scene.fallback_reason, petit::CoastalSegFallbackReason::OnnxDisabled);
    EXPECT_TRUE(petit::count_nonzero(disabled_scene.pier_mask_small.view()) > 1000);

    // 未加载模型时返回 ModelNotReady。
    petit::CoastalSegmenterAI unloaded_seg;
    const petit::CoastalSceneSegment missing_scene =
        petit::segment_coastal_scene(frame.view(), &unloaded_seg, &mapper, /*allow_onnx=*/true);
    EXPECT_FALSE(missing_scene.used_coastal_seg_onnx);
    EXPECT_EQ(missing_scene.fallback_reason, petit::CoastalSegFallbackReason::ModelNotReady);

    // 启用 ONNX 主管线：必须 100% 信任模型自身海面/码头掩膜，逐像素一致，绝不被 HSV 覆写！
    const petit::CoastalSceneSegment onnx_scene =
        petit::segment_coastal_scene(frame.view(), &seg_ai, &mapper, /*allow_onnx=*/true);
    EXPECT_TRUE(onnx_scene.used_coastal_seg_onnx);
    EXPECT_TRUE(onnx_scene.from_onnx);
    EXPECT_TRUE(onnx_scene.ocean.from_onnx);
    EXPECT_EQ(onnx_scene.fallback_reason, petit::CoastalSegFallbackReason::None);
    EXPECT_TRUE(masks_equal_exact(onnx_scene.ocean.mask_small.view(), expected_ocean.view()));
    EXPECT_TRUE(masks_equal_exact(onnx_scene.pier_mask_small.view(), expected_pier.view()));

    // 接入紧贴海边观察器：零重复推理透出分割来源与贴海推荐偏移。
    petit::coastal::CoastalContourTracker tracker(petit::coastal::PatrolTrackerConfig::tight_shore());
    const auto dec = tracker.step_from_scene(onnx_scene, {}, petit::coastal::CoastalPatrolContext{}, &mapper);
    EXPECT_TRUE(dec.used_coastal_seg_onnx);
    EXPECT_EQ(dec.seg_fallback_reason, petit::CoastalSegFallbackReason::None);
    EXPECT_NEAR(dec.recommended_offset_px_720, 50.0, 1.0);
}

// 2. 同帧 ONNX vs HSV 严格 A/B 对比：暮色紫陆地帧中纯 HSV 回退会误报大面积假海面（>=14%），
//    而启用真实 coastal_seg.onnx 优先管线准确拒绝假海面（<3%）并输出明确丢海信号。
PETIT_TEST(v10_s3_onnx_vs_hsv_rejects_inland_false_ocean) {
    const fs::path repo_res = resolve_repo_resource_dir();
    const fs::path seg_model = repo_res / "model/coastal/coastal_seg.onnx";
    EXPECT_TRUE(fs::is_regular_file(seg_model));
    EXPECT_TRUE(petit::OrtRuntime::instance().available());

    petit::CoastalSegmenterAI seg_ai;
    EXPECT_TRUE(seg_ai.load(seg_model, 2));

    petit::CoordMapper mapper(1280, 720);
    // 构造纯 C++ PlumTwilight 会误判为大面积海面（>=14%）、但真实 coastal_seg.onnx 识别为内陆石砖地面的暮色内陆帧。
    petit::Image plum_land(1280, 720, petit::PixelFormat::BGR24, 0);
    plum_land.fill_bgr(90, 145, 200);
    for (int y = 180; y < 720; ++y) {
        for (int x = 0; x < 1280; ++x) {
            const int seam = ((x % 40 < 3) || (y % 28 < 3)) ? -14 : 0;
            plum_land.set_bgr(x, y,
                              static_cast<std::uint8_t>(84 + seam),
                              static_cast<std::uint8_t>(84 + seam),
                              static_cast<std::uint8_t>(116 + seam));
        }
    }

    // 显式关闭 ONNX（allow_onnx=false）：走 HSV 回退，记 OnnxDisabled 且产生假海面（验证 A/B 鉴别力）。
    const auto hsv_sc = petit::segment_coastal_scene(plum_land.view(), &seg_ai, &mapper, /*allow_onnx=*/false);
    EXPECT_FALSE(hsv_sc.used_coastal_seg_onnx);
    EXPECT_FALSE(hsv_sc.from_onnx);
    EXPECT_EQ(hsv_sc.fallback_reason, petit::CoastalSegFallbackReason::OnnxDisabled);
    EXPECT_TRUE(hsv_sc.ocean.ocean_ratio >= 0.14);

    // 启用 ONNX 主管线（allow_onnx=true）：真实调用 coastal_seg.onnx 拒绝假海面，绝非空壳或静默回退 HSV。
    const auto onnx_sc = petit::segment_coastal_scene(plum_land.view(), &seg_ai, &mapper, /*allow_onnx=*/true);
    EXPECT_TRUE(onnx_sc.used_coastal_seg_onnx);
    EXPECT_TRUE(onnx_sc.from_onnx);
    EXPECT_EQ(onnx_sc.fallback_reason, petit::CoastalSegFallbackReason::None);
    EXPECT_TRUE(onnx_sc.ocean.ocean_ratio < 0.03);

    petit::coastal::CoastalContourTracker tracker(petit::coastal::PatrolTrackerConfig::tight_shore());
    const auto dec = tracker.step_from_frame(plum_land.view(), &mapper, {}, &seg_ai, /*allow_onnx=*/true);
    EXPECT_TRUE(dec.used_coastal_seg_onnx);
    EXPECT_EQ(dec.seg_fallback_reason, petit::CoastalSegFallbackReason::None);
    EXPECT_TRUE(dec.ocean_lost);
    EXPECT_EQ(dec.ocean_lost_reason, petit::coastal::CoastalOceanLostReason::InlandNoWater);
    EXPECT_EQ(dec.boundary_alert, petit::coastal::CoastalBoundaryAlert::OceanLost);

    // step_from_frame 关闭 ONNX 时来源标记必须清晰切换为 OnnxDisabled，与 ONNX 路径行为可区分。
    tracker.reset();
    const auto fb_dec = tracker.step_from_frame(plum_land.view(), &mapper, {}, &seg_ai, /*allow_onnx=*/false);
    EXPECT_FALSE(fb_dec.used_coastal_seg_onnx);
    EXPECT_EQ(fb_dec.seg_fallback_reason, petit::CoastalSegFallbackReason::OnnxDisabled);
    EXPECT_FALSE(fb_dec.ocean_lost);
}

// 3. 紧贴海边偏移引导：直岸贴海（满推 >=95%）、偏离内陆向海收敛、靠近海边防踩水（左右对称）。
PETIT_TEST(v10_s3_tight_shore_straight_inland_convergence_and_no_wading) {
    const auto tight_cfg = petit::coastal::PatrolTrackerConfig::tight_shore();
    EXPECT_NEAR(tight_cfg.desired_offset_px_720, 50.0, 1e-6);
    EXPECT_NEAR(tight_cfg.legacy_offset_px_720, 50.0, 1e-6);
    EXPECT_TRUE(tight_cfg.walk_joystick_mag >= 0.95);
    EXPECT_TRUE(tight_cfg.sprint_joystick_mag >= 0.95);

    petit::coastal::CoastalPatrolContext ctx{};
    ctx.walking = true;

    // 3a. 右海直岸紧贴巡逻：右海从 x_small=173 (x_720=692，距角色 x=640 约 52px ≈ 50px)。
    {
        petit::Image ocean = make_solid_mask(320, 180, 0);
        fill_mask_rect(ocean, 173, 0, 320, 180, 255);
        petit::coastal::CoastalContourTracker tracker(tight_cfg);
        tracker.reset(petit::OceanSide::Right);

        const auto dec = tracker.step_from_masks(ocean.view(), {}, ctx);
        EXPECT_FALSE(dec.ocean_lost);
        EXPECT_TRUE(dec.used_contour_2d);
        EXPECT_FALSE(dec.need_pivot);
        EXPECT_FALSE(dec.too_close_to_water);
        EXPECT_FALSE(dec.should_converge_seaward);
        EXPECT_NEAR(dec.recommended_offset_px_720, 50.0, 1e-6);
        EXPECT_TRUE(std::abs(dec.target_heading_deg) <= 8.0);
        EXPECT_TRUE(dec.joystick_magnitude >= 0.95);
        EXPECT_TRUE(dec.walkable_corridor_width_px_720 >= 35.0);
    }

    // 3b. 右海偏离内陆（x_small=215 -> x_720=860，距角色 220px > 95px）：触发向海收敛引导。
    {
        petit::Image ocean = make_solid_mask(320, 180, 0);
        fill_mask_rect(ocean, 215, 0, 320, 180, 255);
        petit::coastal::CoastalContourTracker tracker(tight_cfg);
        tracker.reset(petit::OceanSide::Right);

        const auto dec = tracker.step_from_masks(ocean.view(), {}, ctx);
        EXPECT_FALSE(dec.ocean_lost);
        EXPECT_TRUE(dec.should_converge_seaward);
        EXPECT_FALSE(dec.too_close_to_water);
        EXPECT_TRUE(dec.inland_drift_px_720 > 100.0);
        EXPECT_TRUE(dec.target_heading_deg > 12.0); // 向右侧海面收敛
        EXPECT_TRUE(dec.recommended_move_angle_rad > -petit::VirtualJoystick::kPi * 0.5);
        EXPECT_EQ(dec.boundary_alert, petit::coastal::CoastalBoundaryAlert::DriftedInland);
    }

    // 3c. 右海过近水线防踩水（x_small=164 -> x_720=656，距角色仅 16px < 26px）：输出防踩水与向陆修正。
    {
        petit::Image ocean = make_solid_mask(320, 180, 0);
        fill_mask_rect(ocean, 164, 0, 320, 180, 255);
        petit::coastal::CoastalContourTracker tracker(tight_cfg);
        tracker.reset(petit::OceanSide::Right);

        const auto dec = tracker.step_from_masks(ocean.view(), {}, ctx);
        EXPECT_FALSE(dec.ocean_lost);
        EXPECT_TRUE(dec.too_close_to_water);
        EXPECT_FALSE(dec.should_converge_seaward);
        EXPECT_TRUE(dec.target_heading_deg < 0.0); // 向左侧内陆避水
        EXPECT_TRUE(dec.recommended_move_angle_rad < -petit::VirtualJoystick::kPi * 0.5);
        EXPECT_EQ(dec.boundary_alert, petit::coastal::CoastalBoundaryAlert::TooCloseToWater);
    }

    // 3d. 左海镜像对称：偏离内陆（x_small=105 -> x_720=420）向左海收敛；过近水线（x_small=156）向右陆避水。
    {
        petit::Image far_left = make_solid_mask(320, 180, 0);
        fill_mask_rect(far_left, 0, 0, 105, 180, 255);
        petit::coastal::CoastalContourTracker tracker(tight_cfg);
        tracker.reset(petit::OceanSide::Left);

        const auto dec = tracker.step_from_masks(far_left.view(), {}, ctx);
        EXPECT_TRUE(dec.should_converge_seaward);
        EXPECT_TRUE(dec.target_heading_deg < -12.0);
        EXPECT_TRUE(dec.recommended_move_angle_rad < -petit::VirtualJoystick::kPi * 0.5);

        petit::Image close_left = make_solid_mask(320, 180, 0);
        fill_mask_rect(close_left, 0, 0, 156, 180, 255);
        const auto dec_close = tracker.step_from_masks(close_left.view(), {}, ctx);
        EXPECT_TRUE(dec_close.too_close_to_water);
        EXPECT_TRUE(dec_close.target_heading_deg > 0.0);
        EXPECT_TRUE(dec_close.recommended_move_angle_rad > -petit::VirtualJoystick::kPi * 0.5);
    }
}

// 4. 凹湾与凸角急弯：90° 内凹海湾阻塞脚前走廊时强制原地向陆转向；凸角外折时向海贴岸顺沿。
PETIT_TEST(v10_s3_concave_bay_and_convex_cape_bends) {
    const auto tight_cfg = petit::coastal::PatrolTrackerConfig::tight_shore();
    petit::coastal::CoastalPatrolContext ctx{};
    ctx.walking = true;

    // 4a. 90° 内凹海湾：右侧是海 + 上半屏正前方走廊也被深水横封（y < 95 全水）。
    {
        petit::Image bay = make_solid_mask(320, 180, 0);
        fill_mask_rect(bay, 180, 0, 320, 180, 255);
        fill_mask_rect(bay, 80, 0, 320, 95, 255);

        petit::coastal::CoastalContourTracker tracker(tight_cfg);
        tracker.reset(petit::OceanSide::Right);
        const auto dec = tracker.step_from_masks(bay.view(), {}, ctx);
        EXPECT_FALSE(dec.ocean_lost);
        EXPECT_TRUE(dec.corridor_blocked_by_water);
        EXPECT_TRUE(dec.need_pivot);
        EXPECT_FALSE(dec.turning_seaward); // 向内陆（左）急转避开水墙
        EXPECT_TRUE(dec.camera_yaw_dx < 0);
    }

    // 4b. 外凸岬角（右海向右侧急折）：下半部岸线在 x=175，上半部急弯退至 x=265。
    {
        petit::Image cape = make_solid_mask(320, 180, 0);
        fill_mask_rect(cape, 175, 100, 320, 180, 255);
        fill_mask_rect(cape, 265, 0, 320, 100, 255);

        petit::coastal::CoastalContourTracker tracker(tight_cfg);
        tracker.reset(petit::OceanSide::Right);
        const auto dec = tracker.step_from_masks(cape.view(), {}, ctx);
        EXPECT_FALSE(dec.ocean_lost);
        EXPECT_TRUE(dec.used_contour_2d);
        EXPECT_TRUE(dec.target_heading_deg > 18.0); // 沿凸角向右海方向弯转贴岸
        EXPECT_TRUE(dec.camera_yaw_dx > 0);
    }
}

// 5. 码头栈桥禁区严格避让：绝不放宽阈值，禁区内停止疾跑、禁止向海收敛与提前交回巡逻；过后方残片不误锁。
PETIT_TEST(v10_s3_pier_no_go_zone_strict_avoidance_and_rear_clearance) {
    const auto tight_cfg = petit::coastal::PatrolTrackerConfig::tight_shore();
    petit::Image ocean = make_solid_mask(320, 180, 0);
    fill_mask_rect(ocean, 185, 0, 320, 180, 255);

    // 5a. 前方正中及脚前大面积木码头（320x180 中 70x55 = 3850px -> 720p 61600px >> 16000px 阈值）。
    petit::Image pier_front = make_solid_mask(320, 180, 0);
    fill_mask_rect(pier_front, 120, 42, 190, 97, 255);

    const petit::PierObstacleState pst = petit::analyze_pier_obstacle(pier_front.view());
    EXPECT_TRUE(pst.detected);
    EXPECT_TRUE(pst.blocking_center);
    EXPECT_TRUE(pst.in_no_go_zone);
    EXPECT_TRUE(pst.side_front_px >= 40000);
    EXPECT_TRUE(petit::is_pier_in_side_front(pst));

    petit::CoastalSceneSegment sc{};
    sc.used_coastal_seg_onnx = true;
    sc.from_onnx = true;
    sc.fallback_reason = petit::CoastalSegFallbackReason::None;
    sc.ocean.mask_small = ocean.clone();
    sc.ocean.ocean_ratio = static_cast<double>(petit::count_nonzero(ocean.view())) / (320.0 * 180.0);
    sc.pier_mask_small = pier_front.clone();
    sc.pier_ratio = static_cast<double>(petit::count_nonzero(pier_front.view())) / (320.0 * 180.0);

    petit::coastal::CoastalContourTracker tracker(tight_cfg);
    tracker.reset(petit::OceanSide::Right);
    petit::coastal::CoastalPatrolContext ctx{};
    ctx.walking = true;

    const auto dec = tracker.step_from_scene(sc, ocean.view(), ctx);
    EXPECT_TRUE(dec.pier_in_no_go_zone);
    EXPECT_TRUE(dec.pier.in_no_go_zone);
    EXPECT_FALSE(dec.sprinting);
    EXPECT_FALSE(dec.should_converge_seaward);
    EXPECT_EQ(dec.boundary_alert, petit::coastal::CoastalBoundaryAlert::PierNoGoZone);
    // 推荐移动角必须指向左侧内陆（避开右侧海与正前方码头），cos(angle) < -0.5
    EXPECT_TRUE(std::cos(dec.recommended_move_angle_rad) < -0.5);

    // 即使 already_passed_apex=true，只要仍处于码头禁区，绝不允许提前 HandedOffToPatrol！
    const auto bypass_step = petit::coastal::compute_mask_pier_bypass_step(
        petit::OceanSide::Right, pst, dec.coast, /*already_passed_apex=*/true, 1.0);
    EXPECT_TRUE(bypass_step.stage != petit::coastal::MaskPierBypassStage::HandedOffToPatrol);

    // 5b. 码头已完全退至角色脚后方 (y >= 128 -> y_720 >= 512 > 460)：side_front_px == 0，不再误锁侧前方。
    petit::Image pier_rear = make_solid_mask(320, 180, 0);
    fill_mask_rect(pier_rear, 170, 128, 225, 168, 255);
    const petit::PierObstacleState pst_rear = petit::analyze_pier_obstacle(pier_rear.view());
    EXPECT_FALSE(pst_rear.detected);
    EXPECT_FALSE(pst_rear.in_no_go_zone);
    EXPECT_EQ(pst_rear.side_front_px, 0);
    EXPECT_FALSE(petit::is_pier_in_side_front(pst_rear));
}

// 6. 内陆草地/雪地防越界与正常暖沙滩免误伤。
PETIT_TEST(v10_s3_inland_grass_snow_boundary_guard_and_beach_exemption) {
    petit::CoordMapper mapper(1280, 720);
    const auto tight_cfg = petit::coastal::PatrolTrackerConfig::tight_shore();

    // 6a. 偏离内陆的绿草地 + 极窄远侧海面 -> 触发内陆草地防越界告警与绕障中止。
    {
        petit::Image grass_edge(1280, 720, petit::PixelFormat::BGR24, 0);
        grass_edge.fill_bgr(38, 145, 52); // 绿草地
        grass_edge.fill_rect_bgr({1080, 0, 200, 720}, 205, 130, 15); // 仅极右侧留一小条深海

        const auto sc = petit::segment_coastal_scene(grass_edge.view(), nullptr, &mapper, false);
        EXPECT_TRUE(sc.inland_grass_ratio >= 0.45);
        petit::coastal::CoastalContourTracker tracker(tight_cfg);
        tracker.reset(petit::OceanSide::Right);
        const auto dec = tracker.step_from_scene(sc, {}, {}, &mapper);
        EXPECT_TRUE(dec.inland_boundary_risk);
        EXPECT_TRUE(petit::coastal::is_inland_boundary_exceeded(sc, dec.ocean_ratio, 0.12));
    }

    // 6b. 偏离内陆的亮白冷雪地 + 无海 -> 触发雪地防越界告警。
    {
        petit::Image snow_land(1280, 720, petit::PixelFormat::BGR24, 0);
        snow_land.fill_bgr(232, 225, 220); // 亮白冷雪地

        const auto sc = petit::segment_coastal_scene(snow_land.view(), nullptr, &mapper, false);
        EXPECT_TRUE(sc.inland_snow_ratio >= 0.65);
        EXPECT_TRUE(petit::coastal::is_inland_boundary_exceeded(sc, sc.ocean.ocean_ratio, 0.12));
    }

    // 6c. 正常暖沙滩 + 清晰右海 -> 沙滩占比高、无草无雪，绝不误报内陆越界。
    {
        petit::Image warm_beach(1280, 720, petit::PixelFormat::BGR24, 0);
        warm_beach.fill_bgr(142, 178, 208); // 暖干沙滩
        warm_beach.fill_rect_bgr({700, 0, 580, 720}, 200, 130, 18); // 清晰右海

        const auto sc = petit::segment_coastal_scene(warm_beach.view(), nullptr, &mapper, false);
        EXPECT_TRUE(sc.beach_sand_ratio >= 0.50);
        EXPECT_TRUE(sc.inland_grass_ratio < 0.05);
        EXPECT_TRUE(sc.inland_snow_ratio < 0.05);

        petit::coastal::CoastalContourTracker tracker(tight_cfg);
        tracker.reset(petit::OceanSide::Right);
        const auto dec = tracker.step_from_scene(sc, {}, {}, &mapper);
        EXPECT_FALSE(dec.ocean_lost);
        EXPECT_FALSE(dec.inland_boundary_risk);
        EXPECT_FALSE(petit::coastal::is_inland_boundary_exceeded(sc, dec.ocean_ratio, 0.12));
    }
}

// 7. 丢海分级判定：纯内陆无水 3 拍确认触发原地扫海；远海地平线可见区分可直行贴海；重见海面清零计数。
PETIT_TEST(v10_s3_ocean_lost_streak_horizon_and_recovery) {
    const auto tight_cfg = petit::coastal::PatrolTrackerConfig::tight_shore();
    petit::coastal::CoastalContourTracker tracker(tight_cfg);
    tracker.reset(petit::OceanSide::Right);

    petit::CoastalSceneSegment empty_inland{};
    empty_inland.ocean.mask_small = make_solid_mask(320, 180, 0);
    empty_inland.pier_mask_small = make_solid_mask(320, 180, 0);
    empty_inland.inland_grass_ratio = 0.65;
    empty_inland.beach_sand_ratio = 0.02;

    for (int tick = 1; tick <= 3; ++tick) {
        const auto dec = tracker.step_from_scene(empty_inland, empty_inland.ocean.mask_small.view(), {});
        EXPECT_TRUE(dec.ocean_lost);
        EXPECT_EQ(dec.ocean_lost_streak, tick);
        EXPECT_EQ(dec.ocean_lost_confirmed, tick >= 3);
        EXPECT_FALSE(dec.horizon_ocean_visible);
        EXPECT_EQ(dec.ocean_lost_reason, petit::coastal::CoastalOceanLostReason::InlandNoWater);
        EXPECT_EQ(dec.boundary_alert, petit::coastal::CoastalBoundaryAlert::OceanLost);
    }

    // 顶部地平线有远海（y=0..40, x=60..260 -> horizon_ocean_ratio >> 0.08，但整帧总占比仅 ~2.5% < 3%）：
    // 仍标丢海，但明确区分 HorizonOnlyInlandDrift 供先直行贴海。
    petit::CoastalSceneSegment horizon_sc{};
    horizon_sc.ocean.mask_small = make_solid_mask(320, 180, 0);
    fill_mask_rect(horizon_sc.ocean.mask_small, 70, 0, 250, 8, 255); // 180*8 = 1440px ≈ 2.5% (<3%), horizon 带 ~11%
    horizon_sc.pier_mask_small = make_solid_mask(320, 180, 0);
    horizon_sc.beach_sand_ratio = 0.60;

    const auto h_dec = tracker.step_from_scene(horizon_sc, horizon_sc.ocean.mask_small.view(), {});
    EXPECT_TRUE(h_dec.ocean_lost);
    EXPECT_TRUE(h_dec.horizon_ocean_visible);
    EXPECT_EQ(h_dec.ocean_lost_reason, petit::coastal::CoastalOceanLostReason::HorizonOnlyInlandDrift);

    // 重新锁定海面后丢海计数清零。
    petit::CoastalSceneSegment recovered{};
    recovered.ocean.mask_small = make_solid_mask(320, 180, 0);
    fill_mask_rect(recovered.ocean.mask_small, 175, 0, 320, 180, 255);
    recovered.pier_mask_small = make_solid_mask(320, 180, 0);
    recovered.beach_sand_ratio = 0.55;

    const auto ok_dec = tracker.step_from_scene(recovered, recovered.ocean.mask_small.view(), {});
    EXPECT_FALSE(ok_dec.ocean_lost);
    EXPECT_EQ(ok_dec.ocean_lost_streak, 0);
    EXPECT_FALSE(ok_dec.ocean_lost_confirmed);
    EXPECT_EQ(ok_dec.ocean_lost_reason, petit::coastal::CoastalOceanLostReason::None);
}

// 8. step_from_scene 空 steer_mask 时自动施加手机 HUD 遮罩，剔除左下摇杆假海面。
PETIT_TEST(v10_s3_step_from_scene_auto_hud_mask_contract) {
    petit::CoordMapper mapper(1280, 720);
    petit::CoastalSceneSegment sc{};
    sc.used_coastal_seg_onnx = true;
    sc.from_onnx = true;
    sc.fallback_reason = petit::CoastalSegFallbackReason::None;
    sc.ocean.mask_small = make_solid_mask(320, 180, 0);
    sc.pier_mask_small = make_solid_mask(320, 180, 0);
    // 仅在左下摇杆 HUD 屏蔽区 (x<95, y>110) 注入假海面，合法区零海面。
    fill_mask_rect(sc.ocean.mask_small, 5, 115, 90, 178, 255);

    petit::coastal::CoastalContourTracker tracker(petit::coastal::PatrolTrackerConfig::tight_shore());
    const auto dec = tracker.step_from_scene(sc, {}, {}, &mapper);
    EXPECT_TRUE(dec.ocean_lost);
    EXPECT_EQ(dec.ocean_side, petit::OceanSide::None);
    EXPECT_NEAR(dec.ocean_ratio, 0.0, 1e-6);
}

// 9. [09-I] CoastalContourTracker 直道疾跑严格依赖 walking=true（防 prev_tick_walked 清零后恒 false）。
PETIT_TEST(v10_09i_coastal_tracker_walking_true_straight_sprint_gate) {
    const auto tight_cfg = petit::coastal::PatrolTrackerConfig::tight_shore();
    petit::Image straight_ocean = make_solid_mask(320, 180, 0);
    // 右海直岸（x_small=180 -> x_720=720，距角色 80px，走廊占水 0.10<0.18，航向角 <12°）。
    fill_mask_rect(straight_ocean, 180, 0, 320, 180, 255);

    // 9a. 2D 等高线模式：walking=false 时即使连续 7 拍直道也恒定禁止疾跑且摇杆幅值为 0。
    {
        petit::coastal::CoastalContourTracker tracker(tight_cfg);
        tracker.reset(petit::OceanSide::Right);
        petit::coastal::CoastalPatrolContext ctx{};
        ctx.walking = false;
        for (int tick = 1; tick <= 7; ++tick) {
            const auto dec = tracker.step_from_masks(straight_ocean.view(), {}, ctx);
            EXPECT_FALSE(dec.ocean_lost);
            EXPECT_TRUE(dec.used_contour_2d);
            EXPECT_EQ(dec.straight_patrol_ticks, tick);
            EXPECT_FALSE(dec.sprinting);
            EXPECT_NEAR(dec.joystick_magnitude, 0.0, 1e-6);
        }
    }

    // 9b. 2D 等高线模式：walking=true 时前 4 拍蓄势，第 5 拍起激活直道智能疾跑；
    //     一旦 walking 切回 false 或出现鱼影候选立即退跑。
    {
        petit::coastal::CoastalContourTracker tracker(tight_cfg);
        tracker.reset(petit::OceanSide::Right);
        petit::coastal::CoastalPatrolContext ctx{};
        ctx.walking = true;
        for (int tick = 1; tick <= 6; ++tick) {
            const auto dec = tracker.step_from_masks(straight_ocean.view(), {}, ctx);
            EXPECT_FALSE(dec.ocean_lost);
            EXPECT_TRUE(dec.used_contour_2d);
            EXPECT_EQ(dec.straight_patrol_ticks, tick);
            EXPECT_EQ(dec.sprinting, tick >= 5);
            EXPECT_TRUE(dec.joystick_magnitude >= 0.95);
        }

        ctx.has_fish_candidate = true;
        const auto fish_dec = tracker.step_from_masks(straight_ocean.view(), {}, ctx);
        EXPECT_FALSE(fish_dec.sprinting);

        ctx.has_fish_candidate = false;
        ctx.walking = false;
        const auto stop_dec = tracker.step_from_masks(straight_ocean.view(), {}, ctx);
        EXPECT_FALSE(stop_dec.sprinting);
        EXPECT_NEAR(stop_dec.joystick_magnitude, 0.0, 1e-6);
    }

    // 9c. Legacy 1D 模式：walking=true 在第 3 拍激活直道疾跑，walking=false 始终为 false。
    {
        auto legacy_cfg = tight_cfg;
        legacy_cfg.use_contour_2d = false;
        petit::coastal::CoastalContourTracker tracker(legacy_cfg);
        tracker.reset(petit::OceanSide::Right);
        petit::coastal::CoastalPatrolContext ctx{};
        ctx.walking = false;
        for (int tick = 1; tick <= 4; ++tick) {
            const auto dec = tracker.step_from_masks(straight_ocean.view(), {}, ctx);
            EXPECT_FALSE(dec.sprinting);
        }
        tracker.reset(petit::OceanSide::Right);
        ctx.walking = true;
        for (int tick = 1; tick <= 4; ++tick) {
            const auto dec = tracker.step_from_masks(straight_ocean.view(), {}, ctx);
            EXPECT_FALSE(dec.used_contour_2d);
            EXPECT_EQ(dec.sprinting, tick >= 3);
        }
    }
}

// 10. [02-30] 20:9 宽屏（2400x1080, scale=1.5, cx_mid=1200）海鱼初筛必须以安全区中心折算横向偏移，
//     精准剔除脚后跟正后方鱼影（cx=1200, cy_720=500），同时保留左侧海面鱼影（cx=960 -> fx_720=640, cy_720=500）。
PETIT_TEST(v10_0230_widescreen_20_9_fish_prefilter_uses_safe_center) {
    struct TestClock final : public petit::IClock {
        double t = 100.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override {
            if (s > 0.0) t += s;
        }
    };
    struct NullTouch final : public petit::ITouchBackend {
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
    };
    struct IdleHud final : public petit::IHudProbe {
        bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
        bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
    };
    struct RepeatingFrame final : public petit::IFrameSource {
        petit::Image img;
        int calls = 0;
        explicit RepeatingFrame(petit::Image f) : img(std::move(f)) {}
        petit::Result<petit::Image> capture() override {
            ++calls;
            return petit::Result<petit::Image>::success(img.clone());
        }
    };

    const fs::path preset_720 = fs::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(fs::exists(preset_720));

    // 20:9 2400x1080: scale=1.5, safe_rect={0,0,2400,1080}, cx_mid_pre=1200.0。
    petit::CoordMapper mapper(2400, 1080);
    EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());
    EXPECT_NEAR(mapper.scale(), 1.5, 1e-6);

    // 构造带左海面与指定像素坐标深暗鱼影的 20:9 帧（x < ocean_right_x 为深蓝海，右侧为暖沙滩）。
    auto make_widescreen_fish_frame = [](int ocean_right_x, int fish_cx, int fish_cy) {
        petit::Image img(2400, 1080, petit::PixelFormat::BGR24, 0);
        for (int y = 0; y < 1080; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 2400; ++x) {
                if (x < ocean_right_x) {
                    row[x * 3 + 0] = 204;
                    row[x * 3 + 1] = 132;
                    row[x * 3 + 2] = 22;
                } else {
                    row[x * 3 + 0] = 152;
                    row[x * 3 + 1] = 186;
                    row[x * 3 + 2] = 212;
                }
            }
        }
        // 在指定位置绘制暗蓝鱼影（触发 m_dark 主分支：H≈112, 高对比度且 320x180 面积落入合法区间）。
        const int rx = 72;
        const int ry = 36;
        for (int y = std::max(0, fish_cy - ry); y <= std::min(1079, fish_cy + ry); ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = std::max(0, fish_cx - rx); x <= std::min(2399, fish_cx + rx); ++x) {
                const double nx = static_cast<double>(x - fish_cx) / static_cast<double>(rx);
                const double ny = static_cast<double>(y - fish_cy) / static_cast<double>(ry);
                if (nx * nx + ny * ny <= 1.0) {
                    row[x * 3 + 0] = 115;
                    row[x * 3 + 1] = 38;
                    row[x * 3 + 2] = 12;
                }
            }
        }
        return img;
    };

    auto run_probe = [&](const petit::Image& frame) {
        TestClock clk;
        NullTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        IdleHud hud;
        RepeatingFrame src(frame);
        petit::VisionBundle vb;
        petit::Image bobber_tpl(24, 24, petit::PixelFormat::BGR24, 220);
        vb.bobber.set_templates(bobber_tpl, {});

        petit::TaskContext ctx{};
        ctx.frames = &src;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vb;
        ctx.is_stopping = [&]() { return src.calls >= 4; };

        return petit::run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":false,"use_map":false,"use_onnx":false,"sprint_mode":"off","shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":1.0})");
    };

    // 10a. 正中脚后跟盲区：cx=1200 (|1200-1200|/1.5 = 0 < 140), cy=750 (cy_720=500 > 465)。
    //      原始检测必见鱼影，但 20:9 中线初筛必须剔除，避免旧公式 |800-640|=160 或混用坐标 |800-1200|=400 放行。
    {
        const petit::Image center_behind = make_widescreen_fish_frame(/*ocean_right_x=*/1360, /*fish_cx=*/1200, /*fish_cy=*/750);
        const auto sc = petit::segment_coastal_scene(center_behind.view(), nullptr, &mapper, false);
        const auto raw_fishes = petit::detect_fish_shadows(
            center_behind.view(), mapper, &sc.ocean, nullptr, false, std::nullopt, "all", nullptr, {});
        EXPECT_TRUE(!raw_fishes.empty());
        EXPECT_NEAR(raw_fishes.front().cx, 1200, 18);
        EXPECT_NEAR(raw_fishes.front().cy, 750, 18);

        const auto res = run_probe(center_behind);
        EXPECT_EQ(res.fish_sighted, 0);
    }

    // 10b. 左侧海面近岸鱼影：cx=960 (fx_720=640, 但 |960-1200|/1.5 = 160 >= 140), cy=750 (cy_720=500 <= 555)。
    //      旧公式 |640-640|=0 会误判为脚后跟并剔除；修复后必须放行并计入 fish_sighted。
    {
        const petit::Image left_side = make_widescreen_fish_frame(/*ocean_right_x=*/1140, /*fish_cx=*/960, /*fish_cy=*/750);
        const auto sc = petit::segment_coastal_scene(left_side.view(), nullptr, &mapper, false);
        const auto raw_fishes = petit::detect_fish_shadows(
            left_side.view(), mapper, &sc.ocean, nullptr, false, std::nullopt, "all", nullptr, {});
        EXPECT_TRUE(!raw_fishes.empty());
        EXPECT_NEAR(raw_fishes.front().cx, 960, 18);
        EXPECT_NEAR(raw_fishes.front().cy, 750, 18);

        const auto res = run_probe(left_side);
        EXPECT_TRUE(res.fish_sighted >= 1);
    }

    // 10c. 20:9 底边 UI 剔除区：cx=960 (侧海面), cy=846 (cy_720=564 > 555) 必须剔除。
    {
        const petit::Image bottom_ui = make_widescreen_fish_frame(/*ocean_right_x=*/1140, /*fish_cx=*/960, /*fish_cy=*/846);
        const auto res = run_probe(bottom_ui);
        EXPECT_EQ(res.fish_sighted, 0);
    }
}
