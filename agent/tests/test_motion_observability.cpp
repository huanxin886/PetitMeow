#include "petit/common/vision/motion_observability.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>

#include "petit/image.hpp"

namespace {

using petit::Image;
using petit::PixelFormat;
using petit::common::MotionEvidence;
using petit::common::MotionMaskPreset;
using petit::common::MotionObservabilityConfig;
using petit::common::MotionVerdict;
using petit::common::SequentialMotionGuard;

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                                      \
    do {                                                                                       \
        if (!(cond)) {                                                                         \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_TRUE(" #cond     \
                      << ")\n";                                                                \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (0)

#define EXPECT_EQ(a, b)                                                                        \
    do {                                                                                       \
        const auto _a = (a);                                                                   \
        const auto _b = (b);                                                                   \
        if (!(_a == _b)) {                                                                     \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_EQ(" #a ", " #b  \
                      << ")\n";                                                                \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (0)

inline std::uint8_t clamp_u8(double v) noexcept {
    return static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(v)), 0, 255));
}

// 确定性伪随机噪声 [-1, 1]，用于模拟真实视频压缩微噪。
inline double det_noise(int x, int y, int seed) noexcept {
    std::uint32_t h = static_cast<std::uint32_t>(x * 374761393u + y * 668265263u + seed * 1442695041u);
    h = (h ^ (h >> 13u)) * 1274126177u;
    h ^= (h >> 16u);
    return (static_cast<double>(h & 0xFFFFu) / 32767.5) - 1.0;
}

Image make_snow_frame(bool cold_blue, bool with_sparse_rocks, int dx, int dy, int noise_seed) {
    constexpr int kW = 1280, kH = 720;
    Image img(kW, kH, PixelFormat::BGR24, 0);
    const double base_b = cold_blue ? 248.0 : 249.0;
    const double base_g = cold_blue ? 222.0 : 245.0;
    const double base_r = cold_blue ? 205.0 : 242.0;

    for (int y = 0; y < kH; ++y) {
        std::uint8_t* row = img.row(y);
        const double ny = (static_cast<double>(y) - kH * 0.5) / (kH * 0.5);
        for (int x = 0; x < kW; ++x) {
            const double nx = (static_cast<double>(x) - kW * 0.5) / (kW * 0.5);
            const double vign = -6.0 * (nx * nx + ny * ny);
            const double n = det_noise(x, y, noise_seed) * 0.8;
            double b = base_b + vign + n;
            double g = base_g + vign + n;
            double r = base_r + vign + n;
            if (with_sparse_rocks) {
                const int rocks[3][3] = {{320 + dx, 125 + dy, 26}, {940 + dx, 140 + dy, 30}, {880 + dx, 420 + dy, 24}};
                for (const auto& rk : rocks) {
                    const int ddx = x - rk[0];
                    const int ddy = y - rk[1];
                    if (ddx * ddx + ddy * ddy <= rk[2] * rk[2]) {
                        b -= 48.0;
                        g -= 44.0;
                        r -= 40.0;
                    }
                }
            }
            row[x * 3 + 0] = clamp_u8(b);
            row[x * 3 + 1] = clamp_u8(g);
            row[x * 3 + 2] = clamp_u8(r);
        }
    }
    return img;
}

Image make_periodic_tile_frame(int tile_px, int dx, int dy, bool with_far_trees, int noise_seed) {
    constexpr int kW = 1280, kH = 720;
    Image img(kW, kH, PixelFormat::BGR24, 0);
    for (int y = 0; y < kH; ++y) {
        std::uint8_t* row = img.row(y);
        const double ny = (static_cast<double>(y) - kH * 0.5) / (kH * 0.5);
        const int v = ((y - dy) % tile_px + tile_px) % tile_px;
        for (int x = 0; x < kW; ++x) {
            const double nx = (static_cast<double>(x) - kW * 0.5) / (kW * 0.5);
            const int u = ((x - dx) % tile_px + tile_px) % tile_px;
            const bool grout = (u < 3 || v < 3);
            const double vign = -14.0 * (nx * nx + ny * ny);
            const double n = det_noise(x, y, noise_seed) * 0.8;
            double b = (grout ? 206.0 : 232.0) + vign + n;
            double g = (grout ? 196.0 : 224.0) + vign + n;
            double r = (grout ? 188.0 : 218.0) + vign + n;
            if (with_far_trees && y >= 85 + dy && y < 145 + dy) {
                const int tree_xs[5] = {260, 410, 620, 810, 950};
                for (int tx : tree_xs) {
                    if (x >= tx + dx && x < tx + dx + 32) {
                        b = 102.0 + n;
                        g = 128.0 + n;
                        r = 95.0 + n;
                    }
                }
            }
            row[x * 3 + 0] = clamp_u8(b);
            row[x * 3 + 1] = clamp_u8(g);
            row[x * 3 + 2] = clamp_u8(r);
        }
    }
    return img;
}

Image make_textured_world_frame(int dx, int dy, int noise_seed, bool add_cursor_jump = false, bool add_snow_flakes = false) {
    constexpr int kW = 1280, kH = 720;
    Image img(kW, kH, PixelFormat::BGR24, 0);
    for (int y = 0; y < kH; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < kW; ++x) {
            const int wx = x - dx;
            const int wy = y - dy;
            // 非周期多尺度地形块 + 岩石 + 草丛（高通下呈清晰独特特征）
            const int cell = (((wx / 37) * 73) ^ ((wy / 41) * 139) ^ ((wx / 19) * 29 + (wy / 23) * 53)) & 0xFF;
            const double base = 100.0 + (cell % 110);
            const double n = det_noise(x, y, noise_seed) * 1.0;
            double b = base + n;
            double g = base * 0.96 + n;
            double r = base * 0.90 + n;
            if (add_snow_flakes && ((x * 13 + y * 29 + noise_seed * 71) % 37 == 0)) {
                b = 250.0;
                g = 250.0;
                r = 250.0;
            }
            if (add_cursor_jump && x >= 590 && x < 670 && y >= 240 && y < 320) {
                // 蓝图亮绿预览框（H≈60, S≈220, V≈235）
                b = 40.0;
                g = 235.0;
                r = 40.0;
            }
            row[x * 3 + 0] = clamp_u8(b);
            row[x * 3 + 1] = clamp_u8(g);
            row[x * 3 + 2] = clamp_u8(r);
        }
    }
    return img;
}

Image make_1d_vertical_stripe_frame(int dy_shift, int noise_seed) {
    // 沿 Y 轴完全不变的纯竖直条纹（测试单向白线/孔径问题：结构张量 λ_min 必须接近 0 -> Unobservable！）
    constexpr int kW = 1280, kH = 720;
    (void)dy_shift;
    Image img(kW, kH, PixelFormat::BGR24, 0);
    for (int y = 0; y < kH; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < kW; ++x) {
            const bool stripe = (std::abs(x - 640) <= 6) || (std::abs(x - 420) <= 4) || (std::abs(x - 860) <= 4);
            const double v = (stripe ? 245.0 : 120.0) + det_noise(x, y, noise_seed) * 0.6;
            const std::uint8_t u = clamp_u8(v);
            row[x * 3 + 0] = u;
            row[x * 3 + 1] = u;
            row[x * 3 + 2] = u;
        }
    }
    return img;
}

void test_pure_blank_snow_never_false_stationary() {
    for (bool cold : {false, true}) {
        const Image a = make_snow_frame(cold, /*with_sparse_rocks=*/false, 0, 0, 1);
        const Image b = make_snow_frame(cold, /*with_sparse_rocks=*/false, 32, 24, 2);
        const MotionEvidence ev = petit::common::evaluate_motion_evidence(a.view(), b.view());
        EXPECT_EQ(ev.verdict, MotionVerdict::Unobservable);
        EXPECT_TRUE(!ev.main_observable);
    }
}

void test_sparse_snow_border_detects_real_motion() {
    for (bool cold : {false, true}) {
        const Image a = make_snow_frame(cold, /*with_sparse_rocks=*/true, 0, 0, 10);
        const Image b = make_snow_frame(cold, /*with_sparse_rocks=*/true, 20, 28, 11);
        const MotionEvidence ev = petit::common::evaluate_motion_evidence(a.view(), b.view());
        EXPECT_EQ(ev.verdict, MotionVerdict::ConfirmedMoving);
    }
}

void test_strict_periodic_tile_vs_far_landmark() {
    MotionObservabilityConfig bp_cfg{};
    bp_cfg.preset = MotionMaskPreset::BlueprintBuild;

    // 1) 无远景参照的严格 64px 周期砖，移镜 1 整格 (+64px)：自相关反周期必须拦截为 Unobservable，绝不误判静止！
    const Image pa = make_periodic_tile_frame(64, 0, 0, /*with_far_trees=*/false, 21);
    const Image pb = make_periodic_tile_frame(64, 64, 0, /*with_far_trees=*/false, 22);
    const MotionEvidence ev_deg = petit::common::evaluate_motion_evidence(pa.view(), pb.view(), {}, bp_cfg);
    EXPECT_EQ(ev_deg.verdict, MotionVerdict::Unobservable);
    EXPECT_TRUE(ev_deg.periodic_ambiguous);
    EXPECT_TRUE(ev_deg.self_periodicity_r >= 0.72);

    // 2) 同样的周期砖，但顶部远景存在非周期树影，移镜 1 整格 (+64px)：高通 ZNCC 检出真位移 -> ConfirmedMoving！
    const Image fa = make_periodic_tile_frame(64, 0, 0, /*with_far_trees=*/true, 31);
    const Image fb = make_periodic_tile_frame(64, 64, 0, /*with_far_trees=*/true, 32);
    const MotionEvidence ev_far = petit::common::evaluate_motion_evidence(fa.view(), fb.view(), {}, bp_cfg);
    EXPECT_EQ(ev_far.verdict, MotionVerdict::ConfirmedMoving);

    // 3) 同样的周期砖 + 顶部非周期树影，画面真静止（带压缩微噪）：远景独立高通 ZNCC 担保原点锁定 -> ConfirmedStationary！
    const Image fs = make_periodic_tile_frame(64, 0, 0, /*with_far_trees=*/true, 33);
    const MotionEvidence ev_far_still = petit::common::evaluate_motion_evidence(fa.view(), fs.view(), {}, bp_cfg);
    EXPECT_EQ(ev_far_still.verdict, MotionVerdict::ConfirmedStationary);
}

void test_peripheral_single_corner_landmark_detects_move_and_stuck_without_camera_tilt() {
    // 脚下 95% 全为纯冷白雪地，仅在屏幕左侧中段边缘 (x∈[40,145], y∈[270,375]) 或右侧边缘存在 1 处非 HUD 刚体地标（树/石/屋角），
    // 不动任何视角：移动时必须检出 ConfirmedMoving，真顶墙静止（带飘雪噪点）必须正向确认 ConfirmedStationary！
    auto make_corner_snow = [](int lx, int ly, int noise_seed) {
        Image img = make_snow_frame(/*cold_blue=*/true, /*with_sparse_rocks=*/false, 0, 0, noise_seed);
        // 绘制一棵带非对称树冠+树干的孤立2D刚体地标（位于旧版掩膜切掉的屏幕边缘区！）
        for (int y = std::max(0, ly - 32); y < std::min(720, ly + 44); ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = std::max(0, lx - 36); x < std::min(1280, lx + 36); ++x) {
                const int dx = x - lx;
                const int dy = y - (ly - 10);
                const bool crown = (dx * dx + dy * dy <= 24 * 24) ||
                                   ((x - (lx + 12)) * (x - (lx + 12)) + (y - (ly - 2)) * (y - (ly - 2)) <= 16 * 16);
                const bool trunk = (std::abs(x - lx) <= 6 && y >= ly + 8 && y <= ly + 36);
                if (crown || trunk) {
                    const double n = det_noise(x, y, noise_seed) * 0.8;
                    row[x * 3 + 0] = clamp_u8((crown ? 78.0 : 52.0) + n);
                    row[x * 3 + 1] = clamp_u8((crown ? 124.0 : 76.0) + n);
                    row[x * 3 + 2] = clamp_u8((crown ? 68.0 : 108.0) + n);
                }
            }
        }
        return img;
    };

    // 1) 屏幕左侧边缘孤立树：移动 -> ConfirmedMoving；顶墙静止 -> ConfirmedStationary
    const Image left_a = make_corner_snow(92, 316, 121);
    const Image left_move = make_corner_snow(92, 344, 122);
    const Image left_still = make_corner_snow(92, 316, 123);
    const MotionEvidence ev_lm = petit::common::evaluate_motion_evidence(left_a.view(), left_move.view());
    EXPECT_EQ(ev_lm.verdict, MotionVerdict::ConfirmedMoving);
    const MotionEvidence ev_ls = petit::common::evaluate_motion_evidence(left_a.view(), left_still.view());
    EXPECT_EQ(ev_ls.verdict, MotionVerdict::ConfirmedStationary);
    EXPECT_TRUE(ev_ls.used_sparse_landmark);

    // 2) 屏幕右侧中上非按钮世界区 (x=985, y=220，位于跳跃/食物圆钮左上方) 孤立屋角/树：移动 -> ConfirmedMoving；顶墙静止 -> ConfirmedStationary
    const Image right_a = make_corner_snow(985, 220, 131);
    const Image right_move = make_corner_snow(985, 252, 132);
    const Image right_still = make_corner_snow(985, 220, 133);
    const MotionEvidence ev_rm = petit::common::evaluate_motion_evidence(right_a.view(), right_move.view());
    EXPECT_EQ(ev_rm.verdict, MotionVerdict::ConfirmedMoving);
    const MotionEvidence ev_rs = petit::common::evaluate_motion_evidence(right_a.view(), right_still.view());
    EXPECT_EQ(ev_rs.verdict, MotionVerdict::ConfirmedStationary);
    EXPECT_TRUE(ev_rs.used_sparse_landmark);

    // 2b) Shift-Left 护城河：纯白雪地上叠加真实常驻右侧按钮（sprint_button / jump_button / eat_button）与左下摇杆，
    //     绝不可将静止 HUD 按钮误认为孤立世界地标而伪报 ConfirmedStationary！
    auto make_blank_snow_with_hud = [](int seed) {
        Image img = make_snow_frame(/*cold_blue=*/true, /*with_sparse_rocks=*/false, 0, 0, seed);
        auto draw_btn = [&](int cx, int cy, int r) {
            for (int y = std::max(0, cy - r); y <= std::min(719, cy + r); ++y) {
                std::uint8_t* row = img.row(y);
                for (int x = std::max(0, cx - r); x <= std::min(1279, cx + r); ++x) {
                    if ((x - cx) * (x - cx) + (y - cy) * (y - cy) <= r * r) {
                        row[x * 3 + 0] = 60;
                        row[x * 3 + 1] = 200;
                        row[x * 3 + 2] = 240;
                    }
                }
            }
        };
        draw_btn(960, 575, 52);  // sprint_button
        draw_btn(992, 411, 56);  // jump_button
        draw_btn(1165, 257, 44); // eat_button
        draw_btn(266, 523, 88);  // joystick_center
        return img;
    };
    const Image hud_a = make_blank_snow_with_hud(136);
    const Image hud_b = make_blank_snow_with_hud(137);
    const MotionEvidence ev_hud = petit::common::evaluate_motion_evidence(hud_a.view(), hud_b.view());
    EXPECT_EQ(ev_hud.verdict, MotionVerdict::Unobservable);

    // 3) 底部居中前景滚出区孤立石块：移动 -> ConfirmedMoving；顶墙静止 -> ConfirmedStationary
    const Image bot_a = make_corner_snow(640, 628, 141);
    const Image bot_move = make_corner_snow(640, 654, 142);
    const Image bot_still = make_corner_snow(640, 628, 143);
    const MotionEvidence ev_bm = petit::common::evaluate_motion_evidence(bot_a.view(), bot_move.view());
    EXPECT_EQ(ev_bm.verdict, MotionVerdict::ConfirmedMoving);
    const MotionEvidence ev_bs = petit::common::evaluate_motion_evidence(bot_a.view(), bot_still.view());
    EXPECT_EQ(ev_bs.verdict, MotionVerdict::ConfirmedStationary);
    EXPECT_TRUE(ev_bs.used_sparse_landmark);

    // 4) 全屏严格 64px 周期地砖，仅右侧中上非按钮世界区（顶/左/底全为周期砖）露出非周期木桩群：
    //    移镜 1 整格 (+64px Y) -> 右侧非周期周边带独立检出 ConfirmedMoving；真静止 -> 独立担保 ConfirmedStationary！
    auto make_periodic_with_right_posts = [](int dy, int seed) {
        Image img = make_periodic_tile_frame(64, 0, dy, /*with_far_trees=*/false, seed);
        const int posts[3][3] = {{930, 118 + dy, 38}, {985, 185 + dy, 52}, {945, 255 + dy, 34}};
        for (const auto& pt : posts) {
            for (int y = std::max(0, pt[1]); y < std::min(720, pt[1] + pt[2]); ++y) {
                std::uint8_t* row = img.row(y);
                for (int x = std::max(0, pt[0]); x < std::min(1280, pt[0] + 34); ++x) {
                    const double n = det_noise(x, y, seed) * 0.8;
                    row[x * 3 + 0] = clamp_u8(62.0 + n);
                    row[x * 3 + 1] = clamp_u8(94.0 + n);
                    row[x * 3 + 2] = clamp_u8(126.0 + n);
                }
            }
        }
        return img;
    };
    const Image rp_a = make_periodic_with_right_posts(0, 151);
    const Image rp_move = make_periodic_with_right_posts(64, 152);
    const Image rp_still = make_periodic_with_right_posts(0, 153);
    const MotionEvidence ev_rpm = petit::common::evaluate_motion_evidence(rp_a.view(), rp_move.view());
    EXPECT_EQ(ev_rpm.verdict, MotionVerdict::ConfirmedMoving);
    const MotionEvidence ev_rps = petit::common::evaluate_motion_evidence(rp_a.view(), rp_still.view());
    EXPECT_EQ(ev_rps.verdict, MotionVerdict::ConfirmedStationary);

    // 5) Anchor 2-槽内容哈希缓存安全护城河：连续以同一 anchor 多次对比不同帧，以及仅修改未落入 16x9 哈希网格的
    //    局部色块时，cur 永远实时降采样，绝不可因缓存误命中而将有变化帧错判为 CaptureStale！
    const Image base = make_textured_world_frame(0, 0, 161);
    const Image moved = make_textured_world_frame(24, 16, 162);
    EXPECT_EQ(petit::common::evaluate_motion_evidence(base.view(), moved.view()).verdict,
              MotionVerdict::ConfirmedMoving);
    Image local_edit = base.clone();
    for (int y = 300; y < 340; ++y) {
        std::uint8_t* row = local_edit.row(y);
        for (int x = 380; x < 420; ++x) {
            row[x * 3 + 0] = 250;
            row[x * 3 + 1] = 250;
            row[x * 3 + 2] = 250;
        }
    }
    const MotionEvidence ev_local = petit::common::evaluate_motion_evidence(base.view(), local_edit.view());
    EXPECT_TRUE(ev_local.frame_changed);
    EXPECT_TRUE(ev_local.verdict != MotionVerdict::CaptureStale);
}

void test_true_stationary_with_snowflakes_and_cursor_jump() {
    // 1) 第三人称带飘雪微噪静止帧 -> 正向确认 ConfirmedStationary
    const Image sa = make_textured_world_frame(0, 0, 41, false, false);
    const Image sb = make_textured_world_frame(0, 0, 42, false, true);
    const MotionEvidence ev_s = petit::common::evaluate_motion_evidence(sa.view(), sb.view());
    EXPECT_EQ(ev_s.verdict, MotionVerdict::ConfirmedStationary);
    EXPECT_TRUE(ev_s.main_observable);

    // 2) 蓝图视角带 3x3 亮绿预览框跳位静止帧 -> 自动屏蔽绿框，正向确认 ConfirmedStationary
    MotionObservabilityConfig bp_cfg{};
    bp_cfg.preset = MotionMaskPreset::BlueprintBuild;
    const Image ba = make_textured_world_frame(0, 0, 51, false, false);
    const Image bb = make_textured_world_frame(0, 0, 52, true, false);
    const MotionEvidence ev_b = petit::common::evaluate_motion_evidence(ba.view(), bb.view(), {}, bp_cfg);
    EXPECT_EQ(ev_b.verdict, MotionVerdict::ConfirmedStationary);

    // 3) 蓝图视角真实移镜 -> ConfirmedMoving
    const Image bm = make_textured_world_frame(28, -16, 53, true, false);
    const MotionEvidence ev_m = petit::common::evaluate_motion_evidence(ba.view(), bm.view(), {}, bp_cfg);
    EXPECT_EQ(ev_m.verdict, MotionVerdict::ConfirmedMoving);
}

void test_aperture_1d_stripes_and_stale_capture() {
    // 1) 1D 竖直条纹存在孔径歧义：结构张量 λ_min ≈ 0 -> Unobservable
    const Image l0 = make_1d_vertical_stripe_frame(0, 61);
    const Image l1 = make_1d_vertical_stripe_frame(24, 62);
    const MotionEvidence ev_1d = petit::common::evaluate_motion_evidence(l0.view(), l1.view());
    EXPECT_EQ(ev_1d.verdict, MotionVerdict::Unobservable);
    EXPECT_TRUE(ev_1d.lambda_min < 18.0);

    // 2) 有纹理完全相同抓帧 -> 默认返回 CaptureStale；禁用 stale 检查时返回 ConfirmedStationary
    const Image w0 = make_textured_world_frame(0, 0, 71);
    const MotionEvidence ev_stale = petit::common::evaluate_motion_evidence(w0.view(), w0.view());
    EXPECT_EQ(ev_stale.verdict, MotionVerdict::CaptureStale);
    EXPECT_TRUE(!ev_stale.frame_changed);

    MotionObservabilityConfig no_stale_cfg{};
    no_stale_cfg.stale_max_abs_diff = 0.0f;
    const MotionEvidence ev_still_exact =
        petit::common::evaluate_motion_evidence(w0.view(), w0.view(), {}, no_stale_cfg);
    EXPECT_EQ(ev_still_exact.verdict, MotionVerdict::ConfirmedStationary);

    // 3) 纯白无噪全等帧绝不能伪报 CaptureStale，必须判为 Unobservable
    Image flat_white(1280, 720, 3);
    flat_white.fill_bgr(248, 248, 248);
    const MotionEvidence ev_flat = petit::common::evaluate_motion_evidence(flat_white.view(), flat_white.view());
    EXPECT_EQ(ev_flat.verdict, MotionVerdict::Unobservable);
}

void test_sequential_guard_freezes_anchor_across_snow_blind_zone() {
    SequentialMotionGuard guard(/*confirm_stationary_ticks=*/3, /*min_sample_dt_s=*/0.35, /*max_unobs_s=*/5.0);
    const Image blank0 = make_snow_frame(true, false, 0, 0, 81);
    const Image blank1 = make_snow_frame(true, false, 20, 20, 82);
    const Image blank2 = make_snow_frame(true, false, 40, 40, 83);
    const Image edge_entered = make_snow_frame(true, true, 60, 60, 84);

    // 连续 2s 穿过纯雪地盲区：绝不递增 stationary_streak，且保持冻结锚帧
    EXPECT_TRUE(!guard.observe(true, blank0.view(), 1.0));
    EXPECT_TRUE(!guard.observe(true, blank1.view(), 1.5));
    EXPECT_EQ(guard.stationary_streak(), 0);
    EXPECT_EQ(guard.last_evidence().verdict, MotionVerdict::Unobservable);
    EXPECT_TRUE(!guard.observe(true, blank2.view(), 2.0));
    EXPECT_EQ(guard.stationary_streak(), 0);
    EXPECT_TRUE(guard.unobservable_elapsed_s() >= 0.99);

    // 边界岩石滚入视野：对照冻结的原始锚帧立刻确认 ConfirmedMoving 并清零不可观测时长！
    EXPECT_TRUE(!guard.observe(true, edge_entered.view(), 2.5));
    EXPECT_EQ(guard.last_evidence().verdict, MotionVerdict::ConfirmedMoving);
    EXPECT_EQ(guard.stationary_streak(), 0);
    EXPECT_TRUE(guard.unobservable_elapsed_s() < 1e-6);

    // 切入真实静止纹理场景：3 拍稳定检出真卡死
    const Image st0 = make_textured_world_frame(0, 0, 91);
    const Image st1 = make_textured_world_frame(0, 0, 92);
    const Image st2 = make_textured_world_frame(0, 0, 93);
    const Image st3 = make_textured_world_frame(0, 0, 94);
    guard.reset();
    EXPECT_TRUE(!guard.observe(true, st0.view(), 10.0));
    // 插入 1 帧卡帧同帧：CaptureStale 不计静止
    EXPECT_TRUE(!guard.observe(true, st0.view(), 10.5));
    EXPECT_EQ(guard.stationary_streak(), 0);
    EXPECT_TRUE(!guard.observe(true, st1.view(), 11.0));
    EXPECT_EQ(guard.stationary_streak(), 1);
    EXPECT_TRUE(!guard.observe(true, st2.view(), 11.5));
    EXPECT_EQ(guard.stationary_streak(), 2);
    EXPECT_TRUE(guard.observe(true, st3.view(), 12.0));
    EXPECT_TRUE(guard.is_stalled());
}

void test_performance_microbenchmark() {
    const Image a = make_textured_world_frame(0, 0, 101);
    const Image b_move = make_textured_world_frame(24, 16, 102);
    const Image b_still = make_textured_world_frame(0, 0, 103);

    // Warmup
    (void)petit::common::evaluate_motion_evidence(a.view(), b_move.view());
    (void)petit::common::evaluate_motion_evidence(a.view(), b_still.view());

    constexpr int kIters = 20;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kIters; ++i) {
        const auto ev = petit::common::evaluate_motion_evidence(a.view(), b_move.view());
        EXPECT_EQ(ev.verdict, MotionVerdict::ConfirmedMoving);
    }
    const auto t1 = std::chrono::steady_clock::now();
    for (int i = 0; i < kIters; ++i) {
        const auto ev = petit::common::evaluate_motion_evidence(a.view(), b_still.view());
        EXPECT_EQ(ev.verdict, MotionVerdict::ConfirmedStationary);
    }
    const auto t2 = std::chrono::steady_clock::now();

    const double move_ms = std::chrono::duration<double, std::milli>(t1 - t0).count() / kIters;
    const double still_ms = std::chrono::duration<double, std::milli>(t2 - t1).count() / kIters;
    std::printf("[BENCH] MotionEvidenceEngine @1280x720: moving_fast=%.3f ms, stationary_verify=%.3f ms\n",
                move_ms, still_ms);
    // 宽容 CI 调试/负载上限，防止极端性能回退
    EXPECT_TRUE(move_ms < 8.0);
    EXPECT_TRUE(still_ms < 15.0);
}

} // namespace

int main() {
    test_pure_blank_snow_never_false_stationary();
    test_sparse_snow_border_detects_real_motion();
    test_strict_periodic_tile_vs_far_landmark();
    test_peripheral_single_corner_landmark_detects_move_and_stuck_without_camera_tilt();
    test_true_stationary_with_snowflakes_and_cursor_jump();
    test_aperture_1d_stripes_and_stale_capture();
    test_sequential_guard_freezes_anchor_across_snow_blind_zone();
    test_performance_microbenchmark();
    if (g_failures > 0) {
        std::cerr << "FAILED: " << g_failures << " assertion(s)\n";
        return 1;
    }
    std::cout << "ALL test_motion_observability PASSED\n";
    return 0;
}
