#include "petit/grid_diff_localizer.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

#include "petit/image.hpp"

namespace {

int g_failures = 0;

void expect_true(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

void expect_near(double got, double want, double eps, const char* msg) {
    if (!std::isfinite(got) || std::abs(got - want) > eps) {
        std::cerr << "[FAIL] " << msg << " got=" << got << " want=" << want << " eps=" << eps << "\n";
        ++g_failures;
    }
}

// 构造含复杂静物纹理（雪地/草地/建筑块）的 720p 基础底图，验证 grid-plain 差分严格相消静物背景。
petit::Image make_textured_plain_720p() {
    constexpr int kW = 1280;
    constexpr int kH = 720;
    petit::Image img(kW, kH, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < kH; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < kW; ++x) {
            const int b = 70 + ((x * 5 + y * 3) % 80);
            const int g = 100 + ((x * 7 + y * 11) % 60);
            const int r = 65 + ((x * 13 + y * 7) % 75);
            row[x * 3 + 0] = static_cast<std::uint8_t>(b);
            row[x * 3 + 1] = static_cast<std::uint8_t>(g);
            row[x * 3 + 2] = static_cast<std::uint8_t>(r);
        }
    }
    img.fill_rect_bgr({220, 180, 120, 90}, 215, 220, 225);
    img.fill_rect_bgr({760, 280, 140, 110}, 180, 160, 140);
    return img;
}

// 在 plain 上按梯形透视模型叠加 16x16 绿色加载网格线，同时在右上角屏蔽区内注入干扰绿块验证遮蔽有效。
petit::Image overlay_synthetic_green_grid(const petit::Image& plain,
                                          double x_left_mid,
                                          double x_step_mid,
                                          double slope_per_x_px_per_y,
                                          double y0_px,
                                          double y_step_px) {
    petit::Image grid = plain.clone();
    const int fw = grid.width();
    const int fh = grid.height();
    const double mid_y = 0.5 * (static_cast<double>(fh) * 0.076 + static_cast<double>(fh) * 0.743);
    const double mid_x = static_cast<double>(fw) * 0.50;

    auto blend_green = [&](int x, int y, double weight) {
        if (x < 0 || x >= fw || y < 0 || y >= fh || weight <= 0.0) {
            return;
        }
        std::uint8_t* p = grid.ptr(x, y);
        const int b = std::max(0, static_cast<int>(p[0]) - static_cast<int>(std::lround(35.0 * weight)));
        const int g = std::min(255, static_cast<int>(p[1]) + static_cast<int>(std::lround(95.0 * weight)));
        const int r = std::max(0, static_cast<int>(p[2]) - static_cast<int>(std::lround(35.0 * weight)));
        p[0] = static_cast<std::uint8_t>(b);
        p[1] = static_cast<std::uint8_t>(g);
        p[2] = static_cast<std::uint8_t>(r);
    };

    // 绘制 4 条带透视梯形斜率的 16 格绿色竖线（向画面顶部汇聚，对称高斯亚像素截面）。
    for (int k = 0; k < 4; ++k) {
        const double x_m = x_left_mid + static_cast<double>(k) * x_step_mid;
        const double slope = (x_m - mid_x) * slope_per_x_px_per_y;
        for (int y = 55; y < 535; ++y) {
            const double xf = x_m + slope * (static_cast<double>(y) - mid_y);
            const int xc = static_cast<int>(std::lround(xf));
            for (int dx = -2; dx <= 2; ++dx) {
                const int xi = xc + dx;
                const double dist = static_cast<double>(xi) - xf;
                blend_green(xi, y, std::exp(-0.5 * dist * dist));
            }
        }
    }

    // 绘制 2 条 16 格绿色横线（对称高斯亚像素截面）。
    for (int k = 0; k < 2; ++k) {
        const double yf = y0_px + static_cast<double>(k) * y_step_px;
        const int yc = static_cast<int>(std::lround(yf));
        for (int x = 118; x < 1242; ++x) {
            for (int dy = -2; dy <= 2; ++dy) {
                const int yi = yc + dy;
                const double dist = static_cast<double>(yi) - yf;
                blend_green(x, yi, std::exp(-0.5 * dist * dist));
            }
        }
    }

    // 在右上角开关区域 [0.742..0.973] x [0.076..0.132] 注入高亮绿块，验证被 ROI 遮蔽不干扰拟合。
    grid.fill_rect_bgr({980, 62, 180, 26}, 10, 255, 10);
    return grid;
}

void test_constants() {
    using namespace petit::nav;
    expect_near(kElevationParallaxCellsPerLayer, 0.765, 1e-12, "kElevationParallaxCellsPerLayer");
    expect_near(kPhaseLockParallaxCellsPerLayer, 0.883, 1e-12, "kPhaseLockParallaxCellsPerLayer");
    expect_near(kPhaseLockNameplateFootDyNorm, 43.1 / 720.0, 1e-12, "kPhaseLockNameplateFootDyNorm");
    expect_near(kPhaseLockNameplateRowOffsetCells, 2.553, 1e-12, "kPhaseLockNameplateRowOffsetCells");
    expect_near(kLevelM, 0.60, 1e-12, "kLevelM");
    expect_near(kWalkStepTolM, 0.33, 1e-12, "kWalkStepTolM");
    expect_near(kStepDownFreeM, 0.33, 1e-12, "kStepDownFreeM");
    expect_near(kJumpUpMaxM, 0.93, 1e-12, "kJumpUpMaxM");
    expect_near(kJumpDownMaxM, 1.53, 1e-12, "kJumpDownMaxM");
    expect_true(kJumpRulesVersion == 2, "kJumpRulesVersion == 2");
    expect_near(kStepRootMotionM, 1.228, 1e-12, "kStepRootMotionM");
    expect_near(kStepPostJumpHoldS, 0.20, 1e-12, "kStepPostJumpHoldS");
    expect_near(kStepLandingSettleS, 0.80, 1e-12, "kStepLandingSettleS");
    expect_near(kWalkMps, 2.9924, 1e-12, "kWalkMps");
    expect_near(kSprintMps, 4.339, 1e-12, "kSprintMps");
}

void test_parallax_round_trip() {
    using namespace petit::nav;
    expect_true(elevation_tier_to_parallax_layer(0) == 0, "tier 0 -> layer 0");
    expect_true(elevation_tier_to_parallax_layer(1) == 0, "tier 1 -> layer 0");
    expect_true(elevation_tier_to_parallax_layer(2) == 1, "tier 2 -> layer 1");
    expect_true(elevation_tier_to_parallax_layer(3) == 2, "tier 3 -> layer 2");

    for (int layer = 0; layer <= 3; ++layer) {
        const double col = 64.25 + static_cast<double>(layer) * 3.1;
        const double row = 88.75 - static_cast<double>(layer) * 2.4;
        const GridPoint shifted = apply_elevation_parallax(col, row, static_cast<double>(layer));
        expect_near(shifted.col, col, 1e-9, "apply_elevation_parallax keeps col unchanged");
        expect_near(shifted.row, row - static_cast<double>(layer) * 0.765, 1e-9,
                    "apply_elevation_parallax shifts row north by 0.765*layer");

        const GridPoint restored = remove_elevation_parallax(shifted.col, shifted.row, static_cast<double>(layer));
        expect_near(restored.col, col, 1e-9, "parallax round-trip col");
        expect_near(restored.row, row, 1e-9, "parallax round-trip row");

        // 零全景实机回归视差系数 0.883 往返精度同样严格无损。
        const GridPoint shifted_pl = apply_elevation_parallax(
            col, row, static_cast<double>(layer), kPhaseLockParallaxCellsPerLayer);
        const GridPoint restored_pl = remove_elevation_parallax(
            shifted_pl.col, shifted_pl.row, static_cast<double>(layer), kPhaseLockParallaxCellsPerLayer);
        expect_near(restored_pl.row, row, 1e-9, "phase-lock parallax coeff 0.883 round-trip");
    }

    // 负层号钳位至 0，不产生反向视差。
    const GridPoint neg_layer = apply_elevation_parallax(10.0, 20.0, -2.0);
    expect_near(neg_layer.row, 20.0, 1e-9, "negative layer clamped to 0");
}

void test_synthetic_green_grid_phase_lock() {
    using namespace petit::nav;
    const petit::Image plain = make_textured_plain_720p();
    // 1280x720 合法 16 格周期：dx=260px (~0.203*1280 ∈ [0.165,0.245]*w), dy=232px (~0.322*720 ∈ [0.25,0.40]*h)。
    constexpr double kXLeftMid = 260.0;
    constexpr double kXStepMid = 260.0;
    constexpr double kSlopeFactor = 0.00018;
    constexpr double kY0Px = 158.0;
    constexpr double kYStepPx = 232.0;
    const petit::Image grid = overlay_synthetic_green_grid(
        plain, kXLeftMid, kXStepMid, kSlopeFactor, kY0Px, kYStepPx);

    // 无网格差异帧必须安全返回 nullopt。
    expect_true(!extract_green_grid_perspective_fit(plain.view(), plain.view()).has_value(),
                "identical plain/plain frames must return nullopt");

    // 锚点落在中间一对竖线 [520..780] 与两条横线 [158..390] 内。
    constexpr double kFw = 1280.0;
    constexpr double kFh = 720.0;
    const double mid_y = 0.5 * (kFh * 0.076 + kFh * 0.743);
    const double ay_px = 296.0;
    const double ax_px = 682.0;
    const UvPoint anchor_uv{ax_px / kFw, ay_px / kFh};

    const auto fit = extract_green_grid_perspective_fit(plain.view(), grid.view(), 16, anchor_uv);
    expect_true(fit.has_value(), "synthetic 16x16 green grid perspective fit must succeed");
    if (!fit.has_value()) {
        return;
    }

    // 计算该点在合成梯形模型中的真实亚块相位 (true_rel_col, true_rel_row)。
    const double x0_mid = kXLeftMid + kXStepMid;         // 520
    const double x1_mid = kXLeftMid + 2.0 * kXStepMid;   // 780
    const double s0 = (x0_mid - kFw * 0.5) * kSlopeFactor;
    const double s1 = (x1_mid - kFw * 0.5) * kSlopeFactor;
    const double x0_ay = x0_mid + s0 * (ay_px - mid_y);
    const double x1_ay = x1_mid + s1 * (ay_px - mid_y);
    const double x0_y1 = x0_mid + s0 * ((kY0Px + kYStepPx) - mid_y);
    const double x1_y1 = x1_mid + s1 * ((kY0Px + kYStepPx) - mid_y);
    const double true_rel_col = 16.0 * (ax_px - x0_ay) / (x1_ay - x0_ay);
    const double true_rel_row =
        16.0 * ((ay_px - kY0Px) / kYStepPx) * ((x1_y1 - x0_y1) / (x1_ay - x0_ay));

    const auto proj = fit->project(anchor_uv);
    expect_true(proj.has_value(), "perspective grid projection must succeed");
    if (proj.has_value()) {
        expect_near(proj->col, true_rel_col, 0.15, "projected sub-chunk col phase");
        expect_near(proj->row, true_rel_row, 0.15, "projected sub-chunk row phase");
    }

    // 端到端零全景相位锁：验证高程视差 (0.0m, 0.6m, 1.2m) + ±5.5 格先验扰动下的唯一整块解缠。
    const PhaseLockWorldGrid wg{208, 192, kLevelM, 16};
    for (double elev_m : {0.0, 0.6, 1.2}) {
        const double elev_layers = elev_m / wg.meters_per_cell;
        const double true_u = 48.0 + true_rel_col;
        const double true_v = 64.0 + std::fmod(true_rel_row + kPhaseLockParallaxCellsPerLayer * elev_layers + 1.0, 16.0);
        for (const GridPoint perturb : {GridPoint{0.0, 0.0}, GridPoint{5.5, -5.2}, GridPoint{-5.8, 4.9}}) {
            const GridPoint prior{true_u + perturb.col, true_v + perturb.row};
            const auto locked = resolve_phase_lock_without_atlas(
                plain.view(), grid.view(), anchor_uv, prior, wg, elev_m);
            expect_true(locked.has_value(), "resolve_phase_lock_without_atlas must succeed");
            if (locked.has_value()) {
                expect_true(locked->used_perspective_grid, "phase lock sets used_perspective_grid");
                expect_near(locked->point.col, true_u, 0.15, "phase lock unwrapped world col");
                expect_near(locked->point.row, true_v, 0.15, "phase lock unwrapped world row");
            }
        }
    }
}

void test_jump_rules_v2() {
    using namespace petit::nav;
    expect_true(needs_jump_edges_rebuild(1), "v1 cache must trigger rebuild under v2");
    expect_true(!needs_jump_edges_rebuild(2), "v2 cache does not require rebuild");

    // 逐边界验证 JUMP_RULES_VERSION = 2：|dh| <= 0.33 免跳，+0.33 < dh <= +0.93 上跳，-1.53 <= dh < -0.33 下跳。
    expect_true(classify_step_transition(0.0) == StepTransitionKind::FreeWalk, "dh=0.0 FreeWalk");
    expect_true(classify_step_transition(0.33) == StepTransitionKind::FreeWalk, "dh=+0.33 FreeWalk");
    expect_true(classify_step_transition(-0.33) == StepTransitionKind::FreeWalk, "dh=-0.33 FreeWalk");
    expect_true(classify_step_transition(0.60) == StepTransitionKind::JumpUp, "dh=+0.60 JumpUp");
    expect_true(classify_step_transition(0.93) == StepTransitionKind::JumpUp, "dh=+0.93 JumpUp");
    expect_true(classify_step_transition(0.94) == StepTransitionKind::Blocked, "dh=+0.94 Blocked");
    expect_true(classify_step_transition(1.20) == StepTransitionKind::Blocked, "dh=+1.20 Blocked");

    // 关键回归项：单层 0.60m 跌落（-0.60m）必须为显式 JumpDown，绝不可归类为 FreeWalk！
    expect_true(classify_step_transition(-0.60) == StepTransitionKind::JumpDown,
                "v2: -0.60m drop MUST require explicit JumpDown, NOT FreeWalk");
    expect_true(classify_step_transition(-1.20) == StepTransitionKind::JumpDown, "dh=-1.20 JumpDown");
    expect_true(classify_step_transition(-1.53) == StepTransitionKind::JumpDown, "dh=-1.53 JumpDown");
    expect_true(classify_step_transition(-1.54) == StepTransitionKind::Blocked, "dh=-1.54 Blocked");
    expect_true(classify_step_transition(std::numeric_limits<double>::quiet_NaN()) == StepTransitionKind::Blocked,
                "NaN height diff must be Blocked");

    // 4 格一维阶梯高程场：[0.0m, 0.6m, 1.8m, 0.0m] 验证 rebuild_terrain_jump_edges 生成精确跳边集合。
    // x=0(0.0) <-> x=1(0.6): 0->1 JumpUp(+0.6), 1->0 JumpDown(-0.6)
    // x=1(0.6) <-> x=2(1.8): 1->2 Blocked(+1.2), 2->1 JumpDown(-1.2)
    // x=2(1.8) <-> x=3(0.0): 2->3 Blocked(-1.8), 3->2 Blocked(+1.8)
    const std::vector<float> heights = {0.0f, 0.6f, 1.8f, 0.0f};
    const std::vector<std::uint8_t> walk = {1u, 1u, 1u, 1u};
    const TerrainJumpTable tbl = rebuild_terrain_jump_edges(4, 1, heights, walk, kLevelM, false);
    expect_true(tbl.rules_version == 2, "rebuilt table stamps rules_version=2");
    expect_true(tbl.up_count == 1, "exactly 1 JumpUp edge (0->1)");
    expect_true(tbl.down_count == 2, "exactly 2 JumpDown edges (1->0 single drop + 2->1 double drop)");

    auto has_edge = [&](int fx, int tx, StepTransitionKind k) {
        for (const auto& e : tbl.edges) {
            if (e.from_gx == fx && e.to_gx == tx && e.kind == k) {
                return true;
            }
        }
        return false;
    };
    expect_true(has_edge(0, 1, StepTransitionKind::JumpUp), "0->1 (+0.6m) JumpUp exists");
    expect_true(has_edge(1, 0, StepTransitionKind::JumpDown), "1->0 (-0.6m) explicit JumpDown exists");
    expect_true(has_edge(2, 1, StepTransitionKind::JumpDown), "2->1 (-1.2m) JumpDown exists");
    expect_true(!has_edge(1, 2, StepTransitionKind::JumpUp), "1->2 (+1.2m) must be blocked");
    expect_true(!has_edge(2, 3, StepTransitionKind::JumpDown), "2->3 (-1.8m) must be blocked");
}

void test_chord_kinematics_and_motion_verification() {
    using namespace petit::nav;

    // 1. 静止起步转向损耗（0..45=0.070, 90=0.260, 180=0.170）。
    expect_near(chord_turn_overhead_s(0.0, true), 0.070, 1e-9, "rest 0 deg");
    expect_near(chord_turn_overhead_s(45.0, true), 0.070, 1e-9, "rest 45 deg");
    expect_near(chord_turn_overhead_s(67.5, true), 0.165, 1e-9, "rest 67.5 deg interp");
    expect_near(chord_turn_overhead_s(90.0, true), 0.260, 1e-9, "rest 90 deg");
    expect_near(chord_turn_overhead_s(-90.0, true), 0.260, 1e-9, "rest -90 deg symmetry");
    expect_near(chord_turn_overhead_s(135.0, true), 0.215, 1e-9, "rest 135 deg interp");
    expect_near(chord_turn_overhead_s(180.0, true), 0.170, 1e-9, "rest 180 deg");

    // 2. 连续切弦转向损耗（<20=0, 20..65=0.035, 65..125=0.065, >125=0.110）。
    expect_near(chord_turn_overhead_s(0.0, false), 0.0, 1e-9, "cont 0 deg");
    expect_near(chord_turn_overhead_s(19.9, false), 0.0, 1e-9, "cont 19.9 deg");
    expect_near(chord_turn_overhead_s(20.0, false), 0.035, 1e-9, "cont 20 deg");
    expect_near(chord_turn_overhead_s(64.9, false), 0.035, 1e-9, "cont 64.9 deg");
    expect_near(chord_turn_overhead_s(65.0, false), 0.065, 1e-9, "cont 65 deg");
    expect_near(chord_turn_overhead_s(125.0, false), 0.065, 1e-9, "cont 125 deg");
    expect_near(chord_turn_overhead_s(126.0, false), 0.110, 1e-9, "cont 126 deg");
    expect_near(chord_turn_overhead_s(180.0, false), 0.110, 1e-9, "cont 180 deg");

    // 3. 弦段按键时长与距离互逆换算。
    const double hold_s = chord_hold_duration_s(6.0, kWalkMps, 90.0, true);
    expect_near(estimate_chord_distance_m(hold_s, kWalkMps, 90.0, true), 6.0, 1e-6,
                "chord duration/distance inverse");

    // 4. 自适应重探预算。
    expect_true(adaptive_reprobe_budget(3.0, true) == ReprobeBudget{28.0, 3.6}, "wide trimmed budget");
    expect_true(adaptive_reprobe_budget(2.5, false) == ReprobeBudget{20.0, 3.2}, "wide untrimmed budget");
    expect_true(adaptive_reprobe_budget(1.5, true) == ReprobeBudget{22.0, 3.2}, "medium trimmed budget");
    expect_true(adaptive_reprobe_budget(1.0, true) == ReprobeBudget{14.0, 2.2}, "narrow budget");

    // 5. 弦段运动证据终验：end_motion < 1.0 && dist >= 0.30 必须判 Blocked（即便 air_wall_free=true）。
    const auto static_blk = evaluate_chord_motion_evidence(0.35, 0.30, 12, 0.80, true);
    expect_true(static_blk.verdict == ChordMotionVerdict::Blocked,
                "end_motion < 1.0 && dist >= 0.30 must be Blocked");
    expect_true(static_blk.static_scene_detected && static_blk.stalled && !static_blk.observed_free_motion,
                "static blocked flags consistent");

    // 极短静止弦段（dist < 0.30）不得误报 VerifiedMotion，也不直接标 stalled。
    const auto static_short = evaluate_chord_motion_evidence(0.20, 0.25, 10, 0.50, true);
    expect_true(static_short.verdict == ChordMotionVerdict::Unverified,
                "static short chord (<0.30m) is Unverified");
    expect_true(static_short.static_scene_detected && !static_short.observed_free_motion && !static_short.stalled,
                "static short chord flags");

    // 空气墙 / 光流顶墙 / 贴墙侧滑均判 Blocked。
    const auto air_wall_blk = evaluate_chord_motion_evidence(4.0, 1.2, 8, 0.60, false);
    expect_true(air_wall_blk.verdict == ChordMotionVerdict::Blocked && air_wall_blk.stalled,
                "air_wall_free=false must be Blocked");
    const auto lk_stop = evaluate_chord_motion_evidence(3.5, 1.0, 8, 0.15, true, 0.10);
    expect_true(lk_stop.verdict == ChordMotionVerdict::Blocked && lk_stop.stalled,
                "low fwd+lat eta with >=6 inliers must be Blocked");
    const auto lk_slide = evaluate_chord_motion_evidence(3.5, 1.0, 8, 0.45, true, 0.35);
    expect_true(lk_slide.verdict == ChordMotionVerdict::Blocked && lk_slide.stalled,
                "lateral wall slide must be Blocked");

    // 真实有效前向移动。
    const auto verified = evaluate_chord_motion_evidence(5.2, 1.8, 9, 0.78, true, 0.05);
    expect_true(verified.verdict == ChordMotionVerdict::VerifiedMotion && verified.observed_free_motion && !verified.stalled,
                "real forward motion must be VerifiedMotion");

    // 低纹理场景未满足内点数门槛 -> Unverified。
    const auto low_tex = evaluate_chord_motion_evidence(3.0, 1.0, 2, 0.0, true);
    expect_true(low_tex.verdict == ChordMotionVerdict::Unverified && !low_tex.stalled && !low_tex.observed_free_motion,
                "low texture with <4 inliers is Unverified");
}

void test_pr1896_row_turn_consensus() {
    using namespace petit::nav;
    constexpr int kTileH = 400; // 0.57 * 400 = 228.0 px

    // 1. 正常 >=2 独立双侧瓦片在 9.0px 容差内达成一致且 |dy| <= 0.57*h。
    {
        const std::vector<RowTurnOverlapSample> samples = {
            {0, 10, 1.0, -162.0, 0.55},
            {1, 11, -0.5, -166.0, 0.62},
            {2, 12, 0.0, -164.0, 0.48},
        };
        const auto res = evaluate_row_turn_consensus(samples, kTileH);
        expect_true(res.ok && res.status == RowTurnConsensusStatus::Accepted,
                    "3 independent consistent votes must be Accepted");
        expect_near(res.dy_px, -164.0, 1e-6, "consensus median dy_px");
        expect_true(res.support_count == 3 && res.distinct_below_tiles == 3 && res.distinct_above_tiles == 3,
                    "support and distinct tile counts");
        expect_true(!res.exceeded_max_dy, "within 0.57*h must not set exceeded_max_dy");
    }

    // 2. 弱峰（peak < 0.31）过滤导致有效投票不足 -> InsufficientSupport。
    {
        const std::vector<RowTurnOverlapSample> samples = {
            {0, 10, 0.0, -150.0, 0.50},
            {1, 11, 0.0, -151.0, 0.30}, // < 0.31
        };
        const auto res = evaluate_row_turn_consensus(samples, kTileH);
        expect_true(!res.ok && res.status == RowTurnConsensusStatus::InsufficientSupport,
                    "peak < 0.31 must be filtered out");
    }

    // 3. 复用同一侧瓦片（非独立瓦片）必须被拒绝 -> InsufficientSupport。
    {
        const std::vector<RowTurnOverlapSample> samples = {
            {0, 10, 0.0, -150.0, 0.60},
            {0, 11, 0.0, -152.0, 0.62}, // 同一个 below_tile_id=0
        };
        const auto res = evaluate_row_turn_consensus(samples, kTileH);
        expect_true(!res.ok && res.status == RowTurnConsensusStatus::InsufficientSupport,
                    "non-independent below_tile_id must be rejected");
    }

    // 4. 双端独立重叠差异 > 9.0px -> Conflict。
    {
        const std::vector<RowTurnOverlapSample> samples = {
            {0, 10, 0.0, -140.0, 0.60},
            {1, 11, 0.0, -155.0, 0.62}, // |155 - 140| = 15 > 9.0
        };
        const auto res = evaluate_row_turn_consensus(samples, kTileH);
        expect_true(!res.ok && res.status == RowTurnConsensusStatus::Conflict,
                    "disagreement > 9.0px must report Conflict");
    }

    // 5. 同等规模竞争共识簇偏离 > 9.0px -> Conflict。
    {
        const std::vector<RowTurnOverlapSample> samples = {
            {0, 10, 0.0, -130.0, 0.58},
            {1, 11, 0.0, -132.0, 0.56},
            {2, 12, 0.0, -170.0, 0.55},
            {3, 13, 0.0, -172.0, 0.54},
        };
        const auto res = evaluate_row_turn_consensus(samples, kTileH);
        expect_true(!res.ok && res.status == RowTurnConsensusStatus::Conflict,
                    "equal-size competing consensus cluster > 9.0px must report Conflict");
    }

    // 6. |dy| > 0.57 * h 越界早退 -> OvershootAborted + exceeded_max_dy=true。
    {
        const std::vector<RowTurnOverlapSample> samples = {
            {0, 10, 0.0, -236.0, 0.65},
            {1, 11, 0.0, -240.0, 0.68},
        };
        const auto res = evaluate_row_turn_consensus(samples, kTileH);
        expect_true(!res.ok && res.status == RowTurnConsensusStatus::OvershootAborted && res.exceeded_max_dy,
                    "|dy| > 0.57*h must trigger OvershootAborted");
        expect_near(res.dy_px, -238.0, 1e-6, "overshoot preserves measured consensus dy");
    }

    // 7. 边界值 |dy| == 0.57 * h (228.0 px) 放行，且正值幅度同样支持。
    {
        const std::vector<RowTurnOverlapSample> samples = {
            {0, 10, 0.0, 228.0, 0.52},
            {1, 11, 0.0, 228.0, 0.54},
        };
        const auto res = evaluate_row_turn_consensus(samples, kTileH);
        expect_true(res.ok && !res.exceeded_max_dy && res.status == RowTurnConsensusStatus::Accepted,
                    "exact boundary 0.57*h must be accepted");
    }
}

} // namespace

int main() {
    test_constants();
    test_parallax_round_trip();
    test_synthetic_green_grid_phase_lock();
    test_jump_rules_v2();
    test_chord_kinematics_and_motion_verification();
    test_pr1896_row_turn_consensus();

    if (g_failures == 0) {
        std::cout << "[PASS] test_nav_v2_phase_jump (all checks passed)\n";
        return 0;
    }
    std::cerr << "[FAIL] test_nav_v2_phase_jump (" << g_failures << " failures)\n";
    return 1;
}
