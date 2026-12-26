#include "test_framework.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/io/atomic_file.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/food_vision.hpp"
#include "petit/image.hpp"
#include "petit/nav/homography_stitch.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/nav/route_planner.hpp"
#include "petit/nav/spherical_stitch.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/nav/voxel_detector.hpp"
#include "petit/touch_guard.hpp"
#include "petit/virtual_joystick.hpp"

namespace fs = std::filesystem;
namespace nav = petit::nav;

namespace {

struct V6TempDir {
    fs::path path;
    explicit V6TempDir(const std::string& tag) {
        static std::atomic<std::uint64_t> g_seq{1};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto seq = g_seq.fetch_add(1, std::memory_order_relaxed);
        path = fs::temp_directory_path() /
               ("petit_v6_nav_" + tag + "_" + std::to_string(stamp) + "_" + std::to_string(seq));
        fs::create_directories(path);
    }
    ~V6TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

petit::Image make_solid(int w, int h, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    petit::Image img(w, h, petit::PixelFormat::BGR24, 0);
    img.fill_bgr(b, g, r);
    return img;
}

void fill_rect_bgr(petit::Image& img, int x0, int y0, int w, int h,
                   std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    const int rx0 = std::max(0, x0);
    const int ry0 = std::max(0, y0);
    const int rx1 = std::min(img.width(), x0 + w);
    const int ry1 = std::min(img.height(), y0 + h);
    for (int y = ry0; y < ry1; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = rx0; x < rx1; ++x) {
            row[x * 3 + 0] = b;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = r;
        }
    }
}

void fill_disk_bgr(petit::Image& img, double cx, double cy, double rad,
                   std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    const int x0 = std::max(0, static_cast<int>(std::floor(cx - rad)));
    const int x1 = std::min(img.width() - 1, static_cast<int>(std::ceil(cx + rad)));
    const int y0 = std::max(0, static_cast<int>(std::floor(cy - rad)));
    const int y1 = std::min(img.height() - 1, static_cast<int>(std::ceil(cy + rad)));
    const double r2 = rad * rad;
    for (int y = y0; y <= y1; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = x0; x <= x1; ++x) {
            const double dx = static_cast<double>(x) - cx;
            const double dy = static_cast<double>(y) - cy;
            if (dx * dx + dy * dy <= r2) {
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = r;
            }
        }
    }
}

// 绘制亮橙等腰朝向三角（质心严格落在 (cx, cy)，yaw=0° 朝正北 -y）。
void draw_orange_arrow(petit::Image& img,
                       double cx,
                       double cy,
                       double yaw_deg = 0.0,
                       std::uint8_t b = 15,
                       std::uint8_t g = 135,
                       std::uint8_t r = 250) {
    constexpr double kTip = 16.0;
    constexpr double kBack = 8.0;
    constexpr double kHalfBase = 8.0;
    const double rad = yaw_deg * nav::kDegToRad;
    const double ux = std::sin(rad);
    const double uy = -std::cos(rad);
    const double px = -uy;
    const double py = ux;

    const nav::Vec2d v0{cx + ux * kTip, cy + uy * kTip};
    const nav::Vec2d v1{cx - ux * kBack + px * kHalfBase, cy - uy * kBack + py * kHalfBase};
    const nav::Vec2d v2{cx - ux * kBack - px * kHalfBase, cy - uy * kBack - py * kHalfBase};
    auto cross = [](nav::Vec2d a, nav::Vec2d c, nav::Vec2d p) {
        return (c.x - a.x) * (p.y - a.y) - (c.y - a.y) * (p.x - a.x);
    };
    const int x0 = std::max(0, static_cast<int>(std::floor(std::min({v0.x, v1.x, v2.x}))));
    const int x1 = std::min(img.width() - 1, static_cast<int>(std::ceil(std::max({v0.x, v1.x, v2.x}))));
    const int y0 = std::max(0, static_cast<int>(std::floor(std::min({v0.y, v1.y, v2.y}))));
    const int y1 = std::min(img.height() - 1, static_cast<int>(std::ceil(std::max({v0.y, v1.y, v2.y}))));
    for (int y = y0; y <= y1; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = x0; x <= x1; ++x) {
            const nav::Vec2d p{static_cast<double>(x), static_cast<double>(y)};
            const double c0 = cross(v0, v1, p);
            const double c1 = cross(v1, v2, p);
            const double c2 = cross(v2, v0, p);
            if ((c0 >= 0.0 && c1 >= 0.0 && c2 >= 0.0) || (c0 <= 0.0 && c1 <= 0.0 && c2 <= 0.0)) {
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = r;
            }
        }
    }
}

// 绘制带深描边的白字条纹（满足 is_floating_name_badge 白字 + 深色外环判据）。
void draw_outlined_white_badge(petit::Image& img, const petit::Rect& box) {
    fill_rect_bgr(img, box.x - 2, box.y - 2, box.w + 4, box.h + 4, 24, 24, 24);
    for (int x = box.x + 3; x < box.right() - 3; x += 6) {
        fill_rect_bgr(img, x, box.y + 3, 2, std::max(4, box.h - 6), 248, 248, 248);
    }
}

} // namespace

// ============================================================================
// 1. 球面逆投影 LUT、暗角外海边界占比、同态高通与动态前景掩膜
// ============================================================================

PETIT_TEST(V6SphericalLutAndRoundTrip) {
    const nav::SphericalUnwarpSpec spec{};
    const nav::SphericalRemapLut lut_full = nav::build_spherical_remap_lut(1280, 720, spec);
    EXPECT_FALSE(lut_full.empty());
    EXPECT_TRUE(lut_full.src_is_full_frame);
    EXPECT_EQ(lut_full.width, spec.roi.w);
    EXPECT_EQ(lut_full.height, spec.roi.h);

    const nav::SphericalRemapLut lut_strip = nav::build_spherical_remap_lut(1120, 398, spec);
    EXPECT_FALSE(lut_strip.empty());
    EXPECT_FALSE(lut_strip.src_is_full_frame);

    // 验证包含南滩外推区 y=520 在内的多点往返精度严格 < 1e-6 px。
    const std::array<nav::Vec2d, 5> kPts = {{
        {640.0, 270.0},
        {220.0, 190.0},
        {1060.0, 360.0},
        {640.0, 520.0},
        {420.0, 550.0},
    }};
    for (const auto& pt : kPts) {
        const auto unw = nav::project_frame_pt_to_unwarped(pt.x, pt.y, lut_full, spec);
        EXPECT_TRUE(unw.has_value());
        const auto back = nav::unwarped_pt_to_frame_pt(unw->x, unw->y, lut_full, spec);
        EXPECT_TRUE(back.has_value());
        EXPECT_TRUE(std::hypot(back->x - pt.x, back->y - pt.y) < 1e-6);
    }

    const petit::Image src = make_solid(1280, 720, 80, 150, 90);
    petit::Image valid_mask;
    const petit::Image unwarped = nav::unwarp_spherical_bgr(src.view(), lut_full, &valid_mask);
    EXPECT_EQ(unwarped.width(), lut_full.width);
    EXPECT_EQ(unwarped.height(), lut_full.height);
    EXPECT_FALSE(valid_mask.empty());
}

PETIT_TEST(V6BorderLandRatioAndOuterBorders) {
    // 径向重暗角外海像素：(B=42, G=24, R=10) -> H≈107∈[85,126], S≈194>=100, V=42<=48。
    const petit::Image dark_sea = make_solid(120, 100, 42, 24, 10);
    for (int side = 0; side < 4; ++side) {
        EXPECT_NEAR(nav::border_land_ratio(dark_sea.view(), side, 28), 0.0, 1e-6);
    }

    // 默认路径下无暖黄昏上下文的日间绿草像素必须判定为陆地，绝不误判为海。
    EXPECT_FALSE(nav::detail::is_ocean_bgr_pixel(75, 145, 85));
    const petit::Image day_grass = make_solid(120, 100, 75, 145, 85);
    EXPECT_TRUE(nav::border_land_ratio(day_grass.view(), 0, 28) > 0.98);

    // 黄昏暖光岛屿（中央暖雪地 RGB(211,212,109) + 四向实测平滑橄榄绿外海边带）：双门控放行 -> 陆地占比 = 0。
    const std::array<std::array<std::uint8_t, 3>, 4> sunset_seas = {{
        {85, 162, 126}, // north_sea HSV≈(44,122,162)
        {96, 224, 104}, // south_sea RGB(104,224,96)
        {49, 120, 58},  // west_sea  RGB(58,120,49)
        {22, 66, 31},   // east_sea  HSV≈(54,170,66)
    }};
    for (const auto& bgr : sunset_seas) {
        petit::Image sunset_tile = make_solid(160, 140, bgr[0], bgr[1], bgr[2]);
        fill_rect_bgr(sunset_tile, 40, 38, 80, 64, 109, 212, 211); // 暖黄昏雪地中心
        for (int side = 0; side < 4; ++side) {
            EXPECT_NEAR(nav::border_land_ratio(sunset_tile.view(), side, 28), 0.0, 1e-6);
        }
        // 外圈纯海瓦片在显式传递 sunset_scene_hint=true（由中心帧确认黄昏）时同样判为外海。
        const petit::Image pure_sea = make_solid(120, 100, bgr[0], bgr[1], bgr[2]);
        EXPECT_NEAR(nav::border_land_ratio(pure_sea.view(), 0, 28, true), 0.0, 1e-6);
    }

    // 黄昏暖雪地中心 + 顶边高梯度条纹树林（中位梯度 > 4.5）：平滑度门控拦截，不得误判为海。
    petit::Image textured_sunset = make_solid(160, 140, 109, 212, 211);
    for (int y = 0; y < 34; ++y) {
        std::uint8_t* row = textured_sunset.row(y);
        for (int x = 0; x < 160; ++x) {
            const bool dark = ((x + y) % 2) == 0;
            row[x * 3 + 0] = dark ? 22 : 95;
            row[x * 3 + 1] = dark ? 68 : 210;
            row[x * 3 + 2] = dark ? 30 : 108;
        }
    }
    EXPECT_TRUE(nav::border_land_ratio(textured_sunset.view(), 0, 28) > 0.85);

    // 黄昏暖雪地/陆地：RGB(211,212,109) -> 必须识别为陆地 (>0.98)。
    const petit::Image land = make_solid(120, 100, 109, 212, 211);
    EXPECT_TRUE(nav::border_land_ratio(land.view(), 0, 28) > 0.98);

    // 2x2 瓦片网：北边与西边为暗角外海，南边与东边为陆地；外圈添加黑色框检验 viewport_roi 裁切。
    auto make_tile = [](bool north_sea, bool south_sea, bool west_sea, bool east_sea) {
        petit::Image img = make_solid(140, 120, 0, 0, 0);
        fill_rect_bgr(img, 10, 10, 120, 100, 109, 212, 211);
        if (north_sea) fill_rect_bgr(img, 10, 10, 120, 32, 42, 24, 10);
        if (south_sea) fill_rect_bgr(img, 10, 78, 120, 32, 42, 24, 10);
        if (west_sea) fill_rect_bgr(img, 10, 10, 32, 100, 42, 24, 10);
        if (east_sea) fill_rect_bgr(img, 98, 10, 32, 100, 42, 24, 10);
        return img;
    };
    std::vector<nav::StitchTileInput> tiles(4);
    tiles[0] = {make_tile(true, false, true, false), 0, 0, std::nullopt};
    tiles[1] = {make_tile(true, false, false, false), 1, 0, std::nullopt};
    tiles[2] = {make_tile(false, false, true, false), 0, 1, std::nullopt};
    tiles[3] = {make_tile(false, false, false, false), 1, 1, std::nullopt};

    const auto ratios = nav::compute_outer_border_land_ratios(tiles, 24, petit::Rect{10, 10, 120, 100});
    EXPECT_TRUE(ratios.north < 0.05);
    EXPECT_TRUE(ratios.west < 0.05);
    EXPECT_TRUE(ratios.south > 0.90);
    EXPECT_TRUE(ratios.east > 0.90);
}

PETIT_TEST(V6HomomorphicHighpassAndDynamicLabelMask) {
    // 1. 对数同态高通抵消 4x 乘性径向暗角，室内纹理相关系数保持高位。
    constexpr int kW = 128;
    constexpr int kH = 128;
    petit::Image base(kW, kH, petit::PixelFormat::BGR24, 0);
    petit::Image vig(kW, kH, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < kH; ++y) {
        std::uint8_t* br = base.row(y);
        std::uint8_t* vr = vig.row(y);
        for (int x = 0; x < kW; ++x) {
            const double tex = (((x / 8) + (y / 8)) % 2 == 0) ? 185.0 : 115.0;
            const double dx = (x - 64.0) / 64.0;
            const double dy = (y - 64.0) / 64.0;
            const double gain = std::clamp(1.0 - 0.72 * (dx * dx + dy * dy), 0.25, 1.0);
            const auto b0 = static_cast<std::uint8_t>(tex);
            const auto b1 = static_cast<std::uint8_t>(std::lround(tex * gain));
            for (int c = 0; c < 3; ++c) {
                br[x * 3 + c] = b0;
                vr[x * 3 + c] = b1;
            }
        }
    }
    int ow = 0, oh = 0;
    const auto hp1 = nav::compute_homomorphic_highpass(base.view(), &ow, &oh);
    const auto hp2 = nav::compute_homomorphic_highpass(vig.view());
    EXPECT_EQ(ow, kW);
    EXPECT_EQ(oh, kH);
    EXPECT_EQ(hp1.size(), static_cast<std::size_t>(kW * kH));
    EXPECT_EQ(hp2.size(), hp1.size());

    double s1 = 0.0, s2 = 0.0, s11 = 0.0, s22 = 0.0, s12 = 0.0;
    int cnt = 0;
    for (int y = 16; y < kH - 16; ++y) {
        for (int x = 16; x < kW - 16; ++x) {
            const double v1 = hp1[static_cast<std::size_t>(y * kW + x)];
            const double v2 = hp2[static_cast<std::size_t>(y * kW + x)];
            s1 += v1; s2 += v2; s11 += v1 * v1; s22 += v2 * v2; s12 += v1 * v2;
            ++cnt;
        }
    }
    const double n = static_cast<double>(cnt);
    const double corr = (s12 - s1 * s2 / n) /
                        std::sqrt(std::max(1e-12, (s11 - s1 * s1 / n) * (s22 - s2 * s2 / n)));
    EXPECT_TRUE(corr > 0.88);

    // 2. 动态前景掩膜：保留无深描边纯白雪地与 <18px 橙果小点；屏蔽 >=18px 橙三角与深描边白字昵称。
    petit::Image scene = make_solid(280, 180, 75, 130, 82);
    // 冬季纯白雪地（外圈浅灰 L_u8 > 145，无深描边）。
    fill_rect_bgr(scene, 20, 48, 36, 36, 212, 214, 216);
    fill_rect_bgr(scene, 26, 54, 24, 24, 248, 248, 248);
    // 树冠 3x3 = 9px (<18px) 橙红果实小点。
    fill_rect_bgr(scene, 95, 85, 3, 3, 15, 125, 245);
    // 玩家大橙三角（area > 40px）。
    draw_orange_arrow(scene, 165.0, 90.0, 0.0);
    // 深描边浮空白字昵称条。
    draw_outlined_white_badge(scene, {205, 80, 44, 16});

    const petit::Image dyn = nav::build_dynamic_label_mask(scene.view());
    EXPECT_EQ(dyn.width(), 280);
    EXPECT_EQ(dyn.height(), 180);
    EXPECT_EQ(dyn.row(66)[38], std::uint8_t{0});   // 纯白雪地保留
    EXPECT_EQ(dyn.row(86)[96], std::uint8_t{0});   // <18px 橙果小点保留
    EXPECT_EQ(dyn.row(90)[165], std::uint8_t{255}); // >=18px 玩家橙三角屏蔽
    EXPECT_EQ(dyn.row(86)[214], std::uint8_t{255}); // 浮空白字描边昵称屏蔽
}

// ============================================================================
// 2. 刚体图剪枝（BFS 桥边保护）、Huber SE(2) IRLS、6-DOF 仿射与 Voronoi 融合
// ============================================================================

PETIT_TEST(V6RigidGraphPruningHuberAndAffine6Dof) {
    // 6 节点 2x3 网格：节点 0..2 为第 0 行，3..5 为第 1 行。
    // 节点 5 仅通过桥边 2->5 挂接，故意给桥边施加离群位移检验 BFS 桥边降权保留；
    // 另在环内添加冗余离群水平边 3->4（dx=520 远离中位数 200），检验被彻底剪枝。
    const std::vector<std::pair<int, int>> coords = {
        {0, 0}, {0, 1}, {0, 2}, {1, 0}, {1, 1}, {1, 2},
    };
    const std::vector<nav::RigidEdge> raw_edges = {
        {0, 1, 200.0, 0.0, 0.0, 1.0, 0.92},
        {1, 2, 202.0, 1.0, 0.1, 1.0, 0.91},
        {0, 3, 0.0, 150.0, 0.0, 1.0, 0.90},
        {1, 4, 1.0, 149.0, 0.0, 1.0, 0.90},
        {3, 4, 520.0, 0.0, 0.0, 1.0, 0.45}, // 环内离群水平边：应被删除
        {2, 5, 0.0, 460.0, 0.0, 1.0, 0.40}, // 唯一桥边：必须降权保留以保连通
        {3, 4, 199.0, 0.5, 0.0, 1.0, 0.93}, // 同对好边保障 3-4 仍连通
    };
    const auto pruned = nav::prune_rigid_graph_edges(raw_edges, 6, coords);
    bool has_bad_loop_edge = false;
    bool found_bridge = false;
    double bridge_weight = 1.0;
    for (const auto& e : pruned) {
        if (e.from == 3 && e.to == 4 && e.dx > 400.0) has_bad_loop_edge = true;
        if (e.from == 2 && e.to == 5) {
            found_bridge = true;
            bridge_weight = e.weight;
        }
    }
    EXPECT_FALSE(has_bad_loop_edge);
    EXPECT_TRUE(found_bridge);
    EXPECT_TRUE(bridge_weight <= 0.081);

    // Huber SE(2) IRLS 闭环平差：4 节点闭环 + 1 条大离群对角边，验证收敛并显著降低误差。
    const std::vector<nav::RigidPose2D> gt = {
        {0.0, 0.0, 0.0},
        {200.0, 0.0, 0.0},
        {200.0, 150.0, 0.0},
        {0.0, 150.0, 0.0},
    };
    const std::vector<nav::RigidPose2D> init = {
        {0.0, 0.0, 0.0},
        {214.0, -9.0, 1.8},
        {186.0, 164.0, -2.1},
        {12.0, 139.0, 1.4},
    };
    const std::vector<nav::RigidEdge> loop_edges = {
        {0, 1, 200.0, 0.0, 0.0, 1.0, 0.95},
        {1, 2, 0.0, 150.0, 0.0, 1.0, 0.95},
        {2, 3, -200.0, 0.0, 0.0, 1.0, 0.95},
        {3, 0, 0.0, -150.0, 0.0, 1.0, 0.95},
        {0, 2, 275.0, 210.0, 4.5, 0.8, 0.42}, // 离群边，Huber + 外轮剪枝应抑制
    };
    auto max_pos_err = [&](const std::vector<nav::RigidPose2D>& ps) {
        double m = 0.0;
        for (std::size_t i = 0; i < gt.size(); ++i) {
            m = std::max(m, std::hypot(ps[i].x - gt[i].x, ps[i].y - gt[i].y));
        }
        return m;
    };
    const double err_before = max_pos_err(init);
    double p90 = 999.0;
    const auto opt = nav::optimize_rigid_pose_graph_huber(4, loop_edges, init, &p90, 0);
    const double err_after = max_pos_err(opt);
    EXPECT_TRUE(err_after < err_before * 0.15);
    EXPECT_TRUE(err_after < 2.0);
    EXPECT_TRUE(p90 < 2.0);

    // 6-DOF 仿射基础矩阵逆与精配门控冒烟校验（已对齐双瓦片不应回退损坏）。
    const nav::Affine2x3 m = nav::Affine2x3::from_rigid_pose({120.0, 80.0, 15.0}, 50.0, 40.0);
    const auto inv = nav::Affine2x3::invert_affine(m);
    EXPECT_TRUE(inv.has_value());
    const nav::Vec2d pt = inv->apply(m.apply(33.0, 21.0).x, m.apply(33.0, 21.0).y);
    EXPECT_NEAR(pt.x, 33.0, 1e-6);
    EXPECT_NEAR(pt.y, 21.0, 1e-6);
}

PETIT_TEST(V6VoronoiBlendCollapsedAndCacheJson) {
    // 1. Voronoi 窄缝融合：单瓦片独占区必须保持亮度 1.0，不得发暗。
    const petit::Image t0 = make_solid(120, 80, 90, 140, 180);
    const petit::Image t1 = make_solid(120, 80, 90, 140, 180);
    std::vector<petit::Image> strips;
    strips.push_back(t0.clone());
    strips.push_back(t1.clone());
    const std::vector<int> used = {0, 1};
    nav::Affine2x3 m0 = nav::Affine2x3::identity();
    nav::Affine2x3 m1 = nav::Affine2x3::identity();
    m1.a[2] = 70.0;
    const auto blended = nav::blend_rigid_tiles_voronoi(
        strips, used, {m0, m1}, {}, {}, 2048, 2048, 8.0, true);
    EXPECT_FALSE(blended.panorama_bgr.empty());
    EXPECT_TRUE(blended.panorama_bgr.width() >= 185);
    const std::uint8_t* p_left = blended.panorama_bgr.ptr(15, 40);
    const std::uint8_t* p_right = blended.panorama_bgr.ptr(blended.panorama_bgr.width() - 16, 40);
    EXPECT_TRUE(std::abs(static_cast<int>(p_left[0]) - 90) <= 1);
    EXPECT_TRUE(std::abs(static_cast<int>(p_left[1]) - 140) <= 1);
    EXPECT_TRUE(std::abs(static_cast<int>(p_left[2]) - 180) <= 1);
    EXPECT_TRUE(std::abs(static_cast<int>(p_right[0]) - 90) <= 1);
    EXPECT_TRUE(std::abs(static_cast<int>(p_right[1]) - 140) <= 1);
    EXPECT_TRUE(std::abs(static_cast<int>(p_right[2]) - 180) <= 1);

    // 2. 叠糊残图与退化缓存守卫。
    EXPECT_TRUE(nav::is_collapsed_stitch(9, 2, 5));
    EXPECT_FALSE(nav::is_collapsed_stitch(9, 6, 5));
    EXPECT_TRUE(nav::is_collapsed_stitch(1, 1, 0));
    EXPECT_FALSE(nav::is_collapsed_stitch(1, 1, 3));
    EXPECT_TRUE(nav::is_collapsed_stitch(4, 0, 5));

    nav::IslandMeta meta{};
    meta.pano_w = 1280;
    meta.pano_h = 720;
    meta.grid_w = 40;
    meta.grid_h = 22;
    EXPECT_TRUE(nav::is_degenerate_island_cache(meta, {}, 1));
    EXPECT_TRUE(nav::is_degenerate_island_cache(meta, {}, 0));
    nav::MapObject tree{};
    tree.id = "tree_0001";
    tree.species = "plain";
    meta.pano_w = 2400;
    meta.pano_h = 1600;
    EXPECT_FALSE(nav::is_degenerate_island_cache(meta, {tree}, 9));

    // 3. calibration.json & minimap_state.json 新字段往返 + 旧版 JSON 缺省回退。
    V6TempDir tmp("cache_json");
    nav::CalibrationData calib{};
    calib.v_walk = 3.6;
    calib.v_sprint = 5.4;
    calib.v_slow_walk = 1.45;
    calib.yaw_calibrated = true;
    calib.speed_calibrated = true;
    calib.self_player_name = "SynthPlayerV6";
    const fs::path calib_path = tmp.path / "calibration.json";
    EXPECT_TRUE(nav::save_calibration(calib_path, calib).ok());
    const auto loaded_calib = nav::load_calibration(calib_path);
    EXPECT_TRUE(loaded_calib.ok());
    EXPECT_NEAR(loaded_calib.value.v_slow_walk, 1.45, 1e-6);
    EXPECT_TRUE(loaded_calib.value.yaw_calibrated);
    EXPECT_TRUE(loaded_calib.value.speed_calibrated);

    const fs::path legacy_calib_path = tmp.path / "legacy_calib.json";
    EXPECT_TRUE(petit::common::write_file_atomic(legacy_calib_path, R"({"v_walk":3.1,"deg_per_camera_px":0.22})"));
    const auto legacy_calib = nav::load_calibration(legacy_calib_path);
    EXPECT_TRUE(legacy_calib.ok());
    EXPECT_NEAR(legacy_calib.value.v_walk, 3.1, 1e-6);
    EXPECT_NEAR(legacy_calib.value.v_slow_walk, nav::CalibrationData{}.v_slow_walk, 1e-6);
    EXPECT_FALSE(legacy_calib.value.yaw_calibrated);
    EXPECT_FALSE(legacy_calib.value.speed_calibrated);

    nav::MinimapStateSnapshot snap{};
    snap.island_id = "synth_v6_isle";
    snap.revision = 4;
    snap.pano_w = 2240;
    snap.pano_h = 1440;
    snap.pano_updated_at = 1770001234;
    snap.phase = "running";
    snap.status = "woodcutting";
    const fs::path snap_path = tmp.path / "minimap_state.json";
    EXPECT_TRUE(nav::save_minimap_state(snap_path, snap).ok());
    const auto loaded_snap = nav::load_minimap_state(snap_path);
    EXPECT_TRUE(loaded_snap.ok());
    EXPECT_EQ(loaded_snap.value.pano_w, 2240);
    EXPECT_EQ(loaded_snap.value.pano_h, 1440);
    EXPECT_EQ(loaded_snap.value.pano_updated_at, std::int64_t{1770001234});
    EXPECT_EQ(loaded_snap.value.phase, std::string("running"));

    const fs::path legacy_snap_path = tmp.path / "legacy_minimap.json";
    EXPECT_TRUE(petit::common::write_file_atomic(
        legacy_snap_path,
        R"({"island_id":"synth_old","player_x":2.5,"player_y":3.5,"status":"idle"})"));
    const auto legacy_snap = nav::load_minimap_state(legacy_snap_path);
    EXPECT_TRUE(legacy_snap.ok());
    EXPECT_EQ(legacy_snap.value.pano_w, 0);
    EXPECT_EQ(legacy_snap.value.pano_h, 0);
    EXPECT_EQ(legacy_snap.value.pano_updated_at, std::int64_t{0});
    EXPECT_EQ(legacy_snap.value.phase, std::string("idle"));
}

// ============================================================================
// 3. 软绕行缓冲、平地 CC TSP、8 邻域跳败封边、平地标定走廊与体素检测器
// ============================================================================

PETIT_TEST(V6HazardSoftBufferPartitionedTspAndJumpBlock) {
    nav::GridData raw{};
    raw.width = 16;
    raw.height = 12;
    raw.tile_size_px = 32.0;
    raw.cells.assign(static_cast<std::size_t>(raw.width * raw.height),
                     static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
    // gy=2 为 CliffHigh，gy=5 为 WaterDeep -> gy=3,4 形成 2 格双侧夹缝。
    for (int gx = 4; gx <= 12; ++gx) {
        raw.set(gx, 2, nav::GridCellKind::CliffHigh);
        raw.set(gx, 5, nav::GridCellKind::WaterDeep);
    }
    // 紧邻 WaterDeep 的木桥必须维持 1.0，不得叠加软缓冲。
    raw.set(8, 6, nav::GridCellKind::Bridge);
    // 左边缘外海用于测试起点落入 WaterDeep 时的放宽吸附。
    for (int gy = 0; gy < raw.height; ++gy) {
        for (int gx = 0; gx < 3; ++gx) raw.set(gx, gy, nav::GridCellKind::WaterDeep);
    }

    nav::apply_hazard_soft_buffer(raw, 2.2, 4.5);
    nav::WeightedTraversableGrid grid(raw);

    // 1 格紧邻 CliffHigh -> >= 2.2 且有限；2 格双侧夹缝 -> >= 4.5 且有限；Bridge -> 1.0。
    const double edge_c = grid.cell_cost(8, 1);
    const double pinch_c = grid.cell_cost(8, 3);
    const double bridge_c = grid.cell_cost(8, 6);
    EXPECT_TRUE(std::isfinite(edge_c) && edge_c >= 2.2 - 1e-5);
    EXPECT_TRUE(std::isfinite(pinch_c) && pinch_c >= 4.5 - 1e-5);
    EXPECT_NEAR(bridge_c, 1.0, 1e-6);

    // 确认平地/木桥 CC 忽略软缓冲不碎片化，且 WaterDeep 起点可放宽吸附至岸边完成 TSP。
    std::vector<nav::MapObject> targets(3);
    targets[0].id = "t_pinch";
    targets[0].x = targets[0].approach_x = 8.5;
    targets[0].y = targets[0].approach_y = 3.5;
    targets[1].id = "t_bridge";
    targets[1].x = targets[1].approach_x = 8.5;
    targets[1].y = targets[1].approach_y = 6.5;
    targets[2].id = "t_open";
    targets[2].x = targets[2].approach_x = 12.5;
    targets[2].y = targets[2].approach_y = 9.5;
    const auto tsp = nav::plan_partitioned_tsp(grid, {0.5, 6.5}, targets, 0, 2);
    EXPECT_EQ(tsp.ordered_indices.size(), std::size_t{3});
    EXPECT_EQ(tsp.cluster_count, 1);

    // block_jump_cell_edges 封锁全部 8 邻域无向边。
    const int blocked = grid.block_jump_cell_edges(10, 8);
    EXPECT_EQ(blocked, 8);
    constexpr int kDx8[8] = {-1, 0, 1, -1, 1, -1, 0, 1};
    constexpr int kDy8[8] = {-1, -1, -1, 0, 0, 1, 1, 1};
    for (int d = 0; d < 8; ++d) {
        const int nx = 10 + kDx8[d];
        const int ny = 8 + kDy8[d];
        EXPECT_TRUE(grid.is_edge_blacklisted({10, 8, nx, ny}));
        EXPECT_TRUE(grid.is_edge_blacklisted({nx, ny, 10, 8}));
        EXPECT_FALSE(std::isfinite(grid.edge_cost(10, 8, nx, ny)));
    }
}

PETIT_TEST(V6CalibrationCorridorSpotAndFlatAStar) {
    nav::GridData raw{};
    raw.width = 22;
    raw.height = 16;
    raw.tile_size_px = 32.0;
    raw.cells.assign(static_cast<std::size_t>(raw.width * raw.height),
                     static_cast<std::uint8_t>(nav::GridCellKind::Walkable));

    // 在 x=1..4, y=2..4 围出狭窄通道（四周布 CliffHigh，仅向东留 1 格宽出口至开阔区 x>=10）。
    for (int gx = 0; gx < 9; ++gx) {
        raw.set(gx, 2, nav::GridCellKind::CliffHigh);
        raw.set(gx, 4, nav::GridCellKind::CliffHigh);
    }
    raw.set(0, 3, nav::GridCellKind::CliffHigh);
    // 在 x=9 放置一条 Cliff1 直道捷径与 y=3 木桥平路，验证 flat A* 严格 4 邻域零跳跃。
    for (int gy = 0; gy < raw.height; ++gy) {
        if (gy != 3 && gy != 10) raw.set(9, gy, nav::GridCellKind::Cliff1);
    }
    raw.set(9, 3, nav::GridCellKind::Bridge);

    nav::WeightedTraversableGrid grid(raw);
    const std::vector<nav::MapObject> no_obs;

    // 开阔草坪中心 (15.5, 8.5) 应检出有效标定直道。
    const auto open_corridor = nav::find_open_calibration_corridor(grid, {15.5, 8.5}, no_obs, 2.0);
    EXPECT_TRUE(open_corridor.valid);
    EXPECT_TRUE(open_corridor.clear_tiles >= 2.0);

    // 狭缝内 (2.5, 3.5) 无开阔直道，find_nearest_calibration_spot 应沿平路找到开阔区站位。
    EXPECT_FALSE(nav::find_open_calibration_corridor(grid, {2.5, 3.5}, no_obs, 2.0).valid);
    const auto spot = nav::find_nearest_calibration_spot(grid, {2.5, 3.5}, no_obs, 2.0, 24);
    EXPECT_TRUE(spot.has_value());
    EXPECT_TRUE(nav::find_open_calibration_corridor(grid, *spot, no_obs, 2.0).valid);

    // plan_flat_calibration_path：从 (2,3) 到 (14,8) 必须走木桥 (9,3) 绕开 Cliff1，全程 4 邻域零跳跃。
    const auto flat_path = nav::plan_flat_calibration_path(grid, {2, 3}, {14, 8});
    EXPECT_TRUE(flat_path.found);
    EXPECT_TRUE(flat_path.waypoints.size() >= std::size_t{2});
    for (std::size_t i = 0; i < flat_path.waypoints.size(); ++i) {
        const auto& wp = flat_path.waypoints[i];
        EXPECT_FALSE(wp.jump);
        const auto kind = grid.cell_kind(wp.gx, wp.gy);
        EXPECT_TRUE(kind == nav::GridCellKind::Walkable || kind == nav::GridCellKind::Bridge);
        if (i > 0) {
            const int md = std::abs(wp.gx - flat_path.waypoints[i - 1].gx) +
                           std::abs(wp.gy - flat_path.waypoints[i - 1].gy);
            EXPECT_EQ(md, 1);
        }
    }

    // 阻断唯一平路桥梁仅留 Cliff1 时，flat A* 必须拒绝起跳并返回不可达。
    grid.set_cell_kind(9, 3, nav::GridCellKind::Cliff1);
    grid.set_cell_kind(9, 10, nav::GridCellKind::NarrowRiver);
    const auto blocked_path = nav::plan_flat_calibration_path(grid, {2, 3}, {14, 8});
    EXPECT_FALSE(blocked_path.found);
}

PETIT_TEST(V6VoxelDetectorCyanRoofCliffsAndFruitDots) {
    // 合成 384x288（tile=24px, 16x12 栅格）全景：统一覆盖青顶屋 vs 雪地/崖影拒识、4 向悬崖与果树。
    constexpr int kW = 384;
    constexpr int kH = 288;
    petit::Image pano = make_solid(kW, kH, 128, 178, 134);

    // 1. 河东青顶屋 (B=158, G=162, R=95 -> H≈88, S≈105, A≈103, B≈123，不在水域初筛内且在非绿建筑域)。
    fill_rect_bgr(pano, 28, 28, 48, 44, 158, 162, 95);
    // 2. 纯白雪地斑块（低饱和）与冷蓝紫崖影斑块（H≈118, A>=128, B<=108）：均不得误判为建筑。
    fill_rect_bgr(pano, 108, 28, 48, 44, 242, 242, 244);
    fill_rect_bgr(pano, 184, 28, 56, 36, 175, 118, 132);

    // 3. 1 层矮悬崖（高度 7px <= 1.225*9）与多层陡崖（高度 22px > 1.225*9），均低饱和中性暗带。
    fill_rect_bgr(pano, 24, 118, 96, 7, 68, 74, 70);
    fill_rect_bgr(pano, 148, 110, 96, 22, 62, 68, 64);
    // 4. 水平朝向高饱和冷蓝竖直侧崖（width=14, height=58, H≈108, S>=80, L<200, A>=124, B<=116）。
    fill_rect_bgr(pano, 304, 30, 14, 58, 168, 105, 86);

    // 5. 普通绿树与挂果绿树（24x24 树冠 + 窄暗树干 + 果树内 4 颗鲜红橙果点）。
    auto draw_tree = [&](double cx, double cy, bool with_fruit) {
        fill_disk_bgr(pano, cx, cy, 11.5, 42, 132, 54);
        fill_rect_bgr(pano, static_cast<int>(cx) - 3, static_cast<int>(cy) + 10, 6, 8, 34, 48, 72);
        if (with_fruit) {
            fill_rect_bgr(pano, static_cast<int>(cx) - 6, static_cast<int>(cy) - 5, 3, 3, 25, 65, 240);
            fill_rect_bgr(pano, static_cast<int>(cx) + 3, static_cast<int>(cy) - 4, 3, 3, 25, 65, 240);
            fill_rect_bgr(pano, static_cast<int>(cx) - 4, static_cast<int>(cy) + 3, 3, 3, 25, 65, 240);
            fill_rect_bgr(pano, static_cast<int>(cx) + 4, static_cast<int>(cy) + 2, 3, 3, 25, 65, 240);
        }
    };
    draw_tree(84.0, 210.0, false);
    draw_tree(180.0, 210.0, true);

    nav::IslandMeta meta{};
    meta.tile_size_px = 24.0;
    meta.grid_w = kW / 24;
    meta.grid_h = kH / 24;
    meta.pano_w = kW;
    meta.pano_h = kH;

    nav::ClassicalVoxelObjectDetector det;
    const auto res = det.detect(pano.view(), meta);
    EXPECT_TRUE(res.ok());

    bool saw_cyan_bldg = false;
    bool false_bldg_on_snow_or_shadow = false;
    bool saw_plain_tree = false;
    bool saw_fruit_tree = false;
    for (const auto& obj : res.value.objects) {
        const double px = obj.x * meta.tile_size_px;
        const double py = obj.y * meta.tile_size_px;
        if (obj.species == "building") {
            if (px >= 20.0 && px <= 84.0 && py >= 20.0 && py <= 80.0) saw_cyan_bldg = true;
            if (px >= 104.0 && px <= 245.0 && py >= 20.0 && py <= 80.0) false_bldg_on_snow_or_shadow = true;
        } else if (obj.species == "plain" && std::hypot(px - 84.0, py - 210.0) < 28.0) {
            saw_plain_tree = true;
        } else if (obj.species == "fruit" && std::hypot(px - 180.0, py - 210.0) < 28.0) {
            saw_fruit_tree = true;
            EXPECT_TRUE(obj.has_fruit_now);
        }
    }
    EXPECT_TRUE(saw_cyan_bldg);
    EXPECT_FALSE(false_bldg_on_snow_or_shadow);
    EXPECT_TRUE(saw_plain_tree);
    EXPECT_TRUE(saw_fruit_tree);

    int cliff1_cnt = 0;
    int cliff_high_vert = 0;
    int cliff_high_side = 0;
    for (int gy = 0; gy < res.value.grid.height; ++gy) {
        for (int gx = 0; gx < res.value.grid.width; ++gx) {
            const auto k = res.value.grid.get(gx, gy);
            if (k == nav::GridCellKind::Cliff1 && gx >= 1 && gx <= 4 && gy >= 4 && gy <= 5) {
                ++cliff1_cnt;
            }
            if (k == nav::GridCellKind::CliffHigh && gx >= 6 && gx <= 10 && gy >= 4 && gy <= 5) {
                ++cliff_high_vert;
            }
            if (k == nav::GridCellKind::CliffHigh && gx >= 12 && gx <= 13 && gy >= 1 && gy <= 3) {
                ++cliff_high_side;
            }
        }
    }
    EXPECT_TRUE(cliff1_cnt >= 1);
    EXPECT_TRUE(cliff_high_vert >= 1);
    EXPECT_TRUE(cliff_high_side >= 1);
}

// ============================================================================
// 4. 非 16:9 / 20:9 球面参数解析、主点居中、ROI 对称裁剪与 20:9 双瓦片无错位拼接
// ============================================================================

PETIT_TEST(V6SphericalSpecScalingAnd20By9TwoTileStitch) {
    const nav::SphericalUnwarpSpec base{};

    // 1. 1280x720 基准 100% 位一致。
    const auto s720 = nav::resolve_spherical_spec_for_frame(base, 1280, 720);
    EXPECT_NEAR(s720.cx, 640.0, 1e-12);
    EXPECT_NEAR(s720.cy, 360.0, 1e-12);
    EXPECT_NEAR(s720.R_px, 4200.0, 1e-12);
    EXPECT_EQ(s720.roi.x, 90);
    EXPECT_EQ(s720.roi.y, 72);
    EXPECT_EQ(s720.roi.w, 1120);
    EXPECT_EQ(s720.roi.h, 398);

    // 2. 1920x1080（16:9, s = 1.5）：主点居中、R_px 等比缩放、ROI 等比精确 1.5x。
    const auto s1080 = nav::resolve_spherical_spec_for_frame(base, 1920, 1080);
    EXPECT_FALSE(s1080.auto_scale_from_720p);
    EXPECT_NEAR(s1080.cx, 960.0, 1e-9);
    EXPECT_NEAR(s1080.cy, 540.0, 1e-9);
    EXPECT_NEAR(s1080.R_px, 6300.0, 1e-9);
    EXPECT_EQ(s1080.roi.x, 135);
    EXPECT_EQ(s1080.roi.y, 108);
    EXPECT_EQ(s1080.roi.w, 1680);
    EXPECT_EQ(s1080.roi.h, 597);
    // 幂等性：已解析 spec 再次传入不得二次缩放。
    const auto s1080_again = nav::resolve_spherical_spec_for_frame(s1080, 1920, 1080);
    EXPECT_NEAR(s1080_again.R_px, s1080.R_px, 1e-9);
    EXPECT_EQ(s1080_again.roi.w, s1080.roi.w);

    // 3. 1584x720（20:9 等高 720p, s = 1.0）：主点严格对齐 792x360、R_px 保持 4200、左右留白 90/70。
    const auto s1584 = nav::resolve_spherical_spec_for_frame(base, 1584, 720);
    EXPECT_NEAR(s1584.cx, 792.0, 1e-9);
    EXPECT_NEAR(s1584.cy, 360.0, 1e-9);
    EXPECT_NEAR(s1584.R_px, 4200.0, 1e-9);
    EXPECT_EQ(s1584.roi.x, 90);
    EXPECT_EQ(s1584.roi.y, 72);
    EXPECT_EQ(s1584.roi.w, 1424);
    EXPECT_EQ(s1584.roi.h, 398);
    EXPECT_EQ(1584 - s1584.roi.right(), 70);

    // 4. 2780x1264（20:9 RMX3888, s = 1264/720）：主点居中、曲率按高度缩放、ROI 留白对称避让 HUD。
    const double s_rmx = 1264.0 / 720.0;
    const auto s2780 = nav::resolve_spherical_spec_for_frame(base, 2780, 1264);
    EXPECT_NEAR(s2780.cx, 1390.0, 1e-9);
    EXPECT_NEAR(s2780.cy, 632.0, 1e-9);
    EXPECT_NEAR(s2780.R_px, 4200.0 * s_rmx, 1e-6);
    EXPECT_EQ(s2780.roi.x, static_cast<int>(std::lround(90.0 * s_rmx)));
    EXPECT_EQ(s2780.roi.y, static_cast<int>(std::lround(72.0 * s_rmx)));
    EXPECT_EQ(2780 - s2780.roi.right(), static_cast<int>(std::lround(70.0 * s_rmx)));
    EXPECT_EQ(1264 - s2780.roi.bottom(), static_cast<int>(std::lround(250.0 * s_rmx)));
    // ROI 水平中点与主点之差严格等于 720p 下 +10px 左侧避让偏置按 s 缩放。
    const double roi_mid_x = static_cast<double>(s2780.roi.x) + static_cast<double>(s2780.roi.w) * 0.5;
    EXPECT_NEAR(roi_mid_x - s2780.cx, 10.0 * s_rmx, 1.5);

    // 验证 2780x1264 下 LUT 构建与往返投影精度 < 1e-6 px（直接传默认 base 自动解析）。
    const auto lut_2780 = nav::build_spherical_remap_lut(2780, 1264, base);
    EXPECT_FALSE(lut_2780.empty());
    EXPECT_TRUE(lut_2780.src_is_full_frame);
    EXPECT_EQ(lut_2780.width, s2780.roi.w);
    EXPECT_EQ(lut_2780.height, s2780.roi.h);
    const std::array<nav::Vec2d, 4> kPts2780 = {{
        {1390.0, 480.0},
        {520.0, 340.0},
        {2260.0, 620.0},
        {1390.0, 900.0},
    }};
    for (const auto& pt : kPts2780) {
        const auto u = nav::project_frame_pt_to_unwarped(pt.x, pt.y, lut_2780, base);
        EXPECT_TRUE(u.has_value());
        const auto b = nav::unwarped_pt_to_frame_pt(u->x, u->y, lut_2780, base);
        EXPECT_TRUE(b.has_value());
        EXPECT_TRUE(std::hypot(b->x - pt.x, b->y - pt.y) < 1e-6);
    }

    // 5. 20:9（1584x720 与 2780x1264）球面畸变双瓦片无错位拼接：
    //    在平面世界画布上生成高频非周期地貌纹理与独特地标，用球面正向投影生成水平偏移（~60% 重叠）的
    //    20:9 全画幅（含 ROI 外部强对比静态 HUD 条），调用 stitch_panorama_grid_advanced 验证亚像素零错位恢复。
    auto verify_20_9_two_tile_stitch = [&](int fw, int fh, int dx_true) {
        const auto sp = nav::resolve_spherical_spec_for_frame(base, fw, fh);
        const auto lut = nav::build_spherical_remap_lut(fw, fh, base);
        EXPECT_FALSE(lut.empty());
        EXPECT_TRUE(lut.src_is_full_frame);
        EXPECT_EQ(lut.width, sp.roi.w);
        EXPECT_EQ(lut.height, sp.roi.h);

        const int ww = lut.width + dx_true + 320;
        const int wh = lut.height + 320;
        petit::Image world(ww, wh, petit::PixelFormat::BGR24, 0);
        for (int y = 0; y < wh; ++y) {
            std::uint8_t* row = world.row(y);
            for (int x = 0; x < ww; ++x) {
                std::uint32_t h = (static_cast<std::uint32_t>(x) * 73856093u) ^
                                  (static_cast<std::uint32_t>(y) * 19349663u);
                h ^= h >> 13;
                h *= 1274126177u;
                h ^= h >> 16;
                const double grain = static_cast<double>(h & 255u) / 255.0 - 0.5;
                const double fx = static_cast<double>(x);
                const double fy = static_cast<double>(y);
                const double v = 108.0 + 38.0 * std::sin(fx * 0.08 + fy * 0.05) +
                                 32.0 * std::cos(fx * 0.13 - fy * 0.11) + 42.0 * grain;
                row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(v - 12.0, 20.0, 236.0));
                row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(v + 24.0, 20.0, 236.0));
                row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(v - 6.0, 20.0, 236.0));
            }
        }
        fill_rect_bgr(world, 320, 220, 76, 56, 195, 155, 55);
        fill_rect_bgr(world, ww / 2 - 40, wh / 2 - 30, 84, 62, 75, 205, 155);
        fill_rect_bgr(world, ww - 420, wh - 280, 78, 54, 90, 115, 205);

        auto render_frame = [&](int world_ox, int world_oy) -> petit::Image {
            petit::Image frame = make_solid(fw, fh, 32, 34, 38);
            // 在 ROI 外部绘制高对比静态 HUD 块，确认按 20:9 解析的 ROI 严格避让 HUD 不渗入拼接。
            fill_rect_bgr(frame, 0, 0, fw, std::max(1, sp.roi.y - 4), 235, 235, 235);
            fill_rect_bgr(frame, 0, std::min(fh, sp.roi.bottom() + 4), fw,
                          std::max(0, fh - sp.roi.bottom() - 4), 220, 220, 220);
            fill_rect_bgr(frame, 0, sp.roi.y, std::max(1, sp.roi.x - 4), sp.roi.h, 210, 210, 210);
            fill_rect_bgr(frame, std::min(fw, sp.roi.right() + 4), sp.roi.y,
                          std::max(0, fw - sp.roi.right() - 4), sp.roi.h, 210, 210, 210);

            for (int fy = sp.roi.y; fy < sp.roi.bottom(); ++fy) {
                std::uint8_t* dst_row = frame.row(fy);
                for (int fx = sp.roi.x; fx < sp.roi.right(); ++fx) {
                    const auto u = nav::project_frame_pt_to_unwarped(
                        static_cast<double>(fx), static_cast<double>(fy), lut, base);
                    if (!u.has_value()) continue;
                    const double wx = u->x + static_cast<double>(world_ox);
                    const double wy = u->y + static_cast<double>(world_oy);
                    const int ix = static_cast<int>(std::floor(wx));
                    const int iy = static_cast<int>(std::floor(wy));
                    if (ix < 0 || iy < 0 || ix + 1 >= world.width() || iy + 1 >= world.height()) continue;
                    const double ax = wx - ix;
                    const double ay = wy - iy;
                    const std::uint8_t* p00 = world.ptr(ix, iy);
                    const std::uint8_t* p10 = world.ptr(ix + 1, iy);
                    const std::uint8_t* p01 = world.ptr(ix, iy + 1);
                    const std::uint8_t* p11 = world.ptr(ix + 1, iy + 1);
                    for (int c = 0; c < 3; ++c) {
                        const double top = p00[c] * (1.0 - ax) + p10[c] * ax;
                        const double bot = p01[c] * (1.0 - ax) + p11[c] * ax;
                        dst_row[fx * 3 + c] = static_cast<std::uint8_t>(std::lround(top * (1.0 - ay) + bot * ay));
                    }
                }
            }
            return frame;
        };

        std::vector<nav::StitchTileInput> tiles(2);
        tiles[0] = {render_frame(160, 160), 0, 0, std::nullopt};
        tiles[1] = {render_frame(160 + dx_true, 160), 1, 0, std::nullopt};

        nav::AdvancedStitchConfig acfg{};
        acfg.apply_spherical_unwarp = true;
        acfg.enable_huber_irls = true;
        acfg.enable_affine_6dof = false; // 验证纯球面展平 + 刚体配准在 20:9 下本身无畸变错位
        const auto stitched = nav::stitch_panorama_grid_advanced(tiles, acfg);
        EXPECT_TRUE(stitched.ok());
        EXPECT_EQ(stitched.value.stitched_count, 2);
        EXPECT_TRUE(stitched.value.min_pair_ncc >= 0.88);
        const double est_dx = stitched.value.tile_origins_px[1].x - stitched.value.tile_origins_px[0].x;
        const double est_dy = stitched.value.tile_origins_px[1].y - stitched.value.tile_origins_px[0].y;
        EXPECT_NEAR(est_dx, static_cast<double>(dx_true), 1.5);
        EXPECT_NEAR(est_dy, 0.0, 1.5);
    };

    verify_20_9_two_tile_stitch(1584, 720, 560);
    verify_20_9_two_tile_stitch(2780, 1264, 980);
}

// ============================================================================
// 5. 黄昏橄榄绿外海体素/海岸方位、M 图健壮开闭缩放、无惯性扫图与遮罩羽化回归
// ============================================================================

PETIT_TEST(V6SunsetOliveOceanVoxelAndCoastBearing) {
    auto draw_tree = [](petit::Image& img, double cx, double cy) {
        fill_disk_bgr(img, cx, cy, 11.5, 42, 132, 54);
        fill_rect_bgr(img, static_cast<int>(cx) - 3, static_cast<int>(cy) + 10, 6, 8, 34, 48, 72);
    };

    // 1. 日间晴天绿草岛回归（BGR(75,145,85) 绿草 + 树冠 + 25% 灰白广场 BGR(195,195,195)，无蓝海）：
    //    border_land_ratio 必须 > 0.85、体素绝不把绿草泛洪为 WaterDeep、find_nearest_map_coast_bearing 必须返回 nullopt！
    {
        constexpr int kW = 512;
        constexpr int kH = 384;
        petit::Image day_pano = make_solid(kW, kH, 75, 145, 85);
        // 25% 面积灰白广场（256x192）
        fill_rect_bgr(day_pano, 128, 96, 256, 192, 195, 195, 195);
        draw_tree(day_pano, 64.0, 64.0);
        draw_tree(day_pano, 440.0, 120.0);
        draw_tree(day_pano, 88.0, 300.0);
        draw_tree(day_pano, 420.0, 310.0);

        for (int side = 0; side < 4; ++side) {
            EXPECT_TRUE(nav::border_land_ratio(day_pano.view(), side, 28) > 0.85);
        }

        nav::IslandMeta dmeta{};
        dmeta.tile_size_px = 24.0;
        dmeta.pano_w = kW;
        dmeta.pano_h = kH;
        dmeta.grid_w = kW / 24;
        dmeta.grid_h = kH / 24;
        nav::ClassicalVoxelObjectDetector det;
        const auto dres = det.detect(day_pano.view(), dmeta);
        EXPECT_TRUE(dres.ok());
        int day_water_deep = 0;
        for (int gy = 0; gy < dres.value.grid.height; ++gy) {
            for (int gx = 0; gx < dres.value.grid.width; ++gx) {
                if (dres.value.grid.get(gx, gy) == nav::GridCellKind::WaterDeep) ++day_water_deep;
            }
        }
        EXPECT_EQ(day_water_deep, 0);

        // 1280x720 日间绿草 + 25% 灰白广场 + 树冠（无海）：必须返回 nullopt。
        petit::Image day_map = make_solid(1280, 720, 75, 145, 85);
        fill_rect_bgr(day_map, 320, 180, 640, 360, 195, 195, 195);
        draw_tree(day_map, 200.0, 260.0);
        draw_tree(day_map, 1080.0, 260.0);
        EXPECT_FALSE(nav::find_nearest_map_coast_bearing(day_map.view(), {640.0, 270.0}).has_value());
    }

    // 2. 黄昏暖光橄榄绿环岛外海全景图：暖雪地 RGB(211,212,109) + 平滑橄榄绿外海 RGB(104,224,96)/(58,120,49)。
    constexpr int kW = 512;
    constexpr int kH = 384;
    petit::Image pano(kW, kH, petit::PixelFormat::BGR24, 0);
    // 四向黄昏橄榄绿外海（保留黑色外缘无效区验证贴 valid==0 泛洪）。
    fill_rect_bgr(pano, 16, 16, kW - 32, kH / 2 - 16, 85, 162, 126);      // north_sea
    fill_rect_bgr(pano, 16, kH / 2, kW - 32, kH / 2 - 16, 96, 224, 104);  // south_sea RGB(104,224,96)
    fill_rect_bgr(pano, 16, 80, 110, kH - 160, 49, 120, 58);              // west_sea  RGB(58,120,49)
    fill_rect_bgr(pano, kW - 126, 80, 110, kH - 160, 22, 66, 31);         // east_sea

    // 中央暖雪地岛屿（RGB(211,212,109) -> BGR(109,212,211)），外圈略带暖沙滩边。
    fill_rect_bgr(pano, 128, 96, 256, 192, 110, 180, 210);
    fill_rect_bgr(pano, 140, 108, 232, 168, 109, 212, 211);

    // 岛内 1 栋真实非绿建筑（深红棕屋顶）与 2 棵树。
    fill_rect_bgr(pano, 168, 132, 56, 44, 65, 85, 195);
    draw_tree(pano, 275.0, 165.0);
    draw_tree(pano, 320.0, 215.0);

    // 四边海面有效区（去掉 16px 黑边后）的陆地占比必须 < 0.12，触发自适应停扫。
    const petit::ImageView inner = pano.subview({16, 16, kW - 32, kH - 32});
    for (int side = 0; side < 4; ++side) {
        EXPECT_TRUE(nav::border_land_ratio(inner, side, 28) < 0.12);
    }

    nav::IslandMeta meta{};
    meta.tile_size_px = 24.0;
    meta.pano_w = kW;
    meta.pano_h = kH;
    meta.grid_w = kW / 24;
    meta.grid_h = kH / 24;

    nav::ClassicalVoxelObjectDetector det;
    const auto res = det.detect(pano.view(), meta);
    EXPECT_TRUE(res.ok());

    const auto& g = res.value.grid;
    int water_deep_cnt = 0;
    int ocean_ring_bldg_cnt = 0;
    int total_cells = g.width * g.height;
    for (int gy = 0; gy < g.height; ++gy) {
        for (int gx = 0; gx < g.width; ++gx) {
            const auto k = g.get(gx, gy);
            if (k == nav::GridCellKind::WaterDeep) ++water_deep_cnt;
            const bool in_ocean_ring = (gx <= 3 || gx >= g.width - 4 || gy <= 2 || gy >= g.height - 3);
            if (in_ocean_ring && k == nav::GridCellKind::Building) ++ocean_ring_bldg_cnt;
        }
    }
    const double water_ratio = static_cast<double>(water_deep_cnt) / static_cast<double>(std::max(1, total_cells));
    EXPECT_TRUE(water_ratio >= 0.35);
    EXPECT_EQ(ocean_ring_bldg_cnt, 0);

    // 绝不允许在环岛海面上检出假 Building 对象。
    int false_ocean_bldg_objs = 0;
    for (const auto& obj : res.value.objects) {
        if (obj.species != "building") continue;
        const double px = obj.x * meta.tile_size_px;
        const double py = obj.y * meta.tile_size_px;
        if (px < 128.0 || px > 384.0 || py < 96.0 || py > 288.0) {
            ++false_ocean_bldg_objs;
        }
    }
    EXPECT_EQ(false_ocean_bldg_objs, 0);

    // 3. 黄昏橄榄绿外海海岸方位角：西侧触边平滑黄昏海面 -> 必须精确返回正西 (-90°)。
    petit::Image sunset_coast = make_solid(1280, 720, 109, 212, 211);
    fill_rect_bgr(sunset_coast, 72, 30, 260, 485, 49, 120, 58); // 西侧触边黄昏橄榄绿外海 RGB(58,120,49)
    const auto bearing_w = nav::find_nearest_map_coast_bearing(sunset_coast.view(), {640.0, 270.0});
    EXPECT_TRUE(bearing_w.has_value());
    EXPECT_TRUE(std::abs(nav::angle_diff_deg(*bearing_w, -90.0)) < 15.0);

    // 4. 100% 纯绿草内陆无海画面不得幻觉出海岸方位角。
    const petit::Image pure_grass = make_solid(1280, 720, 75, 145, 85);
    EXPECT_FALSE(nav::find_nearest_map_coast_bearing(pure_grass.view(), {640.0, 270.0}).has_value());
}

PETIT_TEST(V6MobileMapOpenCloseZoomAndRescueGuard) {
    struct FakeClock final : public petit::IClock {
        double t = 50.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override {
            if (s > 0.0) t += s;
        }
    };
    struct TraceTouch final : public petit::ITouchBackend {
        struct Op {
            std::string kind;
            int contact = 0;
            int x1 = 0, y1 = 0, x2 = 0, y2 = 0;
            int dur_ms = 0;
            double t = 0.0;
        };
        const FakeClock* clk = nullptr;
        std::vector<Op> ops;
        int max_contact = -1;
        int scroll_drags = 0;
        double last_move_t = 0.0;
        std::vector<double> end_holds;

        explicit TraceTouch(const FakeClock* c) : clk(c) {}
        double now() const { return clk ? clk->now_s() : 0.0; }
        bool touch_down(int c, int x, int y, int) override {
            max_contact = std::max(max_contact, c);
            ops.push_back({"down", c, x, y, 0, 0, 0, now()});
            last_move_t = now();
            return true;
        }
        bool touch_move(int c, int x, int y, int) override {
            max_contact = std::max(max_contact, c);
            ops.push_back({"move", c, x, y, 0, 0, 0, now()});
            last_move_t = now();
            return true;
        }
        bool touch_up(int c) override {
            max_contact = std::max(max_contact, c);
            const double ts = now();
            ops.push_back({"up", c, 0, 0, 0, 0, 0, ts});
            if (c == 0) {
                end_holds.push_back(ts - last_move_t);
                ++scroll_drags;
            }
            return true;
        }
        bool click(int x, int y, int c, int) override {
            max_contact = std::max(max_contact, c);
            ops.push_back({"click", c, x, y, 0, 0, 0, now()});
            return true;
        }
        bool swipe(int x1, int y1, int x2, int y2, int dur_ms, int c, int) override {
            max_contact = std::max(max_contact, c);
            ops.push_back({"swipe", c, x1, y1, x2, y2, dur_ms, now()});
            ++scroll_drags;
            return true;
        }
    };
    struct ScriptFrames final : public petit::IFrameSource {
        std::function<petit::Image(int)> fn;
        int idx = 0;
        explicit ScriptFrames(std::function<petit::Image(int)> f) : fn(std::move(f)) {}
        petit::Result<petit::Image> capture() override { return petit::Result<petit::Image>::success(fn(idx++)); }
    };
    struct ScriptOcr final : public petit::IOcrProvider {
        std::function<std::vector<petit::OcrHit>(const petit::Rect&)> fn;
        explicit ScriptOcr(std::function<std::vector<petit::OcrHit>(const petit::Rect&)> f) : fn(std::move(f)) {}
        std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
            return fn ? fn(roi) : std::vector<petit::OcrHit>{};
        }
    };

    petit::CoordMapper mapper(1280, 720);
    const petit::Image blank = make_solid(1280, 720, 120, 120, 120);

    // 1. open_mobile_map：点手机钮校验展开后，第 2 轮中轴下滑才命中独立「地图」，必须点击标签上方图标中心 (306,351) 并正向验证大地图后返回 true。
    {
        FakeClock clk;
        TraceTouch tb(&clk);
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptFrames frames([&](int) { return blank; });
        ScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            bool clicked_phone = false;
            bool clicked_map = false;
            for (const auto& op : tb.ops) {
                if (op.kind == "click" && op.x1 == 62 && op.y1 == 34) clicked_phone = true;
                if (op.kind == "click" && op.x1 == 306 && op.y1 == 351) clicked_map = true;
            }
            if (clicked_map) {
                if (roi.x >= 800 && roi.y <= 40) return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
                return {};
            }
            if (clicked_phone && roi == mapper.roi("phone_apps")) {
                std::vector<petit::OcrHit> hits = {
                    {"友呼", {180, 180, 60, 40}, 0.99},
                    {"奇物商城", {280, 180, 96, 40}, 0.99},
                };
                if (tb.scroll_drags == 2) {
                    hits.push_back({"地图", {276, 385, 60, 40}, 0.99});
                }
                return hits;
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        EXPECT_TRUE(nav::open_mobile_map(ctx, 0.2));
        EXPECT_EQ(tb.scroll_drags, 2);
        EXPECT_EQ(guard.active_count(), 0);
        int phone_clicks = 0, map_clicks = 0;
        for (const auto& op : tb.ops) {
            if (op.kind == "click" && op.x1 == 62 && op.y1 == 34) ++phone_clicks;
            if (op.kind == "click" && op.x1 == 306 && op.y1 == 351) ++map_clicks;
        }
        EXPECT_EQ(phone_clicks, 1);
        EXPECT_EQ(map_clicks, 1);
    }

    // 2. open_mobile_map：若已在手机菜单内（OCR 命中「友呼」），严禁重复点击手机按钮 (62,34)，点完地图图标后正向确认返回 true。
    {
        FakeClock clk;
        TraceTouch tb(&clk);
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Accessibility));
        ScriptFrames frames([&](int) { return blank; });
        ScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            bool clicked_map = false;
            for (const auto& op : tb.ops) {
                if (op.kind == "click" && op.x1 == 306 && op.y1 == 351) clicked_map = true;
            }
            if (clicked_map) {
                if (roi.x >= 800 && roi.y <= 40) return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
                return {};
            }
            if (roi == mapper.roi("phone_apps")) {
                return {{"友呼", {180, 180, 60, 40}, 0.99}, {"地图", {276, 385, 60, 40}, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        EXPECT_TRUE(nav::open_mobile_map(ctx, 0.2));
        int phone_clicks = 0, map_clicks = 0;
        for (const auto& op : tb.ops) {
            if (op.kind == "click" && op.x1 == 62 && op.y1 == 34) ++phone_clicks;
            if (op.kind == "click" && op.x1 == 306 && op.y1 == 351) ++map_clicks;
        }
        EXPECT_EQ(phone_clicks, 0);
        EXPECT_EQ(map_clicks, 1);
    }

    // 3. open_mobile_map：点完地图图标后误弹「呼叫救援」+「取消」弹窗 -> 自动点击「取消」并返回 false。
    {
        FakeClock clk;
        TraceTouch tb(&clk);
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Accessibility));
        ScriptFrames frames([&](int) { return blank; });
        ScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            bool clicked_phone = false;
            bool clicked_map = false;
            for (const auto& op : tb.ops) {
                if (op.kind == "click" && op.x1 == 62 && op.y1 == 34) clicked_phone = true;
                if (op.kind == "click" && op.x1 == 306 && op.y1 == 351) clicked_map = true;
            }
            if (clicked_map) {
                if (roi.x >= 160 && roi.w >= 800) {
                    return {{"被困住了，呼叫救援", {340, 260, 400, 60}, 0.99},
                            {"取消", {460, 470, 80, 40}, 0.99}};
                }
                return {};
            }
            if (clicked_phone && roi == mapper.roi("phone_apps")) {
                return {{"友呼", {180, 180, 60, 40}, 0.99}, {"地图", {276, 385, 60, 40}, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        EXPECT_FALSE(nav::open_mobile_map(ctx, 0.2));
        bool saw_cancel = false;
        for (const auto& op : tb.ops) {
            if (op.kind == "click" && op.x1 == 500 && op.y1 == 490) saw_cancel = true;
        }
        EXPECT_TRUE(saw_cancel);
    }

    // 3b. open_mobile_map：点完地图后 OCR 命中「呼叫救援」但漏识「取消」-> 必须走实测兜底 (945,397) 并返回 false。
    {
        FakeClock clk;
        TraceTouch tb(&clk);
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Accessibility));
        ScriptFrames frames([&](int) { return blank; });
        ScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            bool clicked_phone = false;
            bool clicked_map = false;
            for (const auto& op : tb.ops) {
                if (op.kind == "click" && op.x1 == 62 && op.y1 == 34) clicked_phone = true;
                if (op.kind == "click" && op.x1 == 306 && op.y1 == 351) clicked_map = true;
            }
            if (clicked_map) {
                if (roi.x >= 160 && roi.w >= 800) {
                    return {{"被困住了，要呼叫络米星联的救援吗？", {320, 240, 480, 60}, 0.99}};
                }
                return {};
            }
            if (clicked_phone && roi == mapper.roi("phone_apps")) {
                return {{"友呼", {180, 180, 60, 40}, 0.99}, {"地图", {276, 385, 60, 40}, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        EXPECT_FALSE(nav::open_mobile_map(ctx, 0.2));
        bool saw_fallback_cancel = false;
        for (const auto& op : tb.ops) {
            if (op.kind == "click" && op.x1 == 945 && op.y1 == 397) saw_fallback_cancel = true;
        }
        EXPECT_TRUE(saw_fallback_cancel);
    }

    // 3c. open_mobile_map：点完地图后若仍停留在手机菜单（OCR 仍见「友呼」），必须顺手关闭手机 (83,71) 并返回 false。
    {
        FakeClock clk;
        TraceTouch tb(&clk);
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Accessibility));
        ScriptFrames frames([&](int) { return blank; });
        ScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            for (const auto& op : tb.ops) {
                if (op.kind == "click" && op.x1 == 83 && op.y1 == 71) return {};
            }
            if (roi == mapper.roi("phone_apps")) {
                return {{"友呼", {180, 180, 60, 40}, 0.99}, {"地图", {276, 385, 60, 40}, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        EXPECT_FALSE(nav::open_mobile_map(ctx, 0.2));
        int phone_close_clicks = 0;
        for (const auto& op : tb.ops) {
            if (op.kind == "click" && op.x1 == 83 && op.y1 == 71) ++phone_close_clicks;
        }
        EXPECT_EQ(phone_close_clicks, 1);
    }

    // 4. close_mobile_map：首次点 (1212,54) 后截屏仍见高置信橙箭头且无世界 HUD -> 补点 1 次 (1212,54)。
    {
        FakeClock clk;
        TraceTouch tb(&clk);
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::Image still_map = make_solid(1280, 720, 109, 216, 216);
        draw_orange_arrow(still_map, 640.0, 320.0, 0.0);
        ScriptFrames frames([&](int) { return still_map; });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        EXPECT_TRUE(nav::close_mobile_map(ctx, 0.2));
        int close_clicks = 0;
        for (const auto& op : tb.ops) {
            if (op.kind == "click" && op.x1 == 1212 && op.y1 == 54) ++close_clicks;
        }
        EXPECT_EQ(close_clicks, 2);
    }

    // 4b. close_mobile_map：关闭大地图后游戏退回到手机应用菜单（OCR 命中「友呼」），必须自动点击 (83,71) 回到主世界！
    {
        FakeClock clk;
        TraceTouch tb(&clk);
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptFrames frames([&](int) { return blank; });
        ScriptOcr ocr([&](const petit::Rect&) -> std::vector<petit::OcrHit> {
            bool map_closed = false;
            bool phone_closed = false;
            for (const auto& op : tb.ops) {
                if (op.kind == "click" && op.x1 == 1212 && op.y1 == 54) map_closed = true;
                if (op.kind == "click" && op.x1 == 83 && op.y1 == 71) phone_closed = true;
            }
            if (map_closed && !phone_closed) {
                return {{"友呼", {180, 180, 60, 40}, 0.99}, {"星海唤舟", {300, 180, 80, 40}, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        EXPECT_TRUE(nav::close_mobile_map(ctx, 0.2));
        int map_close_clicks = 0, phone_close_clicks = 0;
        for (const auto& op : tb.ops) {
            if (op.kind == "click" && op.x1 == 1212 && op.y1 == 54) ++map_close_clicks;
            if (op.kind == "click" && op.x1 == 83 && op.y1 == 71) ++phone_close_clicks;
        }
        EXPECT_EQ(map_close_clicks, 1);
        EXPECT_EQ(phone_close_clicks, 1);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 4c. close_mobile_map：若当前已经处于主世界闲置 HUD（is_idle_hud==true），直接返回 true 且 0 次点击 (1212,54)（绝不误开背包）。
    {
        struct AlwaysIdleHud final : public petit::IHudProbe {
            bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
            bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return false; }
        };
        FakeClock clk;
        TraceTouch tb(&clk);
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptFrames frames([&](int) { return blank; });
        AlwaysIdleHud idle_hud;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.hud_probe = &idle_hud;

        EXPECT_TRUE(nav::close_mobile_map(ctx, 0.45));
        EXPECT_TRUE(tb.ops.empty());
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 4d. close_mobile_map：点完 (1212,54) 延时 0.75s 过渡动画后才弹出手机应用菜单，1.3s 轮询必须捕获并点击 (83,71) 回到主世界。
    {
        FakeClock clk;
        TraceTouch tb(&clk);
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptFrames frames([&](int) { return blank; });
        ScriptOcr ocr([&](const petit::Rect&) -> std::vector<petit::OcrHit> {
            double map_close_t = -1.0;
            bool phone_closed = false;
            for (const auto& op : tb.ops) {
                if (op.kind == "click" && op.x1 == 1212 && op.y1 == 54 && map_close_t < 0.0) {
                    map_close_t = op.t;
                }
                if (op.kind == "click" && op.x1 == 83 && op.y1 == 71) phone_closed = true;
            }
            if (map_close_t >= 0.0 && !phone_closed && (clk.now_s() - map_close_t) >= 0.72) {
                return {{"友呼", {180, 180, 60, 40}, 0.99}, {"星海唤舟", {300, 180, 80, 40}, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        EXPECT_TRUE(nav::close_mobile_map(ctx, 0.45));
        int map_close_clicks = 0, phone_close_clicks = 0;
        for (const auto& op : tb.ops) {
            if (op.kind == "click" && op.x1 == 1212 && op.y1 == 54) ++map_close_clicks;
            if (op.kind == "click" && op.x1 == 83 && op.y1 == 71) ++phone_close_clicks;
        }
        EXPECT_EQ(map_close_clicks, 1);
        EXPECT_EQ(phone_close_clicks, 1);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 5. ensure_min_map_zoom：所有后端统一连点 6 次 (54,452)（不再白等 8s，也不发多指接触）。
    {
        FakeClock clk;
        TraceTouch tb(&clk);
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Accessibility));
        petit::TaskContext ctx{};
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        const double t0 = clk.now_s();
        EXPECT_TRUE(nav::ensure_min_map_zoom(ctx, false, 8.0));
        EXPECT_TRUE(tb.max_contact <= 0);
        EXPECT_TRUE(clk.now_s() - t0 < 2.0);
        int minus_clicks = 0;
        for (const auto& op : tb.ops) {
            if (op.kind == "click" && op.x1 == 54 && op.y1 == 452) ++minus_clicks;
        }
        EXPECT_EQ(minus_clicks, 6);
    }
    {
        FakeClock clk;
        TraceTouch tb(&clk);
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::TaskContext ctx{};
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        EXPECT_TRUE(nav::ensure_min_map_zoom(ctx, false, 8.0));
        EXPECT_TRUE(tb.max_contact <= 0);
        int minus_clicks = 0;
        for (const auto& op : tb.ops) {
            if (op.kind == "click" && op.x1 == 54 && op.y1 == 452) ++minus_clicks;
        }
        EXPECT_EQ(minus_clicks, 6);
        EXPECT_EQ(guard.active_count(), 0);
    }
}

PETIT_TEST(V6NoInertiaSweepStridesAndEnhancedMaskBlend) {
    // 1. 无惯性全岛扫图步幅验证（Shizuku 12 步匀速 + 80ms 终点停顿，且横滑<=426px、纵滑<=160px、不越界 vp_roi）。
    struct SweepClock final : public petit::IClock {
        double t = 10.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override {
            if (s > 0.0) t += s;
        }
    };
    struct DragSpan {
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        int move_steps = 0;
        double end_hold_s = 0.0;
    };
    struct SweepTouch final : public petit::ITouchBackend {
        const SweepClock* clk = nullptr;
        bool active = false;
        DragSpan cur{};
        double last_move_t = 0.0;
        std::vector<DragSpan> drags;
        std::vector<int> swipe_durs;
        int max_contact = -1;

        explicit SweepTouch(const SweepClock* c) : clk(c) {}
        double now() const { return clk ? clk->now_s() : 0.0; }
        bool touch_down(int c, int x, int y, int) override {
            max_contact = std::max(max_contact, c);
            if (c == 0) {
                active = true;
                cur = {x, y, x, y, 0, 0.0};
                last_move_t = now();
            }
            return true;
        }
        bool touch_move(int c, int x, int y, int) override {
            max_contact = std::max(max_contact, c);
            if (c == 0 && active) {
                cur.x1 = x;
                cur.y1 = y;
                ++cur.move_steps;
                last_move_t = now();
            }
            return true;
        }
        bool touch_up(int c) override {
            max_contact = std::max(max_contact, c);
            if (c == 0 && active) {
                cur.end_hold_s = now() - last_move_t;
                drags.push_back(cur);
                active = false;
            }
            return true;
        }
        bool phone_open = false;
        bool map_open = false;
        bool click(int x, int y, int c, int) override {
            max_contact = std::max(max_contact, c);
            if (std::abs(x - 62) <= 6 && std::abs(y - 34) <= 6) {
                phone_open = true;
                map_open = false;
            } else if (std::abs(x - 306) <= 8 && std::abs(y - 351) <= 8) {
                phone_open = false;
                map_open = true;
            } else if (std::abs(x - 1212) <= 8 && std::abs(y - 54) <= 8) {
                phone_open = false;
                map_open = false;
            }
            return true;
        }
        bool swipe(int, int, int, int, int dur_ms, int c, int) override {
            max_contact = std::max(max_contact, c);
            swipe_durs.push_back(dur_ms);
            return true;
        }
    };
    struct SweepFrames final : public petit::IFrameSource {
        int idx = 0;
        petit::Result<petit::Image> capture() override {
            // 每帧稍微变换亮度确保 is_strip_unchanged 返回 false，从而跑完 2x2 蛇形网格。
            const auto v = static_cast<std::uint8_t>(140 + ((idx++ * 17) % 60));
            return petit::Result<petit::Image>::success(make_solid(1280, 720, v, v, v));
        }
    };
    struct SweepOcr final : public petit::IOcrProvider {
        const SweepTouch* tb = nullptr;
        std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
            if (tb != nullptr && tb->map_open) {
                if (roi.x >= 800 && roi.y <= 40) return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
                return {};
            }
            if (tb != nullptr && tb->phone_open && roi.x < 420 && roi.y > 100) {
                return {{"友呼", {180, 180, 60, 40}, 0.99}, {"地图", {276, 385, 60, 40}, 0.99}};
            }
            return {};
        }
    };

    V6TempDir tmp("sweep_strides");
    petit::CoordMapper mapper(1280, 720);
    const petit::Rect vp_roi = nav::SphericalUnwarpSpec{}.roi; // {90, 72, 1120, 398}

    {
        SweepClock clk;
        SweepTouch tb(&clk);
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        SweepFrames frames;
        SweepOcr ocr;
        ocr.tb = &tb;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        nav::IslandMapInitConfig cfg{};
        cfg.pi_root = tmp.path;
        cfg.sweep_mode = "fixed_grid";
        cfg.grid_cols = 2;
        cfg.grid_rows = 2;
        cfg.overlap_ratio = 0.35;
        cfg.run_auto_calibration = false;
        (void)petit::run_island_map_init(ctx, cfg);
        EXPECT_EQ(guard.active_count(), 0);

        // 剔除捏合（step=6），仅检验 12 步无惯性地图拖动。
        int h_drags = 0, v_drags = 0;
        for (const auto& d : tb.drags) {
            if (d.move_steps != 12) continue;
            EXPECT_TRUE(d.end_hold_s >= 0.075);
            EXPECT_TRUE(d.x0 >= vp_roi.x && d.x0 <= vp_roi.right());
            EXPECT_TRUE(d.x1 >= vp_roi.x && d.x1 <= vp_roi.right());
            EXPECT_TRUE(d.y0 >= vp_roi.y && d.y0 <= vp_roi.bottom());
            EXPECT_TRUE(d.y1 >= vp_roi.y && d.y1 <= vp_roi.bottom());
            const int dx = std::abs(d.x1 - d.x0);
            const int dy = std::abs(d.y1 - d.y0);
            if (dx > 0 && dy == 0) {
                EXPECT_TRUE(dx <= 426);
                EXPECT_TRUE(1.0 - static_cast<double>(dx) / static_cast<double>(vp_roi.w) >= 0.55);
                ++h_drags;
            } else if (dy > 0 && dx == 0) {
                EXPECT_TRUE(dy <= 160);
                EXPECT_TRUE(1.0 - static_cast<double>(dy) / static_cast<double>(vp_roi.h) >= 0.55);
                ++v_drags;
            }
        }
        EXPECT_TRUE(h_drags >= 2);
        EXPECT_TRUE(v_drags >= 2);
    }

    {
        // Accessibility 单指模式必须退回慢速 swipe (>=400ms) 且零多指接触。
        SweepClock clk;
        SweepTouch tb(&clk);
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Accessibility));
        SweepFrames frames;
        SweepOcr ocr;
        ocr.tb = &tb;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        nav::IslandMapInitConfig cfg{};
        cfg.pi_root = tmp.path;
        cfg.sweep_mode = "fixed_grid";
        cfg.grid_cols = 2;
        cfg.grid_rows = 2;
        cfg.run_auto_calibration = false;
        (void)petit::run_island_map_init(ctx, cfg);
        EXPECT_TRUE(tb.max_contact <= 0);
        EXPECT_TRUE(tb.swipe_durs.size() >= 4u);
        for (int dur : tb.swipe_durs) {
            EXPECT_TRUE(dur >= 400);
        }
    }

    // 2. 动态前景遮罩增强：同时屏蔽白描边字下方的暗色半透明名牌胶囊 + 中小型亮蓝定位圆环，绝不误伤大片蓝水。
    petit::Image scene = make_solid(320, 220, 109, 216, 216);
    // 名牌暗色半透明胶囊（向下延伸至白字下方 10px）。
    fill_rect_bgr(scene, 72, 74, 68, 28, 42, 46, 52);
    fill_rect_bgr(scene, 82, 78, 8, 9, 248, 248, 248);
    fill_rect_bgr(scene, 96, 78, 8, 9, 248, 248, 248);
    fill_rect_bgr(scene, 110, 78, 8, 9, 248, 248, 248);
    // 中小型高饱和亮蓝任务/定位圆环（24x24 环形）。
    for (int y = 120; y < 148; ++y) {
        for (int x = 140; x < 168; ++x) {
            const double dist = std::hypot(x - 154.0, y - 134.0);
            if (dist >= 8.0 && dist <= 12.0) {
                scene.row(y)[x * 3 + 0] = 245;
                scene.row(y)[x * 3 + 1] = 135;
                scene.row(y)[x * 3 + 2] = 20;
            }
        }
    }
    // 贴边大片蓝色海面（120x90）：绝不可被亮蓝小圆环逻辑误挖。
    fill_rect_bgr(scene, 200, 0, 120, 90, 235, 130, 25);

    const petit::Image dyn = nav::build_dynamic_label_mask(scene.view());
    EXPECT_EQ(dyn.row(97)[100], std::uint8_t{255});  // 白字下方暗色名牌胶囊被完整并入
    EXPECT_EQ(dyn.row(124)[154], std::uint8_t{255}); // 亮蓝定位圆环被屏蔽
    EXPECT_EQ(dyn.row(45)[260], std::uint8_t{0});    // 大片蓝水完全保留

    // 3. Voronoi 柔和羽化：player_mask 核心完全净除橙色前景，且过渡带无硬切亮度断层。
    petit::Image tile_a = make_solid(240, 160, 110, 170, 180);
    petit::Image tile_b = make_solid(240, 160, 92, 148, 158);
    draw_orange_arrow(tile_a, 120.0, 80.0, 0.0);
    petit::Image pmask_a(240, 160, petit::PixelFormat::Gray8, 0);
    for (int y = 55; y < 105; ++y) {
        std::memset(pmask_a.row(y) + 95, 255, 50);
    }
    petit::Image empty_m;
    std::vector<petit::Image> strips;
    strips.push_back(tile_a.clone());
    strips.push_back(tile_b.clone());
    std::vector<petit::Image> pmasks;
    pmasks.push_back(pmask_a.clone());
    pmasks.push_back(empty_m.clone());

    nav::Affine2x3 m0 = nav::Affine2x3::identity();
    nav::Affine2x3 m1 = nav::Affine2x3::identity();
    m1.a[2] = 20.0;
    const auto blended = nav::blend_rigid_tiles_voronoi(
        strips, {0, 1}, {m0, m1}, {}, pmasks, 2048, 2048, 8.0, false);
    EXPECT_FALSE(blended.panorama_bgr.empty());
    // 玩家框中心 (120, 80) 必须被 tile_b 覆盖（无亮橙箭头残留：R 明显低于 210）。
    const std::uint8_t* pc = blended.panorama_bgr.ptr(120, 80);
    EXPECT_TRUE(pc[2] < 190);
    // 沿中心行跨过玩家框左侧羽化带检查相邻像素亮度梯度平滑（无硬切大跳变）。
    int max_step_diff = 0;
    for (int x = 55; x < 105; ++x) {
        const std::uint8_t* p0 = blended.panorama_bgr.ptr(x, 80);
        const std::uint8_t* p1 = blended.panorama_bgr.ptr(x + 1, 80);
        max_step_diff = std::max(max_step_diff, std::abs(static_cast<int>(p1[1]) - static_cast<int>(p0[1])));
    }
    EXPECT_TRUE(max_step_diff <= 10);
}

PETIT_TEST(V6WideInlandRiverNoLeakAndBridgeBypass) {
    // 合成 384x256 (tile=32px, 12x8 栅格) 内陆岛：
    // 含 5 棵 23px 基准树冠（满足 >=4 棵自动定标 canopy_px≈21）+ 1 条跨格边缘的 18px 宽青绿河道
    // （核心 H≈83,S≈172,V≈128 + 贴岸阴影 H≈87,S≈109,V≈104）+ 1 座跨河木桥（gy=6）+ 1 处西侧圆形深绿水潭。
    constexpr int kW = 384;
    constexpr int kH = 256;
    petit::Image img = make_solid(kW, kH, 242, 240, 238);

    auto draw_tree = [&](double cx, double cy) {
        fill_disk_bgr(img, cx, cy, 11.5, 42, 132, 54);
        fill_rect_bgr(img, static_cast<int>(cx) - 3, static_cast<int>(cy) + 10, 6, 8, 34, 48, 72);
    };
    draw_tree(52.0, 52.0);
    draw_tree(112.0, 52.0);
    draw_tree(260.0, 52.0);
    draw_tree(340.0, 48.0);
    draw_tree(320.0, 180.0);

    // 18px 宽内陆青绿宽河，特意跨 gx=5 (160..192) 与 gx=6 (192..224) 格缝 (x=183..201)：
    // 核心 12px 使用实测 H≈83,S≈172,V≈128 BGR(108,128,42)，两侧各 3px 贴岸阴影使用实测 H≈87,S≈109,V≈104 BGR(95,104,60)。
    fill_rect_bgr(img, 183, 0, 18, kH, 95, 104, 60);
    fill_rect_bgr(img, 186, 0, 12, kH, 108, 128, 42);

    // gy=6 (y=192..224) 跨河木桥（灰棕/暖棕桥面，允许 A* 绕行过桥）。
    fill_rect_bgr(img, 174, 196, 36, 24, 82, 112, 138);

    // 西侧圆形深绿水潭 @ (96, 176)（r<=11 核心 + 11<r<=18 阴影边）。
    fill_disk_bgr(img, 96.0, 176.0, 18.0, 95, 104, 60);
    fill_disk_bgr(img, 96.0, 176.0, 11.0, 108, 128, 42);

    nav::IslandMeta meta{};
    meta.tile_size_px = 32.0;
    meta.pano_w = kW;
    meta.pano_h = kH;
    meta.grid_w = kW / 32;
    meta.grid_h = kH / 32;

    nav::ClassicalVoxelObjectDetector det;
    const auto res = det.detect(img.view(), meta);
    EXPECT_TRUE(res.ok());

    const auto& g = res.value.grid;
    // 1. 宽河所有非桥行 (gy != 6) 必须全部为 WaterDeep 严密封堵，零 Walkable 漏缝、零可跳 NarrowRiver！
    for (int gy = 0; gy < g.height; ++gy) {
        if (gy == 6) continue;
        const auto k5 = g.get(5, gy);
        const auto k6 = g.get(6, gy);
        EXPECT_EQ(k5, nav::GridCellKind::WaterDeep);
        EXPECT_EQ(k6, nav::GridCellKind::WaterDeep);
        EXPECT_TRUE(k5 != nav::GridCellKind::NarrowRiver && k6 != nav::GridCellKind::NarrowRiver);
    }

    // 2. 西侧圆形深绿水潭必须被召回为 WaterDeep。
    EXPECT_EQ(g.get(3, 5), nav::GridCellKind::WaterDeep);

    // 3. 木桥覆写优先于 WaterDeep，打通跨河通道。
    EXPECT_TRUE(g.get(5, 6) == nav::GridCellKind::Bridge && g.get(6, 6) == nav::GridCellKind::Bridge);

    // 4. A* 从河西 (2,2) 到河东 (9,2) 必须绕行木桥 (gy==6)，绝不得直穿/起跳宽河！
    nav::WeightedTraversableGrid wg(g);
    EXPECT_TRUE(wg.is_walkable(2, 2));
    EXPECT_TRUE(wg.is_walkable(9, 2));
    EXPECT_TRUE(wg.is_walkable(4, 6));
    EXPECT_TRUE(wg.is_walkable(7, 6));
    const auto path = nav::plan_path_astar(wg, {2, 2}, {9, 2});
    EXPECT_TRUE(path.found);
    bool crossed_bridge = false;
    for (const auto& wp : path.waypoints) {
        const auto ck = g.get(wp.gx, wp.gy);
        EXPECT_TRUE(ck != nav::GridCellKind::WaterDeep);
        EXPECT_TRUE(ck != nav::GridCellKind::NarrowRiver);
        EXPECT_FALSE(wp.jump);
        if (wp.gy == 6 && (wp.gx == 5 || wp.gx == 6)) crossed_bridge = true;
    }
    EXPECT_TRUE(crossed_bridge);
}

PETIT_TEST(V6NorthLeveeSplitOuterReefNotBridgeAndDimArrow) {
    // 1. 合成 512x384 (16x12 栅格) 岛屿全景：
    //    - 北外海 (y=0..76 左半 / y=0..70 右半) + 20px 窄白堤 (y=76..96 跨格缝 & y=70..90 格内混合)
    //      + 北环河 (y=96..132 / y=90..132, x=48..464) -> 验证两种对齐下北外海与北环河均被 CliffHigh 隔断绝不粘连；
    //    - 外海孤立棕色礁石 + 细长棕色小船 (AR=3.0) + 南海单岸木栈道 -> 0 格误标 Bridge；
    //    - 内陆纵河 (x=246..266, y=160..288) 跨河双岸接陆地木桥 (x=236..276, y=200..224) -> 正确召回为 Bridge。
    constexpr int kW = 512;
    constexpr int kH = 384;
    petit::Image img = make_solid(kW, kH, 242, 240, 238);

    // 北外海（左半 y=0..76 测跨格缝白堤，右半 y=0..70 测格内混合白堤）与南外海 (y=318..384)
    // 及南沙滩真实 4px 浅青海浪过渡带 (y=314..318, BGR(195,178,108): H=94,S=114,V=195,a<=122 -> bank_cand=1 且 exterior_ocean=0)，
    // 令 gy=9 同时覆盖陆地+浅浪+深海，严格回归验证 ext_water_mask 测地膨胀吸收浅浪绝不误抹 CliffHigh。
    fill_rect_bgr(img, 0, 0, kW / 2, 76, 210, 145, 32);
    fill_rect_bgr(img, kW / 2, 0, kW / 2, 70, 210, 145, 32);
    fill_rect_bgr(img, 0, 314, kW, 4, 195, 178, 108);
    fill_rect_bgr(img, 0, 318, kW, kH - 318, 210, 145, 32);

    // 北环河（实测内陆青绿河水 BGR(108,128,42)）：左半紧贴 y=96（与北外海隔 20px 白堤 y=76..96），
    // 右半紧贴 y=90（与北外海隔 20px 白堤 y=70..90，落在 gy=2 单格内）。
    fill_rect_bgr(img, 48, 96, kW / 2 - 48, 36, 108, 128, 42);
    fill_rect_bgr(img, kW / 2, 90, kW / 2 - 48, 42, 108, 128, 42);

    // 外海孤立棕色礁石、细长棕色小船（旧版 AR>=1.8 捷径会误杀）、南外海单岸木栈道（仅一端接陆地）。
    fill_rect_bgr(img, 80, 18, 22, 18, 62, 118, 175);
    fill_rect_bgr(img, 200, 18, 48, 16, 62, 118, 175);
    fill_rect_bgr(img, 360, 20, 28, 22, 62, 118, 175);
    fill_rect_bgr(img, 320, 312, 24, 42, 72, 116, 165);

    // 内陆纵河（x=246..266, y=160..288）+ 跨河双岸接陆地真木桥（x=236..276, y=200..224）。
    fill_rect_bgr(img, 246, 160, 20, 128, 108, 128, 42);
    fill_rect_bgr(img, 236, 200, 40, 24, 72, 116, 165);

    // 5 棵 23px 基准树冠供 canopy_px 自动定标（远离河道与白堤）。
    auto draw_tree = [&](double cx, double cy) {
        fill_disk_bgr(img, cx, cy, 11.5, 42, 132, 54);
        fill_rect_bgr(img, static_cast<int>(cx) - 3, static_cast<int>(cy) + 10, 6, 8, 34, 48, 72);
    };
    draw_tree(68.0, 184.0);
    draw_tree(132.0, 184.0);
    draw_tree(68.0, 260.0);
    draw_tree(404.0, 184.0);
    draw_tree(448.0, 256.0);

    nav::IslandMeta meta{};
    meta.tile_size_px = 32.0;
    meta.pano_w = kW;
    meta.pano_h = kH;
    meta.grid_w = kW / 32;
    meta.grid_h = kH / 32;

    nav::ClassicalVoxelObjectDetector det;
    const auto res = det.detect(img.view(), meta);
    EXPECT_TRUE(res.ok());
    const auto& g = res.value.grid;

    // 1a. 白堤行 gy=2 必须在左右两种对齐下均标为 CliffHigh（非水隔离堤），且北外海 gy=0..1 与北环河 gy=3 均为 WaterDeep。
    for (int gx = 2; gx <= 13; ++gx) {
        EXPECT_EQ(g.get(gx, 1), nav::GridCellKind::WaterDeep);
        EXPECT_EQ(g.get(gx, 2), nav::GridCellKind::CliffHigh);
        EXPECT_EQ(g.get(gx, 3), nav::GridCellKind::WaterDeep);
    }

    // 1b. 从北外海 (1,0) 做 4-连通 WaterDeep BFS，绝不能越过白堤倒灌进北环河 (gx=2..13, gy=3)！
    std::vector<std::uint8_t> vis(static_cast<std::size_t>(g.width * g.height), 0);
    std::vector<std::pair<int, int>> q;
    q.emplace_back(1, 0);
    vis[1] = 1;
    static constexpr int kDx4[4] = {-1, 1, 0, 0};
    static constexpr int kDy4[4] = {0, 0, -1, 1};
    for (std::size_t head = 0; head < q.size(); ++head) {
        const auto [cx, cy] = q[head];
        for (int d = 0; d < 4; ++d) {
            const int nx = cx + kDx4[d];
            const int ny = cy + kDy4[d];
            if (nx < 0 || nx >= g.width || ny < 0 || ny >= g.height) continue;
            const auto idx = static_cast<std::size_t>(ny * g.width + nx);
            if (vis[idx] == 0 && g.get(nx, ny) == nav::GridCellKind::WaterDeep) {
                vis[idx] = 1;
                q.emplace_back(nx, ny);
            }
        }
    }
    for (int gx = 2; gx <= 13; ++gx) {
        EXPECT_EQ(vis[static_cast<std::size_t>(3 * g.width + gx)], std::uint8_t{0});
    }

    // 1c. 外海所有孤立礁石/小船/单岸木栈道（gy<=1 或 gy>=10）0 格误标 Bridge！
    int outer_bridge_cells = 0;
    for (int gy = 0; gy < g.height; ++gy) {
        if (gy > 1 && gy < 10) continue;
        for (int gx = 0; gx < g.width; ++gx) {
            if (g.get(gx, gy) == nav::GridCellKind::Bridge) ++outer_bridge_cells;
        }
    }
    EXPECT_EQ(outer_bridge_cells, 0);

    // 1d. 真正跨内陆河且双岸接陆地的木桥正确召回为 Bridge。
    EXPECT_TRUE(g.get(7, 6) == nav::GridCellKind::Bridge && g.get(8, 6) == nav::GridCellKind::Bridge);

    // 1e. 南外海沙滩含 4px 真实浅青海浪过渡带（y=314..318）绝不能被误标 CliffHigh，
    //     且开阔南沙滩（避开树干 gx=2,13、纵河 gx=7..8 与单岸木栈道 gx=9..11）Walkable 岸格直邻外海 WaterDeep。
    for (int gx = 1; gx <= 14; ++gx) {
        if (gx >= 7 && gx <= 11) continue; // 跳过纵河南端隔堤列 gx=7..8 与单岸木栈道所在列 gx=9..11
        EXPECT_TRUE(g.get(gx, 8) != nav::GridCellKind::CliffHigh);
        EXPECT_TRUE(g.get(gx, 9) != nav::GridCellKind::CliffHigh);
        EXPECT_TRUE(g.get(gx, 10) != nav::GridCellKind::CliffHigh);
        EXPECT_EQ(g.get(gx, 10), nav::GridCellKind::WaterDeep);
        if ((gx >= 3 && gx <= 6) || gx == 12 || gx == 14) {
            const bool direct_shore =
                (g.get(gx, 9) == nav::GridCellKind::Walkable) ||
                (g.get(gx, 8) == nav::GridCellKind::Walkable && g.get(gx, 9) == nav::GridCellKind::WaterDeep);
            EXPECT_TRUE(direct_shore);
        }
    }

    // 2. 暗橙箭头放宽到 med_v>=196：V=202 正常检出，V=185 棕屋/立柱仍严格拦截。
    {
        petit::Image dim_arrow_map = make_solid(640, 360, 238, 238, 238);
        draw_orange_arrow(dim_arrow_map, 320.0, 180.0, 45.0, /*b=*/12, /*g=*/104, /*r=*/202);
        const auto hits = nav::detect_all_map_player_arrows(dim_arrow_map.view());
        EXPECT_EQ(hits.size(), std::size_t{1});

        petit::Image brown_pillar_map = make_solid(640, 360, 238, 238, 238);
        draw_orange_arrow(brown_pillar_map, 320.0, 180.0, 45.0, /*b=*/12, /*g=*/95, /*r=*/185);
        const auto brown_hits = nav::detect_all_map_player_arrows(brown_pillar_map.view());
        EXPECT_TRUE(brown_hits.empty());
    }

    // 3. open_mobile_map 默认调用等满 >=1.80s 淡入，显式短 settle_s(0.05s) 保持假时钟契约不拖慢。
    {
        struct FakeClock final : public petit::IClock {
            double t = 0.0;
            double now_s() const override { return t; }
            void sleep_s(double s) override {
                if (s > 0.0) t += s;
            }
        };
        struct NoopTouch final : public petit::ITouchBackend {
            bool phone_open = false;
            bool map_open = false;
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool click(int x, int y, int, int) override {
                if (std::abs(x - 62) <= 6 && std::abs(y - 34) <= 6) {
                    phone_open = true;
                    map_open = false;
                } else if (std::abs(x - 306) <= 8 && std::abs(y - 351) <= 8) {
                    phone_open = false;
                    map_open = true;
                } else if (std::abs(x - 1212) <= 8 && std::abs(y - 54) <= 8) {
                    phone_open = false;
                    map_open = false;
                }
                return true;
            }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        };
        struct SolidFrames final : public petit::IFrameSource {
            petit::Image frame = make_solid(1280, 720, 120, 120, 120);
            petit::Result<petit::Image> capture() override { return petit::Result<petit::Image>::success(frame); }
        };
        struct MapHitOcr final : public petit::IOcrProvider {
            const NoopTouch* tb = nullptr;
            std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                if (tb != nullptr && tb->map_open) {
                    if (roi.x >= 800 && roi.y <= 40) return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
                    return {};
                }
                if (tb != nullptr && tb->phone_open && roi.x < 420 && roi.y > 100) {
                    return {{"友呼", {180, 180, 60, 40}, 0.99}, {"地图", {276, 385, 60, 40}, 0.99}};
                }
                return {};
            }
        };
        petit::CoordMapper mapper(1280, 720);
        NoopTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        SolidFrames frames;
        MapHitOcr ocr;
        ocr.tb = &tb;

        FakeClock clk_default;
        petit::TaskContext ctx_def{};
        ctx_def.frames = &frames;
        ctx_def.touch = &guard;
        ctx_def.ocr = &ocr;
        ctx_def.clock = &clk_default;
        ctx_def.mapper = &mapper;
        EXPECT_TRUE(nav::open_mobile_map(ctx_def));
        // 0.25s 手机渲染校验 + 0.35s 滑入稳定 + >=1.80s 地图淡入 (default settle_s=1.35) -> 总耗时 >= 2.35s。
        EXPECT_TRUE(clk_default.t >= 2.35);

        tb.phone_open = false;
        tb.map_open = false;
        FakeClock clk_short;
        petit::TaskContext ctx_short = ctx_def;
        ctx_short.clock = &clk_short;
        EXPECT_TRUE(nav::open_mobile_map(ctx_short, 0.05));
        // 0.25s 手机渲染校验 + 0.05s 短等待 -> 总耗时 <= 1.10s。
        EXPECT_TRUE(clk_short.t <= 1.10);
    }
}

PETIT_TEST(UnopenedOuterArcTopologyPruningAndJoystickOuterRingKeepalive) {
    // 1. 未开放北半环孤立狭带拓扑剪枝：无连通主岛桥梁时自动封堵 Blocked；
    //    后续游戏推进解锁新海滩并与主岛连通后，同一区域自动恢复 Walkable（无硬编码坐标禁区）。
    constexpr int kW = 512; // 16 tiles
    constexpr int kH = 448; // 14 tiles
    auto build_island = [&](bool unlock_north_beach) {
        petit::Image img = make_solid(kW, kH, 168, 92, 20); // 外海蓝
        // 主岛大片陆地 (gx=1..14, gy=4..11 -> >= 90 格)
        fill_rect_bgr(img, 32, 128, 448, 256, 202, 212, 205);
        // 北环河 (gy=3, y=96..128) 完全横向隔开北侧狭带
        fill_rect_bgr(img, 32, 96, 448, 32, 108, 128, 42);
        // 北侧未开放外环狭带 (gx=3..12, gy=2, y=64..96 -> 10 格，平地底色验证纯拓扑剪枝)
        fill_rect_bgr(img, 96, 64, 320, 32, 202, 212, 205);
        if (unlock_north_beach) {
            // 推进解锁新图：东侧出现宽陆桥/沙滩通道 (gx=11..13, gy=2..4) 将北岸直接连入主岛！
            fill_rect_bgr(img, 352, 64, 96, 96, 202, 212, 205);
        }
        auto draw_tree = [&](double cx, double cy) {
            fill_disk_bgr(img, cx, cy, 11.5, 42, 132, 54);
            fill_rect_bgr(img, static_cast<int>(cx) - 3, static_cast<int>(cy) + 10, 6, 8, 34, 48, 72);
        };
        draw_tree(84.0, 200.0);
        draw_tree(180.0, 200.0);
        draw_tree(276.0, 200.0);
        draw_tree(84.0, 300.0);
        draw_tree(372.0, 300.0);
        return img;
    };

    nav::IslandMeta meta{};
    meta.tile_size_px = 32.0;
    meta.pano_w = kW;
    meta.pano_h = kH;
    meta.grid_w = kW / 32;
    meta.grid_h = kH / 32;
    nav::ClassicalVoxelObjectDetector det;

    {
        const auto locked = det.detect(build_island(false).view(), meta);
        EXPECT_TRUE(locked.ok());
        const auto& g = locked.value.grid;
        for (int gx = 4; gx <= 10; ++gx) {
            EXPECT_EQ(g.get(gx, 2), nav::GridCellKind::Blocked);
        }
        EXPECT_EQ(g.get(6, 7), nav::GridCellKind::Walkable);
    }
    {
        const auto unlocked = det.detect(build_island(true).view(), meta);
        EXPECT_TRUE(unlocked.ok());
        const auto& g = unlocked.value.grid;
        int north_walkable = 0;
        for (int gx = 4; gx <= 12; ++gx) {
            if (g.get(gx, 2) == nav::GridCellKind::Walkable) ++north_walkable;
        }
        EXPECT_TRUE(north_walkable >= 6);
    }

    // 2. VirtualJoystick 默认外圈半径 152px + 多指持续推杆 0.10s 保活 move（不抬指且边界安全限幅）。
    {
        struct KeepaliveClock final : public petit::IClock {
            double t = 0.0;
            double now_s() const override { return t; }
            void sleep_s(double s) override {
                if (s > 0.0) t += s;
            }
        };
        struct KeepaliveTouch final : public petit::ITouchBackend {
            int downs = 0;
            int moves = 0;
            int ups = 0;
            int max_dist_from_center = 0;
            int min_x = 9999, max_x = -1, min_y = 9999, max_y = -1;
            bool touch_down(int c, int x, int y, int) override {
                if (c == 0) ++downs;
                min_x = std::min(min_x, x);
                max_x = std::max(max_x, x);
                min_y = std::min(min_y, y);
                max_y = std::max(max_y, y);
                return true;
            }
            bool touch_move(int c, int x, int y, int) override {
                if (c == 0) {
                    ++moves;
                    const int d = static_cast<int>(std::lround(std::hypot(x - 266.0, y - 523.0)));
                    max_dist_from_center = std::max(max_dist_from_center, d);
                }
                min_x = std::min(min_x, x);
                max_x = std::max(max_x, x);
                min_y = std::min(min_y, y);
                max_y = std::max(max_y, y);
                return true;
            }
            bool touch_up(int c) override {
                if (c == 0) ++ups;
                return true;
            }
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        };

        KeepaliveClock clk;
        KeepaliveTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick stick(guard, mapper, clk);
        EXPECT_NEAR(stick.radius_px(), 152.0, 1e-6);
        EXPECT_TRUE(stick.step_move(petit::VirtualJoystick::kPi * 0.5, 1.0, 0.45, /*release_after=*/false));
        EXPECT_EQ(tb.downs, 1);
        EXPECT_EQ(tb.ups, 0);
        EXPECT_TRUE(tb.moves >= 4); // 1 次满推（跳过中点）+ >=3 次 0.10s 保活 move
        EXPECT_TRUE(tb.max_dist_from_center >= 148 && tb.max_dist_from_center <= 154);
        EXPECT_TRUE(tb.min_x >= 20 && tb.max_x <= 1260 && tb.min_y >= 20 && tb.max_y <= 700);
        stick.release_all();
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 3. 南部退潮赶海浅滩（高亮度翠青色 RGB≈(55,192,155), H=82, V=192, G-B=+37）：
    //    - is_ocean_bgr_pixel 必须判为非深海（确保扫图向南继续扫全整个赶海浅滩）；
    //    - 深蓝外海 (41,126,175) 与暗海 (36,79,63) 仍严格判为深海；
    //    - VoxelObjectDetector 必须将高亮度翠青赶海浅滩标为 Walkable 而非 WaterDeep。
    {
        // BGR 输入：(B=155, G=192, R=55) -> 亮翠青赶海浅滩，非深海！
        EXPECT_TRUE(nav::detail::is_bright_tidal_flat_bgr_pixel(155, 192, 55));
        EXPECT_FALSE(nav::detail::is_ocean_bgr_pixel(155, 192, 55, false));
        // 深蓝外海 (B=175, G=126, R=41) 与暗海 (B=69, G=62, R=6) 仍严格判为外海！
        EXPECT_TRUE(nav::detail::is_ocean_bgr_pixel(175, 126, 41, false));
        EXPECT_TRUE(nav::detail::is_ocean_bgr_pixel(69, 62, 6, false));

        // 边缘暗角变暗的橙色玩家箭头 (RGB=(165,96,42), V=165) 落在右侧暗角带 (x=960) 仍能被检出！
        petit::Image vig_map = make_solid(1280, 720, 120, 155, 110);
        // 在 x=960, y=340 绘制 ~195px 锐角等腰暗角橙色箭头（对齐真机箭头纵横比与暗角色 RGB=(165,96,42)）
        for (int dy = -12; dy <= 12; ++dy) {
            const int half_w = std::max(1, ((dy + 12) * 7) / 24);
            for (int dx = -half_w; dx <= half_w; ++dx) {
                vig_map.set_bgr(960 + dx, 340 + dy, 42, 96, 165);
            }
        }
        const auto vig_hits = nav::detect_all_map_player_arrows(vig_map.view(), 0.0, false);
        EXPECT_TRUE(!vig_hits.empty());
    }

    // 3b. 回归：「好友互动总结」零 OCR 预检 + 暗背景窄桥粘连选项胶囊分离。
    {
        petit::CoordMapper mapper(1280, 720);
        // 正样本：暖米白卡 (500,245,515,250) + 深海蓝顶栏 (460,125,490,65) + 右书边 (1056,245,38,250) + 暗圆白 X (1062,123)
        petit::Image fs = make_solid(1280, 720, 45, 55, 65);
        for (int y = 240; y < 505; ++y)
            for (int x = 495; x < 1020; ++x)
                fs.set_bgr(x, y, 225, 238, 246);
        for (int y = 120; y < 195; ++y)
            for (int x = 455; x < 960; ++x)
                fs.set_bgr(x, y, 120, 75, 40);
        for (int y = 240; y < 505; ++y)
            for (int x = 1052; x < 1098; ++x)
                fs.set_bgr(x, y, 125, 80, 45);
        for (int y = 103; y <= 143; ++y) {
            for (int x = 1042; x <= 1082; ++x) {
                const double d = std::hypot(static_cast<double>(x - 1062), static_cast<double>(y - 123));
                if (d <= 19.0) fs.set_bgr(x, y, 65, 50, 40);
            }
        }
        for (int k = -8; k <= 8; ++k) {
            for (int t = -2; t <= 2; ++t) {
                fs.set_bgr(1062 + k + t, 123 + k, 240, 242, 245);
                fs.set_bgr(1062 + k + t, 123 - k, 240, 242, 245);
            }
        }
        const auto fhit = petit::detect_friend_summary_popup(fs.view(), mapper);
        EXPECT_TRUE(fhit.has_value());
        if (fhit.has_value()) {
            EXPECT_TRUE(std::abs(fhit->close_pt.x - 1062) <= 4);
            EXPECT_TRUE(std::abs(fhit->close_pt.y - 123) <= 4);
        }
        // 负样本：普通沙滩海景绝不误报
        petit::Image beach = make_solid(1280, 720, 145, 200, 225);
        EXPECT_FALSE(petit::detect_friend_summary_popup(beach.view(), mapper).has_value());

        // 暗背景两个堆叠炭黑胶囊被 4px 宽 3D 阴影竖带粘连 -> 窄桥裁剪后完整拆出 2 条胶囊。
        petit::Image dark_dlg = make_solid(1280, 720, 30, 34, 40);
        auto draw_pill = [&](int y0) {
            for (int y = y0; y < y0 + 44; ++y)
                for (int x = 700; x < 910; ++x)
                    dark_dlg.set_bgr(x, y, 42, 46, 53);
            for (int y = y0 + 14; y < y0 + 30; ++y)
                for (int x = 740; x < 840; ++x)
                    dark_dlg.set_bgr(x, y, 235, 235, 235);
        };
        draw_pill(220);
        draw_pill(284);
        for (int y = 264; y < 284; ++y)
            for (int x = 706; x < 712; ++x)
                dark_dlg.set_bgr(x, y, 42, 46, 53); // 6px 宽暗背景粘连窄桥
        const auto pills = petit::DialogueDetector::find_choice_pills(dark_dlg.view(), mapper);
        EXPECT_EQ(pills.size(), std::size_t{2});
    }

    // 4. VirtualJoystick::drag_camera 多段连续转向段间间隔 >= 0.12s（防 Unity 吞掉第二段转向）。
    {
        struct GapClock final : public petit::IClock {
            double t = 0.0;
            double now_s() const override { return t; }
            void sleep_s(double s) override { t += std::max(0.0, s); }
        };
        struct GapTouch final : public petit::ITouchBackend {
            GapClock* clk = nullptr;
            std::vector<double> down_ts;
            std::vector<double> up_ts;
            bool touch_down(int c, int, int, int) override {
                if (c == 1) down_ts.push_back(clk->now_s());
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int c) override {
                if (c == 1) up_ts.push_back(clk->now_s());
                return true;
            }
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        };
        GapClock clk;
        GapTouch tb;
        tb.clk = &clk;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick stick(guard, mapper, clk);
        EXPECT_TRUE(stick.drag_camera(360.0, 0.0, 8, 0.025, false)); // 自动拆 2 段 +180px
        EXPECT_EQ(tb.down_ts.size(), std::size_t{2});
        EXPECT_EQ(tb.up_ts.size(), std::size_t{2});
        EXPECT_TRUE((tb.down_ts[1] - tb.up_ts[0]) >= 0.115);
    }
}
