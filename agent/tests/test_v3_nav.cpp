#include "test_framework.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "petit/common/io/atomic_file.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/bpp_map_rebuild.hpp"
#include "petit/nav/homography_stitch.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/nav/pose_estimator.hpp"
#include "petit/nav/route_planner.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/nav/voxel_detector.hpp"
#include "petit/png_loader.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"

namespace fs = std::filesystem;
namespace nav = petit::nav;

namespace {

struct NavTempDir {
    fs::path path;
    explicit NavTempDir(const std::string& tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("petit_nav_test_" + tag + "_" + std::to_string(stamp));
        fs::create_directories(path);
    }
    ~NavTempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

class NavFakeClock final : public petit::IClock {
public:
    double t = 100.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) t += s;
    }
};

class NavMockTouch final : public petit::ITouchBackend {
public:
    struct Op {
        std::string kind;
        int contact = 0;
        int x1 = 0, y1 = 0, x2 = 0, y2 = 0;
    };
    std::vector<Op> ops;
    int max_contact_seen = -1;
    bool phone_open = false;
    bool map_open = false;

    bool touch_down(int c, int x, int y, int) override {
        max_contact_seen = std::max(max_contact_seen, c);
        ops.push_back({"down", c, x, y, 0, 0});
        return true;
    }
    bool touch_move(int c, int x, int y, int) override {
        max_contact_seen = std::max(max_contact_seen, c);
        ops.push_back({"move", c, x, y, 0, 0});
        return true;
    }
    bool touch_up(int c) override {
        max_contact_seen = std::max(max_contact_seen, c);
        ops.push_back({"up", c, 0, 0, 0, 0});
        return true;
    }
    bool click(int x, int y, int c, int) override {
        max_contact_seen = std::max(max_contact_seen, c);
        ops.push_back({"click", c, x, y, 0, 0});
        if (std::abs(x - 62) <= 6 && std::abs(y - 34) <= 6) {
            phone_open = true;
            map_open = false;
        } else if (std::abs(x - 282) <= 8 && std::abs(y - 516) <= 8) {
            phone_open = false;
            map_open = true;
        } else if ((std::abs(x - 1212) <= 8 && std::abs(y - 54) <= 8) ||
                   (std::abs(x - 83) <= 8 && std::abs(y - 71) <= 8)) {
            phone_open = false;
            map_open = false;
        }
        return true;
    }
    bool swipe(int x1, int y1, int x2, int y2, int, int c, int) override {
        max_contact_seen = std::max(max_contact_seen, c);
        ops.push_back({"swipe", c, x1, y1, x2, y2});
        return true;
    }
};

class NavScriptFrames final : public petit::IFrameSource {
public:
    explicit NavScriptFrames(std::function<petit::Image(int)> fn) : fn_(std::move(fn)) {}
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(fn_(idx_++));
    }

private:
    std::function<petit::Image(int)> fn_;
    int idx_ = 0;
};

class NavScriptOcr final : public petit::IOcrProvider {
public:
    explicit NavScriptOcr(std::function<std::vector<petit::OcrHit>(const petit::Rect&)> fn)
        : fn_(std::move(fn)) {}
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        return fn_ ? fn_(roi) : std::vector<petit::OcrHit>{};
    }

private:
    std::function<std::vector<petit::OcrHit>(const petit::Rect&)> fn_;
};

// 生成确定性丰富纹理 BGR24 画布（多频正弦 + 伪随机方块，适合测试相位相关 / 拼接 / VO）。
petit::Image make_textured_canvas(int w, int h) {
    petit::Image img(w, h, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < w; ++x) {
            const double fx = static_cast<double>(x);
            const double fy = static_cast<double>(y);
            const double wave = 120.0 + 48.0 * std::sin(fx * 0.083 + fy * 0.041) +
                                36.0 * std::cos(fx * 0.17 - fy * 0.13) +
                                24.0 * std::sin((fx + fy) * 0.31);
            const std::uint32_t cell = static_cast<std::uint32_t>((x / 11) * 73856093u ^ (y / 11) * 19349663u);
            const double block = static_cast<double>(cell % 45u) - 22.0;
            const auto v0 = static_cast<std::uint8_t>(std::clamp(wave + block, 10.0, 245.0));
            const auto v1 = static_cast<std::uint8_t>(std::clamp(wave - block * 0.5, 10.0, 245.0));
            const auto v2 = static_cast<std::uint8_t>(std::clamp(wave + block * 0.3 + 10.0, 10.0, 245.0));
            row[x * 3 + 0] = v0;
            row[x * 3 + 1] = v1;
            row[x * 3 + 2] = v2;
        }
    }
    // 叠加若干唯一地标避免周期性歧义。
    for (int i = 0; i < 18; ++i) {
        const int rx = (i * 97 + 19) % std::max(1, w - 24);
        const int ry = (i * 61 + 13) % std::max(1, h - 24);
        const int rw = 10 + (i % 4) * 4;
        const int rh = 10 + ((i * 3) % 4) * 4;
        img.fill_rect_bgr({rx, ry, rw, rh},
                          static_cast<std::uint8_t>((i * 53) & 255),
                          static_cast<std::uint8_t>((i * 97 + 40) & 255),
                          static_cast<std::uint8_t>((i * 31 + 120) & 255));
    }
    return img;
}

// 在 BGR 图像上绘制实心等腰三角形（正北 yaw=0° 朝 -y，顺时针为正）。
void draw_isosceles_triangle(petit::Image& img,
                             double cx,
                             double cy,
                             double yaw_deg,
                             double tip_len,
                             double back_len,
                             double half_base,
                             std::uint8_t b,
                             std::uint8_t g,
                             std::uint8_t r) {
    const double rad = yaw_deg * nav::kDegToRad;
    const double ux = std::sin(rad);
    const double uy = -std::cos(rad);
    const double px = -uy;
    const double py = ux;

    const nav::Vec2d v0{cx + ux * tip_len, cy + uy * tip_len};
    const nav::Vec2d v1{cx - ux * back_len + px * half_base, cy - uy * back_len + py * half_base};
    const nav::Vec2d v2{cx - ux * back_len - px * half_base, cy - uy * back_len - py * half_base};

    auto cross = [](nav::Vec2d a, nav::Vec2d c, nav::Vec2d p) {
        return (c.x - a.x) * (p.y - a.y) - (c.y - a.y) * (p.x - a.x);
    };

    const int x0 = std::max(0, static_cast<int>(std::floor(std::min({v0.x, v1.x, v2.x}))));
    const int x1 = std::min(img.width() - 1, static_cast<int>(std::ceil(std::max({v0.x, v1.x, v2.x}))));
    const int y0 = std::max(0, static_cast<int>(std::floor(std::min({v0.y, v1.y, v2.y}))));
    const int y1 = std::min(img.height() - 1, static_cast<int>(std::ceil(std::max({v0.y, v1.y, v2.y}))));
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            const nav::Vec2d p{static_cast<double>(x), static_cast<double>(y)};
            const double c1 = cross(v0, v1, p);
            const double c2 = cross(v1, v2, p);
            const double c3 = cross(v2, v0, p);
            const bool has_neg = (c1 < 0.0) || (c2 < 0.0) || (c3 < 0.0);
            const bool has_pos = (c1 > 0.0) || (c2 > 0.0) || (c3 > 0.0);
            if (!(has_neg && has_pos)) {
                img.set_bgr(x, y, b, g, r);
            }
        }
    }
}

void draw_synthetic_tree(petit::Image& img,
                         int cx,
                         int cy,
                         int size_px,
                         bool with_fruit,
                         std::uint8_t cb = 65,
                         std::uint8_t cg = 185,
                         std::uint8_t cr = 135) {
    const int half = size_px / 2;
    img.fill_rect_bgr({cx - half, cy - half, size_px, size_px}, cb, cg, cr);
    // 居中细暗棕色树干（宽约 0.32 * size_px）。
    const int tw = std::max(4, size_px / 3);
    const int th = std::max(6, size_px / 3);
    img.fill_rect_bgr({cx - tw / 2, cy + half, tw, th}, 22, 42, 72);
    if (with_fruit) {
        // 3 个高对比度红橙果实斑点（位于内缩 ROI 内）。
        img.fill_rect_bgr({cx - half / 2, cy - half / 3, 4, 4}, 30, 50, 240);
        img.fill_rect_bgr({cx + half / 5, cy - half / 4, 4, 4}, 30, 50, 240);
        img.fill_rect_bgr({cx - 2, cy + half / 6, 4, 4}, 30, 50, 240);
    }
}

} // namespace

PETIT_TEST(NavHomographyAndTrapezoidWarp) {
    // 退化共线四点应拒绝。
    const std::array<nav::Vec2d, 4> colinear{{{0, 0}, {10, 0}, {20, 0}, {30, 0}}};
    const std::array<nav::Vec2d, 4> square{{{0, 0}, {100, 0}, {100, 100}, {0, 100}}};
    EXPECT_FALSE(nav::solve_homography_4pt(colinear, square).ok());

    const int w = 200;
    const int h = 120;
    const nav::Mat3 h_rect = nav::make_trapezoid_rect_homography(w, h, 30.0);
    nav::Mat3 h_inv{};
    EXPECT_TRUE(nav::invert_mat3(h_rect, h_inv));

    // 先生成正交棋盘，再反向投成梯形，最后用 h_rect 拉正验证还原精度。
    petit::Image ortho(w, h, petit::PixelFormat::BGR24, 240);
    ortho.fill_rect_bgr({40, 20, 120, 80}, 40, 180, 90);
    ortho.fill_rect_bgr({85, 45, 30, 30}, 20, 40, 220);

    const petit::Image trap = nav::warp_perspective_bgr(ortho.view(), h_inv, w, h, {240, 240, 240});
    const petit::Image restored = nav::warp_perspective_bgr(trap.view(), h_rect, w, h, {240, 240, 240});
    EXPECT_EQ(restored.width(), w);
    EXPECT_EQ(restored.height(), h);
    const double ncc = nav::compute_center_frame_ncc(ortho.view(), restored.view());
    EXPECT_TRUE(ncc >= 0.94);

    // 默认 1280x720 top_inset_ratio=0 返回恒等矩阵。
    const nav::Mat3 id = nav::default_mobile_map_homography(1280, 720, 0.0);
    EXPECT_NEAR(id.m[0], 1.0, 1e-9);
    EXPECT_NEAR(id.m[4], 1.0, 1e-9);
    EXPECT_NEAR(id.m[8], 1.0, 1e-9);
}

PETIT_TEST(NavPhaseCorrelateAndSerpentineStitch) {
    const petit::Image world = make_textured_canvas(420, 320);

    // 验证 phase_correlate 符号约定：cur(x,y) = ref(x - dx, y - dy)。
    const petit::Image ref = world.crop({40, 40, 128, 128});
    const petit::Image cur = world.crop({40 - 11, 40 - 7, 128, 128}); // cur 向 (+11, +7) 平移
    const auto pc = nav::phase_correlate(ref.view(), cur.view());
    EXPECT_TRUE(pc.valid);
    EXPECT_NEAR(pc.dx, 11.0, 0.6);
    EXPECT_NEAR(pc.dy, 7.0, 0.6);

    // 3x3 蛇形瓦片（tile 160x120，步长 96x72 => 重叠 40% >= 35%）。
    std::vector<nav::StitchTileInput> tiles;
    const int tw = 160, th = 120;
    const int sx = 96, sy = 72;
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            const int jitter_x = (r == 1 && c == 1) ? 3 : ((r == 2 && c == 0) ? -2 : 0);
            const int jitter_y = (r == 1 && c == 2) ? -3 : 0;
            petit::Image crop = world.crop({16 + c * sx + jitter_x, 16 + r * sy + jitter_y, tw, th});
            std::optional<petit::Rect> pmask;
            // 在 (1,1) 重叠区涂一个亮品红伪玩家块并标记 player_mask_rect，验证被重叠帧剔除。
            if (r == 1 && c == 1) {
                crop.fill_rect_bgr({10, 10, 18, 18}, 255, 0, 255);
                pmask = petit::Rect{8, 8, 22, 22};
            }
            tiles.push_back({std::move(crop), c, r, pmask});
        }
    }

    nav::StitchConfig scfg{};
    scfg.expected_overlap_ratio = 0.40;
    scfg.min_pair_ncc = 0.70;
    scfg.feather_px = 20;
    scfg.refine_radius_px = 12;
    auto st = nav::stitch_panorama_serpentine(tiles, scfg);
    EXPECT_TRUE(st.ok());
    EXPECT_EQ(st.value.stitched_count, 9);
    EXPECT_TRUE(st.value.min_pair_ncc >= 0.90);

    // 验证中心瓦片被掩膜的品红区域已被邻帧真实纹理替代（不再是 (255,0,255)）。
    const nav::Vec2d mid_org = st.value.tile_origins_px[4];
    const int check_x = static_cast<int>(std::lround(mid_org.x)) + 18;
    const int check_y = static_cast<int>(std::lround(mid_org.y)) + 18;
    const std::uint8_t* p = st.value.panorama_bgr.ptr(check_x, check_y);
    EXPECT_FALSE(p[0] > 240 && p[1] < 15 && p[2] > 240);

    // 验证可选 FeatureMatchCallback 在大偏移/错误先验（hint 无重叠，phase_correlate 不可用）时触发并精准对齐。
    bool cb_called = false;
    petit::Image noise_world(260, 220, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < noise_world.height(); ++y) {
        std::uint8_t* row = noise_world.row(y);
        for (int x = 0; x < noise_world.width(); ++x) {
            std::uint32_t h = static_cast<std::uint32_t>(x * 374761393u + y * 668265263u);
            h = (h ^ (h >> 13u)) * 1274126177u;
            const auto v = static_cast<std::uint8_t>((h >> 16u) & 255u);
            row[x * 3 + 0] = v;
            row[x * 3 + 1] = v;
            row[x * 3 + 2] = v;
        }
    }
    const petit::Image fa = noise_world.crop({10, 10, 120, 100});
    const petit::Image fb = noise_world.crop({94, 58, 120, 100}); // 真实 shift (+84, +48)，36x52 重叠
    auto reg = nav::register_tile_pair(
        fa.view(), fb.view(), {-40.0, 0.0}, 4,
        [&](const petit::ImageView&, const petit::ImageView&) -> std::optional<nav::Vec2d> {
            cb_called = true;
            return nav::Vec2d{84.0, 48.0};
        });
    EXPECT_TRUE(cb_called);
    EXPECT_TRUE(reg.used_feature_cb);
    EXPECT_NEAR(reg.dx, 84.0, 1.0);
    EXPECT_NEAR(reg.dy, 48.0, 1.0);
    EXPECT_TRUE(reg.ncc >= 0.95);
}

PETIT_TEST(NavIslandFingerprintAndCacheRoundTrip) {
    NavTempDir tmp("cache");

    // 路径穿越严格拒绝。
    EXPECT_FALSE(nav::is_safe_island_id(""));
    EXPECT_FALSE(nav::is_safe_island_id("."));
    EXPECT_FALSE(nav::is_safe_island_id(".."));
    EXPECT_FALSE(nav::is_safe_island_id("../evil"));
    EXPECT_FALSE(nav::is_safe_island_id("foo..bar"));
    EXPECT_FALSE(nav::is_safe_island_id("a/b"));
    EXPECT_FALSE(nav::is_safe_island_id("a\\b"));
    EXPECT_FALSE(nav::is_safe_island_id("c:evil"));
    EXPECT_FALSE(nav::is_safe_island_id(std::string_view("a\0b", 3)));
    EXPECT_FALSE(nav::is_safe_island_id(std::string(97, 'a')));
    EXPECT_TRUE(nav::is_safe_island_id(std::string(96, 'a')));
    EXPECT_FALSE(nav::island_dir_path(tmp.path, "../escape").ok());

    // dHash + island_id + 中心帧 NCC 匹配。
    const petit::Image c1 = make_textured_canvas(160, 90);
    const std::uint64_t h1 = nav::compute_dhash64(c1.view());
    const std::string hex1 = nav::dhash64_to_hex(h1);
    EXPECT_EQ(hex1.size(), std::size_t{16});
    const std::string id1 = nav::make_island_id("星光小岛/Test!", hex1);
    EXPECT_TRUE(nav::is_safe_island_id(id1));

    const auto match = nav::match_cached_island_by_ncc(
        c1.view(), {{"other", petit::Image(160, 90, petit::PixelFormat::BGR24, 128)}, {id1, c1}}, 0.78);
    EXPECT_TRUE(match.has_value());
    EXPECT_EQ(match->first, id1);
    EXPECT_TRUE(match->second >= 0.99);

    auto dir_res = nav::island_dir_path(tmp.path, id1);
    EXPECT_TRUE(dir_res.ok());
    const fs::path idir = dir_res.value;

    // 纯 C++ PNG 编码 -> 现有 load_png_file 逐像素无损校验。
    EXPECT_TRUE(nav::save_png_file(idir / "pano_rect.png", c1.view()).ok());
    auto loaded_png = petit::load_png_file(idir / "pano_rect.png");
    EXPECT_TRUE(loaded_png.ok());
    EXPECT_EQ(loaded_png.value.width(), c1.width());
    EXPECT_EQ(loaded_png.value.height(), c1.height());
    EXPECT_EQ(loaded_png.value.byte_size(), c1.byte_size());
    EXPECT_TRUE(std::equal(c1.data(), c1.data() + c1.byte_size(), loaded_png.value.data()));

    // grid.bin (zlib flag + raw) round-trip。
    nav::GridData g{};
    g.width = 24;
    g.height = 18;
    g.tile_size_px = 32.5;
    g.cells.assign(static_cast<std::size_t>(g.width * g.height),
                   static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
    g.set(3, 4, nav::GridCellKind::Cliff1);
    g.set(5, 6, nav::GridCellKind::NarrowRiver);
    g.set(7, 8, nav::GridCellKind::Bridge);
    g.set(9, 10, nav::GridCellKind::Building);

    auto zbytes = nav::encode_grid_bin(g, true);
    EXPECT_TRUE(zbytes.ok());
    EXPECT_EQ(zbytes.value[0], static_cast<std::uint8_t>('P'));
    EXPECT_EQ(zbytes.value[1], static_cast<std::uint8_t>('M'));
    EXPECT_EQ(zbytes.value[2], static_cast<std::uint8_t>('G'));
    EXPECT_EQ(zbytes.value[3], static_cast<std::uint8_t>('D'));
    EXPECT_TRUE((zbytes.value[6] & nav::kGridBinFlagZlib) != 0);

    EXPECT_TRUE(nav::save_grid_bin(idir / "grid.bin", g, true).ok());
    auto gload = nav::load_grid_bin(idir / "grid.bin");
    EXPECT_TRUE(gload.ok());
    EXPECT_EQ(gload.value.width, 24);
    EXPECT_EQ(gload.value.height, 18);
    EXPECT_NEAR(gload.value.tile_size_px, 32.5, 1e-4);
    EXPECT_EQ(gload.value.cells, g.cells);

    auto rbytes = nav::encode_grid_bin(g, false);
    EXPECT_TRUE(rbytes.ok());
    auto rdec = nav::decode_grid_bin(rbytes.value.data(), rbytes.value.size());
    EXPECT_TRUE(rdec.ok());
    EXPECT_EQ(rdec.value.cells, g.cells);

    // 破坏 magic 拒绝。
    rbytes.value[0] = 'X';
    EXPECT_FALSE(nav::decode_grid_bin(rbytes.value.data(), rbytes.value.size()).ok());

    // user_overrides.json 1:1 schema + 零重启热重载 + 损坏 JSON 保护。
    const std::string kotlin_json = R"({
      "schema_version": 1,
      "revision": 2,
      "island_id": "test_island",
      "zone_mode": "include_only_if_nonempty",
      "include_zones": [{"id":"z1","label":"Orchard","x":12.0,"y":8.0,"w":18.5,"h":11.0,"tasks":["woodcutting"]}],
      "exclude_zones": [{"id":"z2","label":"Deco","x":40.0,"y":22.0,"w":6.0,"h":6.0,"tasks":["*"]}],
      "excluded_ids": ["tree_014"],
      "force_included_ids": ["tree_003"],
      "custom_nodes": [{"id":"user_001","species":"fruit","x":19.2,"y":13.4,"note":"custom"}],
      "type_overrides": {"tree_009": "fruit"},
      "cell_overrides": [{"gx":21,"gy":15,"kind":"blocked"}],
      "runtime_false_positives": ["tree_041"]
    })";
    EXPECT_TRUE(petit::common::write_file_atomic(idir / "user_overrides.json", kotlin_json));

    std::int64_t rev = 1;
    nav::UserMapOverrides ov{};
    EXPECT_TRUE(nav::poll_overrides_if_updated(idir, rev, ov));
    EXPECT_EQ(rev, std::int64_t{2});
    EXPECT_EQ(ov.include_zones.size(), std::size_t{1});
    EXPECT_NEAR(ov.include_zones[0].w, 18.5, 1e-6);
    EXPECT_EQ(ov.type_overrides.at("tree_009"), std::string("fruit"));
    EXPECT_EQ(ov.cell_overrides[0].gx, 21);
    EXPECT_EQ(ov.runtime_false_positives[0], std::string("tree_041"));

    // 同 revision 不重复触发。
    EXPECT_FALSE(nav::poll_overrides_if_updated(idir, rev, ov));

    // 半写入损坏 JSON 保持旧状态。
    EXPECT_TRUE(petit::common::write_file_atomic(idir / "user_overrides.json", R"({"revision":99,"bad)"));
    EXPECT_FALSE(nav::poll_overrides_if_updated(idir, rev, ov));
    EXPECT_EQ(rev, std::int64_t{2});

    // 写回 revision=3 再次热重载成功。
    ov.revision = 3;
    EXPECT_TRUE(nav::save_user_overrides(idir / "user_overrides.json", ov).ok());
    EXPECT_TRUE(nav::poll_overrides_if_updated(idir, rev, ov));
    EXPECT_EQ(rev, std::int64_t{3});

    // 06:00 UTC+8 每日重置边界测试：
    // 2026-12-06 21:59:59 UTC == 2026-12-07 05:59:59 UTC+8 => "2026-12-06"
    // 2026-12-06 22:00:00 UTC == 2026-12-07 06:00:00 UTC+8 => "2026-12-07"
    constexpr std::int64_t k2026_12_06_22_00_Utc = 1796594400LL;
    EXPECT_EQ(nav::compute_game_day_key_utc8(k2026_12_06_22_00_Utc - 1), std::string("2026-12-06"));
    EXPECT_EQ(nav::compute_game_day_key_utc8(k2026_12_06_22_00_Utc), std::string("2026-12-07"));

    nav::DailyProgress dp{"2026-12-06", {"tree_0001", "tree_0002"}, {}};
    EXPECT_TRUE(nav::save_daily_progress(idir / "daily_progress.json", dp).ok());
    auto dp_same = nav::load_daily_progress(idir / "daily_progress.json", "2026-12-06");
    EXPECT_TRUE(dp_same.ok());
    EXPECT_EQ(dp_same.value.completed_ids.size(), std::size_t{2});
    auto dp_next = nav::load_daily_progress(idir / "daily_progress.json", "2026-12-07");
    EXPECT_TRUE(dp_next.ok());
    EXPECT_TRUE(dp_next.value.completed_ids.empty());
    EXPECT_EQ(dp_next.value.game_day, std::string("2026-12-07"));

    // MinimapStateWriter <= 12 Hz 限频校验。
    nav::MinimapStateWriter writer(idir / "minimap_state.json", 12.0);
    nav::MinimapStateSnapshot snap{};
    snap.island_id = id1;
    snap.player_x = 4.5;
    snap.player_y = 6.2;
    snap.active_path = {{4.5, 6.2}, {5.5, 6.2}};
    bool wrote = false;
    EXPECT_TRUE(writer.publish(snap, 10.00, false, &wrote).ok());
    EXPECT_TRUE(wrote);
    EXPECT_TRUE(writer.publish(snap, 10.03, false, &wrote).ok()); // 30ms < 83.3ms -> 跳过
    EXPECT_FALSE(wrote);
    EXPECT_TRUE(writer.publish(snap, 10.09, false, &wrote).ok()); // 90ms >= 83.3ms -> 写入
    EXPECT_TRUE(wrote);
    EXPECT_EQ(writer.write_count(), 2);
}

PETIT_TEST(NavVoxelDetectorCrossSeasonAndShakenFruit) {
    // 冬季白雪底图（384x256, tile=32 -> 12x8 格）。
    petit::Image snow(384, 256, petit::PixelFormat::BGR24, 0);
    snow.fill_bgr(242, 240, 238);

    // 杂草（面积 10x10 = 100 < 0.45 * 1024 = 460 -> 应丢弃）。
    snow.fill_rect_bgr({20, 20, 10, 10}, 60, 180, 110);
    // 普通树 @ (80, 72)
    draw_synthetic_tree(snow, 80, 72, 30, false);
    // 果树 @ (176, 72)
    draw_synthetic_tree(snow, 176, 72, 30, true);
    // 同色绿顶屋（宽 90x56 = 5040 > 1.85*1024，带水平屋脊线，无居中细树干）@ (260..350, 32..88)
    snow.fill_rect_bgr({260, 32, 90, 28}, 60, 195, 145);
    snow.fill_rect_bgr({260, 60, 90, 28}, 50, 152, 112);
    // 粘连双树簇（2 棵紧挨树冠 + 2 根细暗树干峰）@ (80, 180) & (112, 180)
    snow.fill_rect_bgr({64, 164, 66, 32}, 65, 185, 135);
    snow.fill_rect_bgr({75, 196, 10, 11}, 22, 42, 72);
    snow.fill_rect_bgr({107, 196, 10, 11}, 22, 42, 72);

    // 极细可跳小溪 (14px <= 13*30/23 ≈ 16.96px, gx=6, x=201..215, y=128..256) + 木桥 (gx=6, gy=5, y=160..192)。
    snow.fill_rect_bgr({201, 128, 14, 128}, 215, 175, 50);
    snow.fill_rect_bgr({192, 160, 32, 32}, 75, 125, 175);

    nav::IslandMeta meta{};
    meta.tile_size_px = 32.0;
    meta.pano_w = 384;
    meta.pano_h = 256;
    meta.grid_w = 12;
    meta.grid_h = 8;

    nav::ClassicalVoxelObjectDetector det;
    auto res = det.detect(snow.view(), meta);
    EXPECT_TRUE(res.ok());

    int plain_cnt = 0, fruit_cnt = 0, bldg_cnt = 0;
    for (const auto& o : res.value.objects) {
        if (o.species == "plain") ++plain_cnt;
        else if (o.species == "fruit") ++fruit_cnt;
        else if (o.species == "building") ++bldg_cnt;
    }
    EXPECT_EQ(fruit_cnt, 1);
    EXPECT_EQ(plain_cnt, 3); // 1 单普通树 + 2 切分双树
    EXPECT_EQ(bldg_cnt, 1);
    EXPECT_EQ(res.value.grid.get(6, 4), nav::GridCellKind::NarrowRiver);
    EXPECT_EQ(res.value.grid.get(6, 5), nav::GridCellKind::Bridge);
    EXPECT_EQ(res.value.grid.get(9, 1), nav::GridCellKind::Building);

    // 夏季绿草底图跨季节验证（不依赖冬季白雪硬阈值）。
    petit::Image grass(256, 192, petit::PixelFormat::BGR24, 0);
    grass.fill_bgr(70, 165, 95);
    draw_synthetic_tree(grass, 80, 80, 30, true, 160, 140, 235); // 樱花果树相对绿草高 ΔE
    nav::IslandMeta gmeta{};
    gmeta.tile_size_px = 32.0;
    gmeta.grid_w = 8;
    gmeta.grid_h = 6;
    auto gres = det.detect(grass.view(), gmeta);
    EXPECT_TRUE(gres.ok());
    EXPECT_EQ(gres.value.objects.size(), std::size_t{1});
    EXPECT_EQ(gres.value.objects[0].species, std::string("fruit"));

    // Phase 2 OnnxVoxelObjectDetector 桩接口验证。
    nav::OnnxVoxelObjectDetector onnx_empty;
    EXPECT_FALSE(onnx_empty.is_ready());
    EXPECT_FALSE(onnx_empty.detect(snow.view(), meta).ok());

    nav::OnnxVoxelObjectDetector onnx_stub(
        [](const petit::ImageView&, const nav::IslandMeta&) {
            nav::OnnxVoxelRawOutput raw{};
            raw.mask_w = 4;
            raw.mask_h = 4;
            raw.semantic_mask.assign(16, static_cast<std::uint8_t>(nav::VoxelSemanticClass::Walkable));
            raw.semantic_mask[5] = static_cast<std::uint8_t>(nav::VoxelSemanticClass::Cliff1);
            raw.boxes.push_back({nav::VoxelSemanticClass::TreeFruit, 64.0, 64.0, 32.0, 32.0, 0.96});
            return petit::Result<nav::OnnxVoxelRawOutput>::success(std::move(raw));
        });
    EXPECT_TRUE(onnx_stub.is_ready());
    auto ores = onnx_stub.detect(snow.view(), meta);
    EXPECT_TRUE(ores.ok());
    EXPECT_EQ(ores.value.objects.size(), std::size_t{1});
    EXPECT_EQ(ores.value.objects[0].species, std::string("fruit"));
    EXPECT_EQ(ores.value.grid.get(1, 1), nav::GridCellKind::Cliff1);

    // 摇光果树防退化合并（shift=+0.2, 距离 <= 0.45 格）。
    nav::MapObject prev_fruit{};
    prev_fruit.id = "tree_0007";
    prev_fruit.species = "fruit";
    prev_fruit.has_fruit_now = true;
    prev_fruit.x = 10.0;
    prev_fruit.y = 8.0;

    nav::MapObject prev_gone{};
    prev_gone.id = "tree_0008";
    prev_gone.species = "plain";
    prev_gone.x = 2.0;
    prev_gone.y = 2.0;

    nav::MapObject fresh_shaken{};
    fresh_shaken.id = "tree_0001";
    fresh_shaken.species = "plain"; // 果已摇光，斑点消失
    fresh_shaken.has_fruit_now = false;
    fresh_shaken.x = 9.95; // + shift (0.2, 0.0) => 10.15, dist = 0.15 <= 0.45
    fresh_shaken.y = 8.05;

    nav::MapObject fresh_new{};
    fresh_new.id = "tree_0002";
    fresh_new.species = "plain";
    fresh_new.x = 15.0;
    fresh_new.y = 12.0;

    const auto merged = nav::merge_incremental_objects(
        {prev_fruit, prev_gone}, {fresh_shaken, fresh_new}, {0.2, 0.0}, 0.45);
    EXPECT_EQ(merged.size(), std::size_t{3});
    EXPECT_EQ(merged[0].id, std::string("tree_0007"));
    EXPECT_EQ(merged[0].species, std::string("fruit"));
    EXPECT_FALSE(merged[0].has_fruit_now);
    EXPECT_FALSE(merged[0].removed);
    EXPECT_EQ(merged[1].id, std::string("tree_0008"));
    EXPECT_TRUE(merged[1].removed);
    EXPECT_EQ(merged[2].species, std::string("plain"));
    EXPECT_TRUE(merged[2].id != "tree_0007" && merged[2].id != "tree_0008");
}

PETIT_TEST(NavOrangeArrowSnowVoAndSoftAnchor) {
    // 亮橙色像素 BGR=(15, 128, 255): H≈14 ∈ [6,21], S≈240, V=255, LAB_a_u8>155, LAB_b_u8>185。
    for (double target_yaw : {0.0, 90.0, -90.0, 180.0}) {
        petit::Image img(240, 200, petit::PixelFormat::BGR24, 220);
        // 放一个橙色正方形干扰物，验证等腰三角几何过滤掉它。
        img.fill_rect_bgr({16, 16, 20, 20}, 15, 128, 255);
        draw_isosceles_triangle(img, 120.0, 100.0, target_yaw, 22.0, 10.0, 11.0, 15, 128, 255);
        const auto hit = nav::detect_map_player_arrow(img.view(), {}, "", 18.0);
        EXPECT_TRUE(hit.has_value());
        EXPECT_NEAR(nav::angle_diff_deg(hit->yaw_deg, target_yaw), 0.0, 6.0);
        const double rad = hit->yaw_deg * nav::kDegToRad;
        EXPECT_NEAR(hit->foot_px.x, hit->centroid_px.x - std::sin(rad) * 18.0, 0.5);
        EXPECT_NEAR(hit->foot_px.y, hit->centroid_px.y + std::cos(rad) * 18.0, 0.5);
    }

    // 好友岛双橙三角 OCR 消歧。
    petit::Image multi(320, 200, petit::PixelFormat::BGR24, 220);
    draw_isosceles_triangle(multi, 80.0, 110.0, 0.0, 20.0, 10.0, 10.0, 15, 128, 255);
    draw_isosceles_triangle(multi, 230.0, 110.0, 90.0, 20.0, 10.0, 10.0, 15, 128, 255);
    auto ocr_cb = [](const petit::ImageView&, const petit::Rect& roi) -> std::string {
        return (roi.center().x > 150) ? "PLAYER_SELF" : "FRIEND_OTHER";
    };
    const auto picked = nav::detect_map_player_arrow(multi.view(), ocr_cb, "PLAYER_SELF", 16.0);
    EXPECT_TRUE(picked.has_value());
    EXPECT_TRUE(picked->centroid_px.x > 180.0);
    EXPECT_EQ(picked->matched_name, std::string("PLAYER_SELF"));

    // 纯白雪地低纹理 VO 权重平滑归 0，且 StallDetector 不误判撞墙。
    nav::VisualOdometry2D vo;
    petit::Image blank_snow(240, 180, petit::PixelFormat::BGR24, 245);
    const auto snow_obs = vo.estimate(blank_snow.view(), blank_snow.view());
    EXPECT_NEAR(snow_obs.w_vo, 0.0, 1e-6);
    EXPECT_FALSE(snow_obs.valid);

    nav::StallDetector stall(4, 1.2, 0.15);
    for (int i = 0; i < 8; ++i) {
        EXPECT_FALSE(stall.update(true, snow_obs));
    }

    // 高纹理平移帧 VO 有效且 w_vo ∈ (0.15, 0.85]。
    const petit::Image world = make_textured_canvas(320, 240);
    const petit::Image f0 = world.crop({30, 30, 240, 180});
    const petit::Image f1 = world.crop({22, 26, 240, 180}); // 画面内容平移 (+8, +4)
    const auto tex_obs = vo.estimate(f0.view(), f1.view());
    EXPECT_TRUE(tex_obs.valid);
    EXPECT_TRUE(tex_obs.w_vo > 0.15 && tex_obs.w_vo <= 0.85);
    EXPECT_NEAR(tex_obs.dx_px, 8.0, 1.5);
    EXPECT_NEAR(tex_obs.dy_px, 4.0, 1.5);

    // 高纹理静止帧连续触发 StallDetector。
    const auto static_obs = vo.estimate(f0.view(), f0.view());
    EXPECT_TRUE(static_obs.valid);
    for (int i = 0; i < 3; ++i) EXPECT_FALSE(stall.update(true, static_obs));
    EXPECT_TRUE(stall.update(true, static_obs));

    // PoseEstimator2D 运动学 + 软锚定 0.45 * min_neighbor_dist 硬门限守卫。
    nav::CalibrationData calib{};
    calib.v_walk = 4.0;
    nav::PoseEstimator2D pe_snow, pe_tex;
    pe_snow.reset(10.0, 10.0, 90.0, 0.5, 5.0); // 朝东 (+x)
    pe_tex.reset(10.0, 10.0, 90.0, 0.5, 5.0);
    nav::MotionCommand cmd{0.5, true, false, 0.0, 1.0, 0.0};
    pe_snow.predict_and_fuse(cmd, &snow_obs, calib);
    EXPECT_NEAR(pe_snow.pose().x, 12.0, 1e-6);
    EXPECT_NEAR(pe_snow.pose().y, 10.0, 1e-6);

    nav::VoObservation good_vo{};
    good_vo.valid = true;
    good_vo.w_vo = 0.80;
    good_vo.dy_px = 2.0 / calib.px_to_tile_vo; // 相机前进 2 tiles
    pe_tex.predict_and_fuse(cmd, &good_vo, calib);
    EXPECT_TRUE(pe_snow.pose().sigma_xy > pe_tex.pose().sigma_xy);

    // min_neighbor_dist = 2.0 => 门限 = 0.45 * 2.0 = 0.90。
    nav::PoseEstimator2D pe;
    pe.reset(10.0, 10.0, 0.0, 0.92, 5.0); // 0.92 >= 0.90 -> 必须拒绝！
    EXPECT_FALSE(pe.try_soft_anchor({11.0, 10.0}, 2.0, 0.6));
    EXPECT_NEAR(pe.pose().x, 10.0, 1e-9);

    pe.reset(10.0, 10.0, 0.0, 0.88, 5.0); // 0.88 < 0.90 -> 允许软锚定 α=0.6
    EXPECT_TRUE(pe.try_soft_anchor({11.0, 10.0}, 2.0, 0.6));
    EXPECT_NEAR(pe.pose().x, 10.6, 1e-9);
    EXPECT_TRUE(pe.pose().sigma_xy < 0.88);

    // ReprobePolicy 默认值与定向 0~2 次拖拽 + EMA 标定。
    nav::ReprobePolicy pol;
    EXPECT_EQ(pol.targets_per_reprobe(), 7);
    EXPECT_NEAR(pol.sigma_reprobe_thresh(), 1.6, 1e-9);
    EXPECT_EQ(pol.evaluate({0.5, 6, 0, false, false}), nav::ReprobeReason::None);
    EXPECT_EQ(pol.evaluate({0.5, 7, 0, false, false}), nav::ReprobeReason::TargetInterval);
    EXPECT_EQ(pol.evaluate({1.6, 0, 0, false, false}), nav::ReprobeReason::SigmaExceeded);
    EXPECT_EQ(pol.evaluate({0.2, 0, 2, false, false}), nav::ReprobeReason::JumpFailures);
    EXPECT_EQ(pol.evaluate({0.2, 0, 0, true, false}), nav::ReprobeReason::Stalled);
    EXPECT_EQ(pol.evaluate({0.2, 0, 0, false, true}), nav::ReprobeReason::TargetMissing);

    nav::IslandMeta mmeta{};
    mmeta.tile_size_px = 32.0;
    mmeta.pano_w = 3000;
    mmeta.pano_h = 1800;
    EXPECT_EQ(nav::plan_directed_map_swipes(mmeta.px_to_tile(1500, 900), mmeta).size(), std::size_t{0});
    const auto sw1 = nav::plan_directed_map_swipes(mmeta.px_to_tile(2100, 900), mmeta);
    EXPECT_EQ(sw1.size(), std::size_t{1});
    EXPECT_TRUE(sw1[0].from.x > sw1[0].to.x); // 向东看 -> 手指向左滑
    const auto sw2 = nav::plan_directed_map_swipes(mmeta.px_to_tile(2900, 1700), mmeta);
    EXPECT_EQ(sw2.size(), std::size_t{2});

    const double old_v = calib.v_walk;
    const double old_dpp = calib.deg_per_camera_px;
    nav::ema_update_calibration(calib, 4.0, 5.0, 20.0, 24.0, 0.5);
    EXPECT_TRUE(calib.v_walk > old_v && calib.v_walk < 5.0);
    EXPECT_TRUE(calib.deg_per_camera_px > old_dpp);
}

PETIT_TEST(NavRoutePlannerAStarBlacklistFilterAndTsp) {
    // 10x7 栅格：x=5 处宽河阻断，y=2 为窄河（可跳 cost=3.5），y=6 为木桥（cost=1.0）。
    nav::GridData gd{};
    gd.width = 10;
    gd.height = 7;
    gd.cells.assign(70, static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
    for (int y = 0; y < 7; ++y) {
        gd.set(5, y, nav::GridCellKind::WaterDeep);
    }
    gd.set(5, 2, nav::GridCellKind::NarrowRiver);
    gd.set(5, 6, nav::GridCellKind::Bridge);

    nav::WeightedTraversableGrid wgrid(gd);
    // cell_overrides 封堵一个无关格再恢复。
    wgrid.apply_cell_overrides({{1, 1, "blocked"}});
    EXPECT_FALSE(wgrid.is_walkable(1, 1));
    wgrid.apply_cell_overrides({{1, 1, "walkable"}});
    EXPECT_TRUE(wgrid.is_walkable(1, 1));

    // 从 (4,2) 到 (6,2)：直接跳窄河 (4,2)->(5,2)->(6,2) 代价 4.5 < 绕桥 y=6。
    const auto p1 = nav::plan_path_astar(wgrid, {4, 2}, {6, 2}, false);
    EXPECT_TRUE(p1.found);
    EXPECT_NEAR(p1.total_cost, 4.5, 1e-6);
    EXPECT_TRUE(p1.waypoints[1].jump);

    // 连续 2 次跳跃失败动态封边 -> 迫使 A* 自动绕走木桥 y=6！
    const nav::GridEdge jedge{4, 2, 5, 2};
    EXPECT_FALSE(wgrid.record_jump_failure(jedge));
    EXPECT_FALSE(wgrid.is_edge_blacklisted(jedge));
    EXPECT_TRUE(wgrid.record_jump_failure(jedge));
    EXPECT_TRUE(wgrid.is_edge_blacklisted(jedge));

    const auto p2 = nav::plan_path_astar(wgrid, {4, 2}, {6, 2}, false);
    EXPECT_TRUE(p2.found);
    bool crossed_bridge = false;
    for (const auto& wp : p2.waypoints) {
        if (wp.gx == 5 && wp.gy == 6) crossed_bridge = true;
        EXPECT_FALSE(wp.gx == 5 && wp.gy == 2);
    }
    EXPECT_TRUE(crossed_bridge);

    // select_approach_xy 避开双树夹缝挑选开放通道格。
    nav::GridData og{};
    og.width = 7;
    og.height = 7;
    og.cells.assign(49, static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
    og.set(3, 3, nav::GridCellKind::Trunk);
    og.set(1, 3, nav::GridCellKind::Trunk);
    og.set(2, 2, nav::GridCellKind::Building);
    og.set(2, 4, nav::GridCellKind::Building);
    nav::WeightedTraversableGrid owg(og);
    nav::MapObject tree{};
    tree.id = "tree_c";
    tree.x = 3.5;
    tree.y = 3.5;
    tree.trunk_x = 3.5;
    tree.trunk_y = 3.5;
    const auto spot = nav::select_approach_xy(owg, tree);
    EXPECT_TRUE(spot.has_value());
    EXPECT_FALSE(spot->gx == 2 && spot->gy == 3); // 避开 (2,3) 夹缝

    // filter_targets_with_overrides 严格优先级验证（含 "只砍框选区域"）。
    std::vector<nav::MapObject> objs = {
        {"t_in", "plain", false, 15.0, 10.0, 15.0, 10.0, 15.0, 11.0},
        {"t_out", "plain", false, 2.0, 2.0, 2.0, 2.0, 2.0, 3.0},
        {"t_done", "plain", false, 16.0, 10.0, 16.0, 10.0, 16.0, 11.0},
        {"t_excl", "plain", false, 17.0, 10.0, 17.0, 10.0, 17.0, 11.0},
        {"t_force", "plain", false, 1.0, 1.0, 1.0, 1.0, 1.0, 2.0},     // 框外+误标但 force_included
        {"t_excl_zone", "plain", false, 20.0, 10.0, 20.0, 10.0, 20.0, 11.0},
        {"t_fp", "plain", false, 14.0, 10.0, 14.0, 10.0, 14.0, 11.0},
        {"t_retype", "plain", false, 13.0, 10.0, 13.0, 10.0, 13.0, 11.0},
        {"b_house", "building", false, 15.0, 12.0, 15.0, 12.0, 15.0, 12.0},
    };
    nav::UserMapOverrides ov{};
    ov.include_zones = {
        {"z1", "Orchard", 10.0, 8.0, 15.0, 6.0, {"woodcutting"}},
        {"z_fish", "OtherTask", 0.0, 0.0, 5.0, 5.0, {"fishing"}}, // 不匹配 woodcutting
    };
    ov.exclude_zones = {{"z2", "Deco", 19.0, 9.0, 3.0, 3.0, {"*"}}};
    ov.excluded_ids = {"t_excl"};
    ov.force_included_ids = {"t_force"};
    ov.custom_nodes = {{"user_001", "fruit", 18.0, 10.0, ""}};
    ov.type_overrides = {{"t_retype", "fruit"}};
    ov.runtime_false_positives = {"t_fp", "t_force"};

    const auto f_all = nav::filter_targets_with_overrides(objs, ov, "woodcutting", {"t_done"}, "all");
    const std::set<std::string> got(f_all.active_ids.begin(), f_all.active_ids.end());
    EXPECT_TRUE(got.count("t_in") == 1);
    EXPECT_TRUE(got.count("t_force") == 1);
    EXPECT_TRUE(got.count("user_001") == 1);
    EXPECT_TRUE(got.count("t_retype") == 1);
    EXPECT_TRUE(got.count("t_out") == 0);
    EXPECT_TRUE(got.count("t_done") == 0);
    EXPECT_TRUE(got.count("t_excl") == 0);
    EXPECT_TRUE(got.count("t_excl_zone") == 0);
    EXPECT_TRUE(got.count("t_fp") == 0);
    EXPECT_TRUE(got.count("b_house") == 0);

    // 验证 type_overrides 生效（fruit_only 仅保留 user_001 与 t_retype）。
    const auto f_fruit = nav::filter_targets_with_overrides(objs, ov, "woodcutting", {"t_done"}, "fruit_only");
    EXPECT_EQ(f_fruit.active_ids.size(), std::size_t{2});

    // 分区 TSP + 2-opt：跨窄河两侧聚类应先清完左侧再跨河。
    nav::GridData tg{};
    tg.width = 12;
    tg.height = 8;
    tg.cells.assign(96, static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
    for (int y = 0; y < 8; ++y) tg.set(6, y, nav::GridCellKind::NarrowRiver);
    nav::WeightedTraversableGrid twg(tg);
    std::vector<nav::MapObject> tsp_targets = {
        {"R1", "plain", false, 8.5, 1.5, 8.5, 1.5, 8.5, 1.5},
        {"L1", "plain", false, 1.5, 6.5, 1.5, 6.5, 1.5, 6.5},
        {"L2", "plain", false, 4.5, 1.5, 4.5, 1.5, 4.5, 1.5},
        {"L3", "plain", false, 1.5, 1.5, 1.5, 1.5, 1.5, 1.5},
        {"R2", "plain", false, 10.5, 6.5, 10.5, 6.5, 10.5, 6.5},
    };
    const auto plan = nav::plan_partitioned_tsp(twg, {1.5, 0.5}, tsp_targets);
    EXPECT_EQ(plan.cluster_count, 2);
    EXPECT_EQ(plan.ordered_ids.size(), std::size_t{5});
    // 前 3 个必全在左侧（L*），后 2 个全在右侧（R*）。
    for (int i = 0; i < 3; ++i) EXPECT_EQ(plan.ordered_ids[static_cast<std::size_t>(i)][0], 'L');
    for (int i = 3; i < 5; ++i) EXPECT_EQ(plan.ordered_ids[static_cast<std::size_t>(i)][0], 'R');

    // max_targets 截断。
    const auto cut = nav::plan_partitioned_tsp(twg, {1.5, 0.5}, tsp_targets, 2);
    EXPECT_EQ(cut.ordered_ids.size(), std::size_t{2});
}

PETIT_TEST(NavActionsInitUpdateWoodcuttingAndProbe) {
    NavTempDir tmp("actions");

    // 合成 320x180 地图帧（含 1 棵果树与 1 个亮橙三角），快速跑完单瓦片 init -> update -> woodcutting。
    auto build_map_frame = [](bool has_fruit) {
        petit::Image img(320, 180, petit::PixelFormat::BGR24, 0);
        img.fill_bgr(242, 240, 238);
        draw_synthetic_tree(img, 120, 80, 30, has_fruit);
        draw_isosceles_triangle(img, 200.0, 90.0, 0.0, 16.0, 8.0, 8.0, 15, 128, 255);
        return img;
    };

    const petit::Image map_with_fruit = build_map_frame(true);
    const petit::Image map_shaken = build_map_frame(false);

    // 1. Shizuku 多指模式执行 PetitIslandMapInit：统一点击左侧 '-' 钮，验证零多指接触且退出 0 残留。
    NavFakeClock clk;
    NavMockTouch touch_be;
    petit::TouchGuard tg_shizuku(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    const NavMockTouch* active_touch = &touch_be;
    NavScriptFrames frames_init([&](int) { return map_with_fruit; });
    NavScriptOcr ocr_init([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (active_touch->phone_open && roi.x == 90 && roi.y == 140) {
            return {{"友呼", {180, 220, 60, 40}, 0.99}, {"地图", {252, 550, 60, 40}, 0.99}};
        }
        if (active_touch->map_open && roi.x >= 300 && roi.y <= 40) {
            return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
        }
        if (active_touch->map_open && roi.x < 300 && roi.y < 100) {
            return {{"TestIsle", {40, 24, 120, 30}, 0.99}};
        }
        return {};
    });
    std::vector<std::string> logs;
    petit::TaskContext ctx{};
    ctx.frames = &frames_init;
    ctx.touch = &tg_shizuku;
    ctx.ocr = &ocr_init;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    nav::IslandMapInitConfig icfg{};
    icfg.pi_root = tmp.path;
    icfg.grid_cols = 1;
    icfg.grid_rows = 1;
    icfg.run_auto_calibration = false;
    EXPECT_TRUE(petit::run_island_map_init(ctx, icfg));
    EXPECT_EQ(tg_shizuku.active_count(), 0);
    EXPECT_TRUE(touch_be.max_contact_seen <= 0); // 不再执行双指捏合

    // 检查是否点击了 (62,34) 与 (1212,54) 且发出了 @@PETIT:METRIC@@。
    bool saw_phone = false, saw_close = false, saw_metric = false;
    int shizuku_zoom_out_clicks = 0;
    for (const auto& op : touch_be.ops) {
        if (op.kind == "click" && op.x1 == 62 && op.y1 == 34) saw_phone = true;
        if (op.kind == "click" && op.x1 == 1212 && op.y1 == 54) saw_close = true;
        if (op.kind == "click" && op.x1 == 54 && op.y1 == 452) ++shizuku_zoom_out_clicks;
    }
    EXPECT_EQ(shizuku_zoom_out_clicks, 6);
    for (const auto& line : logs) {
        if (line.rfind("@@PETIT:METRIC@@ ", 0) == 0) {
            auto jp = petit::parse_json(line.substr(17));
            EXPECT_TRUE(jp.ok() && jp.value.is_object());
            EXPECT_TRUE(jp.value.contains("island_id"));
            EXPECT_TRUE(jp.value.contains("revision"));
            EXPECT_TRUE(jp.value.contains("targets_total"));
            EXPECT_TRUE(jp.value.contains("targets_done"));
            EXPECT_TRUE(jp.value.contains("active_zone_count"));
            EXPECT_TRUE(jp.value.contains("sigma_xy"));
            EXPECT_TRUE(jp.value.contains("reprobes"));
            EXPECT_TRUE(jp.value.contains("fps"));
            saw_metric = true;
        }
    }
    EXPECT_TRUE(saw_phone);
    EXPECT_TRUE(saw_close);
    EXPECT_TRUE(saw_metric);

    const auto ids = nav::list_cached_island_ids(tmp.path);
    EXPECT_EQ(ids.size(), std::size_t{1});
    const fs::path idir = nav::island_dir_path(tmp.path, ids[0]).value;

    // 写入用户框选，验证 Accessibility 单指模式下 PetitIslandMapUpdate：
    // ① 绝不发送 contact >= 1；② 直接点击左侧 '-' 钮 (54,452) 6 次缩放；③ 保留 user_overrides；④ 保留摇光果树！
    nav::UserMapOverrides user_ov{};
    user_ov.revision = 5;
    user_ov.island_id = ids[0];
    user_ov.excluded_ids = {"keep_me_excluded"};
    EXPECT_TRUE(nav::save_user_overrides(idir / "user_overrides.json", user_ov).ok());

    NavMockTouch touch_a11y;
    active_touch = &touch_a11y;
    petit::TouchGuard tg_a11y(touch_a11y, petit::capability_for_backend(petit::BackendMode::Accessibility));
    NavScriptFrames frames_upd([&](int) { return map_shaken; });
    std::vector<std::string> upd_logs;
    ctx.touch = &tg_a11y;
    ctx.frames = &frames_upd;
    ctx.log = [&](std::string_view m) { upd_logs.emplace_back(m); };

    nav::IslandMapUpdateConfig ucfg{};
    ucfg.pi_root = tmp.path;
    ucfg.island_id = ids[0];
    ucfg.grid_cols = 1;
    ucfg.grid_rows = 1;
    ucfg.assume_min_zoom = false;
    const double t_before_a11y = clk.now_s();
    EXPECT_TRUE(petit::run_island_map_update(ctx, ucfg));
    EXPECT_TRUE(touch_a11y.max_contact_seen <= 0); // 严格单指！

    int zoom_out_clicks = 0;
    for (const auto& op : touch_a11y.ops) {
        if (op.kind == "click" && op.x1 == 54 && op.y1 == 452) ++zoom_out_clicks;
    }
    EXPECT_EQ(zoom_out_clicks, 6);
    EXPECT_TRUE(clk.now_s() - t_before_a11y < 8.0); // 不再白等 8s 手动捏合宽限！

    auto ov_after = nav::load_user_overrides(idir / "user_overrides.json");
    EXPECT_TRUE(ov_after.ok());
    EXPECT_EQ(ov_after.value.revision, std::int64_t{5});
    EXPECT_EQ(ov_after.value.excluded_ids[0], std::string("keep_me_excluded"));

    auto objs_after = nav::load_map_objects(idir / "objects.json");
    EXPECT_TRUE(objs_after.ok());
    EXPECT_EQ(objs_after.value.size(), std::size_t{1});
    EXPECT_EQ(objs_after.value[0].species, std::string("fruit")); // 摇光果树防退化！
    EXPECT_FALSE(objs_after.value[0].has_fruit_now);

    // 3. nav_probe_detect_json 输出合法 JSON 且检出对象、箭头与 dhash。
    const std::string pj = petit::nav_probe_detect_json(map_with_fruit.view(), "all");
    auto pjp = petit::parse_json(pj);
    EXPECT_TRUE(pjp.ok() && pjp.value.is_object());
    EXPECT_TRUE(pjp.value.find("ok")->as_bool());
    EXPECT_EQ(pjp.value.find("arrows")->as_array().size(), std::size_t{1});
    EXPECT_EQ(pjp.value.find("objects")->as_array().size(), std::size_t{1});
    EXPECT_EQ(pjp.value.find("dhash64")->as_string().size(), std::size_t{16});

    // 4. 旧计划：即使缓存与树冠帧差均可用，无白线也不得开地图、尝试挥斧或写日进度。
    petit::Image alt_a(1280, 720, petit::PixelFormat::BGR24, 240);
    petit::Image alt_b(1280, 720, petit::PixelFormat::BGR24, 240);
    alt_b.fill_rect_bgr({540, 220, 200, 180}, 40, 140, 60);
    touch_be.map_open = false;
    NavScriptFrames frames_chop([&](int idx) {
        if (touch_be.map_open) return map_shaken;
        return (idx % 2 == 0) ? alt_a : alt_b;
    });
    ctx.frames = &frames_chop;
    ctx.touch = &tg_shizuku;
    nav::AutoWoodcuttingConfig wcfg{};
    wcfg.pi_root = tmp.path;
    wcfg.island_id = ids[0];
    wcfg.max_trees = 1;
    wcfg.hits_per_tree = 1;
    wcfg.auto_eat = false;
    wcfg.nav_timeout_per_tree_s = 10.0;
    wcfg.now_epoch_sec_override = 1796594400LL; // 2026-12-07 06:00:00 UTC+8
    EXPECT_FALSE(petit::run_auto_woodcutting(ctx, wcfg));
    EXPECT_EQ(tg_shizuku.active_count(), 0);

    auto dp_res = nav::load_daily_progress(idir / "daily_progress.json", "2026-12-07");
    EXPECT_FALSE(touch_be.map_open);
    EXPECT_TRUE(!dp_res.ok() || dp_res.value.completed_ids.empty());
}

PETIT_TEST(NavShiftedUpdateFrameAlignmentAndShakeMissGuard) {
    NavTempDir tmp("review_fixes");

    // --- (a) 增量更新偏移 (+32, -16) px 时，pano_rect / grid / objects / approach_xy 保持同一坐标系 ---
    auto make_world = [](bool with_fruit) {
        petit::Image w(448, 288, petit::PixelFormat::BGR24, 0);
        w.fill_bgr(242, 240, 238);
        // 果树 @ world (160, 120) -> prev crop(32,32) 内位于 (128, 88) = tile (4.0, 2.75)
        draw_synthetic_tree(w, 160, 120, 30, with_fruit);
        // 普通树 @ world (288, 120) -> prev crop(32,32) 内位于 (256, 88) = tile (8.0, 2.75)
        draw_synthetic_tree(w, 288, 120, 30, false);
        // 绿顶屋地标 @ world (192..282, 168..224) -> prev crop(32,32) 内位于 (160..250, 136..192)
        w.fill_rect_bgr({192, 168, 90, 28}, 60, 195, 145);
        w.fill_rect_bgr({192, 196, 90, 28}, 50, 152, 112);
        return w;
    };

    const petit::Image world_init = make_world(true);
    const petit::Image world_shaken = make_world(false);
    const petit::Image prev_crop = world_init.crop({32, 32, 320, 224});
    // 视口相对 prev_crop 平移 (+32, -16) px：new_crop(x,y) == world(x+64, y+16) == prev(x+32, y-16)
    const petit::Image shifted_new_crop = world_shaken.crop({64, 16, 320, 224});

    NavFakeClock clk;
    NavMockTouch touch_be;
    petit::TouchGuard tg(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    NavScriptOcr ocr_isle([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (touch_be.phone_open && roi.x == 90 && roi.y == 140) {
            return {{"友呼", {180, 220, 60, 40}, 0.99}, {"地图", {252, 550, 60, 40}, 0.99}};
        }
        if (touch_be.map_open && roi.x >= 300 && roi.y <= 40) {
            return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
        }
        if (touch_be.map_open && roi.x < 300 && roi.y < 100) {
            return {{"ShiftIsle", {40, 24, 120, 30}, 0.99}};
        }
        return {};
    });
    NavScriptFrames frames_init([&](int) { return prev_crop; });

    petit::TaskContext ctx{};
    ctx.frames = &frames_init;
    ctx.touch = &tg;
    ctx.ocr = &ocr_isle;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    nav::IslandMapInitConfig icfg{};
    icfg.pi_root = tmp.path;
    icfg.grid_cols = 1;
    icfg.grid_rows = 1;
    icfg.tile_size_px = 32.0;
    icfg.run_auto_calibration = false;
    EXPECT_TRUE(petit::run_island_map_init(ctx, icfg));

    const auto ids = nav::list_cached_island_ids(tmp.path);
    EXPECT_EQ(ids.size(), std::size_t{1});
    const fs::path idir = nav::island_dir_path(tmp.path, ids[0]).value;

    auto meta_before = nav::load_island_meta(idir / "pano_meta.json");
    auto objs_before = nav::load_map_objects(idir / "objects.json");
    EXPECT_TRUE(meta_before.ok() && objs_before.ok());

    const nav::MapObject* fruit_before = nullptr;
    for (const auto& o : objs_before.value) {
        if (o.species == "fruit") fruit_before = &o;
    }
    EXPECT_TRUE(fruit_before != nullptr);
    const std::string fruit_id = fruit_before->id;
    const double fruit_x0 = fruit_before->x;
    const double fruit_y0 = fruit_before->y;

    // 写入框住旧坐标系果树的 include_zone，确保更新后坐标系一致仍能命中。
    nav::UserMapOverrides ov{};
    ov.revision = 2;
    ov.island_id = ids[0];
    ov.include_zones = {{"z_fruit", "F", fruit_x0 - 0.6, fruit_y0 - 0.6, 1.2, 1.2, {"woodcutting"}}};
    EXPECT_TRUE(nav::save_user_overrides(idir / "user_overrides.json", ov).ok());

    // 执行偏移 (+32, -16) px 的增量更新。
    NavScriptFrames frames_upd([&](int) { return shifted_new_crop; });
    ctx.frames = &frames_upd;
    nav::IslandMapUpdateConfig ucfg{};
    ucfg.pi_root = tmp.path;
    ucfg.island_id = ids[0];
    ucfg.grid_cols = 1;
    ucfg.grid_rows = 1;
    ucfg.tile_size_px = 32.0;
    EXPECT_TRUE(petit::run_island_map_update(ctx, ucfg));

    auto meta_after = nav::load_island_meta(idir / "pano_meta.json");
    auto pano_after = petit::load_png_file(idir / "pano_rect.png");
    auto grid_after = nav::load_grid_bin(idir / "grid.bin");
    auto objs_after = nav::load_map_objects(idir / "objects.json");
    EXPECT_TRUE(meta_after.ok() && pano_after.ok() && grid_after.ok() && objs_after.ok());

    // 1) pano_meta 原点与画布尺寸保持不变。
    EXPECT_NEAR(meta_after.value.origin_px_x, meta_before.value.origin_px_x, 1e-6);
    EXPECT_NEAR(meta_after.value.origin_px_y, meta_before.value.origin_px_y, 1e-6);
    EXPECT_EQ(pano_after.value.width(), prev_crop.width());
    EXPECT_EQ(pano_after.value.height(), prev_crop.height());
    EXPECT_EQ(meta_after.value.grid_w, meta_before.value.grid_w);
    EXPECT_EQ(meta_after.value.grid_h, meta_before.value.grid_h);

    // 2) pano_rect.png 在旧果树像素位置 (128, 88) 仍为树冠绿（未发生 (+32,-16) 撕裂），且红果斑点已更新为摇光绿。
    const std::uint8_t* gp = pano_after.value.ptr(128, 88);
    EXPECT_TRUE(gp[1] > gp[0] + 50 && gp[1] > 150);

    // 3) objects.json 保持稳定 ID、摇光果树 species="fruit"/has_fruit_now=false、tile 坐标未漂移、approach_xy 与 grid.bin 对齐。
    const nav::MapObject* fruit_after = nullptr;
    for (const auto& o : objs_after.value) {
        if (o.id == fruit_id) fruit_after = &o;
    }
    EXPECT_TRUE(fruit_after != nullptr);
    EXPECT_FALSE(fruit_after->removed);
    EXPECT_EQ(fruit_after->species, std::string("fruit"));
    EXPECT_FALSE(fruit_after->has_fruit_now);
    EXPECT_NEAR(fruit_after->x, fruit_x0, 0.25);
    EXPECT_NEAR(fruit_after->y, fruit_y0, 0.25);

    const nav::WeightedTraversableGrid wg_after(grid_after.value);
    const int tgx = static_cast<int>(std::floor(fruit_after->trunk_x));
    const int tgy = static_cast<int>(std::floor(fruit_after->trunk_y));
    EXPECT_EQ(wg_after.cell_kind(tgx, tgy), nav::GridCellKind::Trunk);
    const int agx = static_cast<int>(std::floor(fruit_after->approach_x));
    const int agy = static_cast<int>(std::floor(fruit_after->approach_y));
    EXPECT_TRUE(wg_after.is_walkable(agx, agy));
    EXPECT_TRUE(std::hypot(fruit_after->approach_x - fruit_after->trunk_x,
                           fruit_after->approach_y - fruit_after->trunk_y) <= 1.8);

    // 4) 既有 user_overrides include_zone 依然精准选中该果树。
    const auto filt = nav::filter_targets_with_overrides(objs_after.value, ov, "woodcutting", {}, "all");
    EXPECT_EQ(filt.active_ids.size(), std::size_t{1});
    EXPECT_EQ(filt.active_ids[0], fruit_id);

    // --- (b) want_shake=true 但零「摇树」胶囊点击时，confirmed_hit 必须保持 false ---
    // 将果树标记 has_fruit_now=true 供 shake_only / shake_then_chop 选中。
    auto objs_fruit_ready = objs_after.value;
    for (auto& o : objs_fruit_ready) {
        if (o.id == fruit_id) o.has_fruit_now = true;
    }
    EXPECT_TRUE(nav::save_map_objects(idir / "objects.json", objs_fruit_ready).ok());

    // 构造地图帧：玩家橙三角直接站在果树站位格附近，随后主画面始终为纯静态空白帧（无暗棕摇树胶囊，无树冠帧差）。
    petit::Image map_near(320, 224, petit::PixelFormat::BGR24, 0);
    map_near.fill_bgr(242, 240, 238);
    const nav::Vec2d app_px = meta_after.value.tile_to_px(fruit_after->approach_x, fruit_after->approach_y);
    // 朝北 yaw=0° 时 foot_y = cy + 18 => cy = app_px.y - 18
    draw_isosceles_triangle(map_near, app_px.x, app_px.y - 18.0, 0.0, 16.0, 8.0, 8.0, 15, 128, 255);
    const petit::Image empty_world(1280, 720, petit::PixelFormat::BGR24, 240);

    NavScriptOcr ocr_empty([](const petit::Rect&) { return std::vector<petit::OcrHit>{}; });
    ctx.ocr = &ocr_empty;

    for (const std::string mode : {"shake_only", "shake_then_chop"}) {
        std::error_code ec;
        fs::remove(idir / "daily_progress.json", ec);
        touch_be.map_open = false;
        NavScriptFrames frames_miss([&](int) {
            return touch_be.map_open ? map_near : empty_world;
        });
        ctx.frames = &frames_miss;

        nav::AutoWoodcuttingConfig wcfg{};
        wcfg.pi_root = tmp.path;
        wcfg.island_id = ids[0];
        wcfg.species_mode = mode;
        wcfg.max_trees = 1;
        wcfg.hits_per_tree = 1;
        wcfg.auto_eat = false;
        wcfg.nav_timeout_per_tree_s = 6.0;
        wcfg.now_epoch_sec_override = 1796594400LL;
        EXPECT_FALSE(petit::run_auto_woodcutting(ctx, wcfg));

        // 未点击到任何摇树胶囊（且静态帧无砍树抖动）=> 不得误记为已完成！
        auto dp = nav::load_daily_progress(idir / "daily_progress.json", "2026-12-07");
        EXPECT_TRUE(!dp.ok() || dp.value.completed_ids.empty());
    }
}

namespace {

void nav01_put_le16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
}

void nav01_put_le32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu));
    }
}

void nav01_put_i32(std::vector<std::uint8_t>& out, std::int32_t v) {
    std::uint32_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    nav01_put_le32(out, u);
}

void nav01_put_f32(std::vector<std::uint8_t>& out, float v) {
    std::uint32_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    nav01_put_le32(out, u);
}

std::vector<std::uint8_t> nav01_make_btid(
    int scene,
    int map_id,
    const std::vector<std::pair<std::int16_t, std::int16_t>>& cells) {
    std::vector<std::uint8_t> out;
    out.insert(out.end(), {'B', 'T', 'I', 'D'});
    nav01_put_le32(out, 2);
    nav01_put_le32(out, static_cast<std::uint32_t>(scene));
    nav01_put_le32(out, static_cast<std::uint32_t>(map_id));
    nav01_put_le32(out, 0);
    nav01_put_le32(out, 1);
    for (int i = 0; i < 20; ++i) out.push_back(0);
    nav01_put_le32(out, static_cast<std::uint32_t>(cells.size()));
    for (const auto& [gx, gz] : cells) {
        nav01_put_le16(out, static_cast<std::uint16_t>(gx));
        nav01_put_le16(out, static_cast<std::uint16_t>(gz));
    }
    return out;
}

std::vector<std::uint8_t> nav01_make_nvdb(int map_id) {
    const std::array<std::array<float, 3>, 4> verts = {{
        {-5.0f, 1.0f, -5.0f},
        {5.0f, 1.0f, -5.0f},
        {5.0f, 1.0f, 5.0f},
        {-5.0f, 1.0f, 5.0f},
    }};
    const std::array<std::array<std::uint16_t, 3>, 2> polys = {{{0, 1, 2}, {0, 2, 3}}};

    std::vector<std::uint8_t> tile;
    tile.insert(tile.end(), {'V', 'A', 'N', 'D'});
    nav01_put_i32(tile, 16);
    for (int i = 0; i < 12; ++i) tile.push_back(0);
    nav01_put_i32(tile, static_cast<std::int32_t>(polys.size()));
    nav01_put_i32(tile, static_cast<std::int32_t>(verts.size()));
    for (int i = 28; i < 72; ++i) tile.push_back(0);
    for (const auto& v : verts) {
        nav01_put_f32(tile, v[0]);
        nav01_put_f32(tile, v[1]);
        nav01_put_f32(tile, v[2]);
    }
    for (const auto& p : polys) {
        const std::size_t start = tile.size();
        for (std::uint16_t idx : p) nav01_put_le16(tile, idx);
        tile.resize(start + 24, 0);
        nav01_put_le16(tile, 1);
        tile.resize(start + 27, 0);
        tile.push_back(0);
        tile.push_back(static_cast<std::uint8_t>(p.size()));
        tile.resize(start + 32, 0);
    }

    std::vector<std::uint8_t> surface_tiles;
    nav01_put_le32(surface_tiles, 1);
    nav01_put_le32(surface_tiles, static_cast<std::uint32_t>(tile.size()));
    surface_tiles.insert(surface_tiles.end(), tile.begin(), tile.end());
    for (int i = 0; i < 16; ++i) surface_tiles.push_back(0);

    const std::string name = "NavmeshSurface_0";
    std::vector<std::uint8_t> surface;
    nav01_put_le32(surface, 4 + static_cast<std::uint32_t>(name.size()) +
                                static_cast<std::uint32_t>(surface_tiles.size()));
    nav01_put_le32(surface, static_cast<std::uint32_t>(name.size()));
    surface.insert(surface.end(), name.begin(), name.end());
    surface.insert(surface.end(), surface_tiles.begin(), surface_tiles.end());

    std::vector<std::uint8_t> out;
    out.insert(out.end(), {'N', 'V', 'D', 'B'});
    nav01_put_le32(out, static_cast<std::uint32_t>(map_id));
    nav01_put_le32(out, 0x12345678u);
    nav01_put_le32(out, 0x9ABCDEF0u);
    nav01_put_le32(out, 1);
    out.insert(out.end(), surface.begin(), surface.end());
    return out;
}

void nav01_write_bytes(const fs::path& path, const std::vector<std::uint8_t>& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    EXPECT_TRUE(ofs.is_open());
    if (!bytes.empty()) {
        ofs.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }
    EXPECT_TRUE(ofs.good());
}

void nav01_populate_cache_uid(const fs::path& nav_dir,
                              const fs::path& btid_dir,
                              const nav::bpp::MapKey& key,
                              const std::string& nav_filename,
                              const std::vector<std::pair<std::int16_t, std::int16_t>>& beach_cells,
                              bool include_farmland) {
    nav01_write_bytes(nav_dir / nav_filename, nav01_make_nvdb(key.map_id));
    const auto default_btid = nav01_make_btid(key.scene, key.map_id, {{416, 208}});
    const auto beach_btid = nav01_make_btid(key.scene, key.map_id, beach_cells);
    for (const auto layer : nav::bpp::kRequiredLayers) {
        if (!include_farmland && layer == "Farmland") continue;
        const auto& payload = (layer == "Beach") ? beach_btid : default_btid;
        nav01_write_bytes(btid_dir / (key.prefix() + "_" + std::string(layer) + ".bin"), payload);
    }
}

void nav01_write_manifest(const fs::path& dest_root,
                          const nav::bpp::MapKey& key,
                          const std::string& uid,
                          const std::string& nav_rel,
                          const std::string& btid_rel_dir,
                          bool include_farmland) {
    const fs::path mf_path = dest_root / ("manifest_" + key.prefix() + "_Uid_" + uid + ".txt");
    std::ofstream mf(mf_path, std::ios::trunc);
    EXPECT_TRUE(mf.is_open());
    mf << "PETIT_BPP_SNAPSHOT_V1\n";
    mf << "uid\t" << uid << "\n";
    mf << "source\t/synthetic/game_cache\n";
    mf << "missing\t" << (include_farmland ? "" : "Farmland") << "\n";
    const auto nav_sz = fs::exists(dest_root / nav_rel) ? fs::file_size(dest_root / nav_rel) : 4u;
    mf << nav_sz << "\t1\t" << nav_rel << "\n";
    for (const auto layer : nav::bpp::kRequiredLayers) {
        if (!include_farmland && layer == "Farmland") continue;
        const std::string rel = btid_rel_dir + "/" + key.prefix() + "_" + std::string(layer) + ".bin";
        const auto sz = fs::exists(dest_root / rel) ? fs::file_size(dest_root / rel) : 4u;
        mf << sz << "\t1\t" << rel << "\n";
    }
    EXPECT_TRUE(mf.good());
}

} // namespace

// NAV-01 正例：完整缓存切换账号（统一规范布局 + 兼容历史 Uid_<uid>/Navmesh 目录）一次命中正确路径并正常重建。
PETIT_TEST(BppNav01AccountSwitchAlignedLayoutAndLegacyUidDirRebuild) {
    namespace bpp = nav::bpp;
    const bpp::MapKey key{2, 10000031};

    // (a) 规范同步布局：sync_read_only_snapshot 写入 <dest>/Navmesh/Uid_<uid>/，切号后离线加载与无 manifest 枚举均一次命中。
    {
        NavTempDir src_tmp("nav01_src");
        NavTempDir dst_tmp("nav01_dst");
        const fs::path src = src_tmp.path / "game_cache";
        const fs::path dest = dst_tmp.path / "snapshot";

        nav01_populate_cache_uid(src / "Navmesh" / "Uid_10001",
                                 src / "BlockTerrainInfo" / "Uid_10001",
                                 key, "navmesh_2_10000031_101.nav", {{416, 208}}, true);
        nav01_populate_cache_uid(src / "Navmesh" / "Uid_20002",
                                 src / "BlockTerrainInfo" / "Uid_20002",
                                 key, "navmesh_2_10000031_202.nav", {{416, 208}, {417, 208}}, true);

        auto synced_a = bpp::sync_read_only_snapshot(dest, key, src, "", "10001");
        EXPECT_TRUE(synced_a.ok());
        EXPECT_EQ(synced_a.value.uid, std::string("10001"));
        EXPECT_TRUE(fs::is_regular_file(dest / "Navmesh" / "Uid_10001" / "navmesh_2_10000031_101.nav"));
        EXPECT_TRUE(fs::is_regular_file(dest / "BlockTerrainInfo" / "Uid_10001" / "2_10000031_Beach.bin"));

        auto synced_b = bpp::sync_read_only_snapshot(dest, key, src, "", "20002");
        EXPECT_TRUE(synced_b.ok());
        EXPECT_EQ(synced_b.value.uid, std::string("20002"));
        EXPECT_TRUE(fs::is_regular_file(dest / "Navmesh" / "Uid_20002" / "navmesh_2_10000031_202.nav"));
        EXPECT_TRUE(fs::is_regular_file(dest / "BlockTerrainInfo" / "Uid_20002" / "2_10000031_Beach.bin"));

        // 源缓存移除后切号读取：直接命中目标账号快照并完成地图融合重建。
        fs::remove_all(src);
        auto offline_b = bpp::sync_read_only_snapshot(dest, key, src, "", "20002");
        EXPECT_TRUE(offline_b.ok());
        EXPECT_EQ(offline_b.value.uid, std::string("20002"));
        EXPECT_EQ(offline_b.value.navmesh_path.filename().string(),
                  std::string("navmesh_2_10000031_202.nav"));

        // 删掉账号 20002 的 manifest（仅保留账号 10001 manifest）时，仍应通过统一目录布局直接命中 20002。
        fs::remove(dest / "manifest_2_10000031_Uid_20002.txt");
        auto no_mf_b = bpp::load_synced_snapshot(dest, key, "20002");
        EXPECT_TRUE(no_mf_b.ok());
        EXPECT_EQ(no_mf_b.value.uid, std::string("20002"));

        auto fusion = bpp::build_fusion_from_snapshot(no_mf_b.value, key, {}, 32);
        EXPECT_TRUE(fusion.ok());
        EXPECT_EQ(fusion.value.model.cols, 208);
        EXPECT_EQ(fusion.value.model.rows, 144);
        EXPECT_EQ(fusion.value.model.beach_cells, 2);
    }

    // (b) 历史布局 <dest>/Uid_<uid>/Navmesh/ 换号场景（原 NAV-01 必现 SIGSEGV 路径）：
    //     一次命中正确目录并正常重建，零递归、零误判缺失。
    {
        NavTempDir legacy_tmp("nav01_legacy");
        const fs::path dest = legacy_tmp.path / "snapshot";

        nav01_populate_cache_uid(dest / "Uid_10001" / "Navmesh",
                                 dest / "Uid_10001" / "BlockTerrainInfo",
                                 key, "navmesh_2_10000031_101.nav", {{416, 208}}, false);
        nav01_write_manifest(dest, key, "10001",
                             "Uid_10001/Navmesh/navmesh_2_10000031_101.nav",
                             "Uid_10001/BlockTerrainInfo", false);

        // 仅存在账号 10001 的历史 Uid_<uid>/Navmesh 完整快照时切换至 20002：不得触发 "__any__" 无限递归。
        auto fallback_a = bpp::load_synced_snapshot(dest, key, "20002");
        EXPECT_TRUE(fallback_a.ok());
        EXPECT_EQ(fallback_a.value.uid, std::string("10001"));
        auto fusion_a = bpp::build_fusion_from_snapshot(fallback_a.value, key, {}, 32);
        EXPECT_TRUE(fusion_a.ok());
        EXPECT_EQ(fusion_a.value.model.beach_cells, 1);

        // 再加入账号 20002 的历史 Uid_20002/Navmesh 完整缓存（无 20002 manifest，仅存 10001 manifest）：
        // 必须一次命中 20002 路径并重建出 20002 的地形。
        nav01_populate_cache_uid(dest / "Uid_20002" / "Navmesh",
                                 dest / "Uid_20002" / "BlockTerrainInfo",
                                 key, "navmesh_2_10000031_202.nav", {{416, 208}, {417, 208}}, false);
        auto switched_b = bpp::load_synced_snapshot(dest, key, "20002");
        EXPECT_TRUE(switched_b.ok());
        EXPECT_EQ(switched_b.value.uid, std::string("20002"));
        EXPECT_EQ(switched_b.value.navmesh_path.filename().string(),
                  std::string("navmesh_2_10000031_202.nav"));

        auto fusion_b = bpp::build_fusion_from_snapshot(switched_b.value, key, {}, 32);
        EXPECT_TRUE(fusion_b.ok());
        EXPECT_EQ(fusion_b.value.model.cols, 208);
        EXPECT_EQ(fusion_b.value.model.rows, 144);
        EXPECT_EQ(fusion_b.value.model.beach_cells, 2);

        // 候选根探测亦兼容历史 Uid_<uid>/Navmesh 目录，不误把 Uid_<uid> 子目录当成根。
        const auto roots = bpp::collect_candidate_cache_roots(dest);
        EXPECT_TRUE(std::any_of(roots.begin(), roots.end(), [&](const fs::path& p) {
            return p.lexically_normal() == dest.lexically_normal();
        }));
    }
}

// NAV-01 反例：残留/损坏 manifest 与缓存文件缺失时，有界重试硬护栏必须优雅返回失败，零无限递归、零崩溃。
PETIT_TEST(BppNav01CorruptManifestAndMissingCacheBoundedFailureGuard) {
    namespace bpp = nav::bpp;
    const bpp::MapKey key{2, 10000031};

    // (a) 残留 manifest 存在但 .nav 缺失：同号、切号、空号及历史 "__any__" 均须有界返回失败。
    {
        NavTempDir tmp("nav01_missing_nav");
        const fs::path dest = tmp.path / "snapshot";
        const fs::path btid_dir = dest / "Uid_10001" / "BlockTerrainInfo";
        const auto btid = nav01_make_btid(key.scene, key.map_id, {{416, 208}});
        for (const auto layer : bpp::kRequiredLayers) {
            if (layer == "Farmland") continue;
            nav01_write_bytes(btid_dir / (key.prefix() + "_" + std::string(layer) + ".bin"), btid);
        }
        nav01_write_manifest(dest, key, "10001",
                             "Uid_10001/Navmesh/navmesh_2_10000031_101.nav",
                             "Uid_10001/BlockTerrainInfo", false);

        const auto r_same = bpp::load_synced_snapshot(dest, key, "10001");
        EXPECT_FALSE(r_same.ok());
        EXPECT_FALSE(r_same.error.empty());

        const auto r_switch = bpp::load_synced_snapshot(dest, key, "20002");
        EXPECT_FALSE(r_switch.ok());
        EXPECT_FALSE(r_switch.error.empty());

        const auto r_empty = bpp::load_synced_snapshot(dest, key, "");
        EXPECT_FALSE(r_empty.ok());
        EXPECT_FALSE(r_empty.error.empty());

        const auto r_any = bpp::load_synced_snapshot(dest, key, "__any__");
        EXPECT_FALSE(r_any.ok());
        EXPECT_FALSE(r_any.error.empty());
    }

    // (b) 损坏 manifest 头 + 缺失必需 BTID 层，以及截断 manifest（仅有 .nav 无 BTID 层）与不存在目录。
    {
        NavTempDir tmp("nav01_corrupt_mf");
        const fs::path dest = tmp.path / "snapshot";
        nav01_write_bytes(dest / "Navmesh" / "Uid_10001" / "navmesh_2_10000031_101.nav",
                          nav01_make_nvdb(key.map_id));
        {
            std::ofstream mf(dest / "manifest_2_10000031_Uid_10001.txt", std::ios::trunc);
            mf << "CORRUPTED_HEADER\ngarbage\n";
        }
        EXPECT_FALSE(bpp::load_synced_snapshot(dest, key, "10001").ok());
        EXPECT_FALSE(bpp::load_synced_snapshot(dest, key, "20002").ok());

        // 合法头但仅含 .nav、缺失全部必需 BTID 层的截断 manifest。
        {
            std::ofstream mf(dest / "manifest_2_10000031_Uid_10001.txt", std::ios::trunc);
            mf << "PETIT_BPP_SNAPSHOT_V1\n";
            mf << "uid\t10001\n";
            mf << "source\t/synthetic/game_cache\n";
            mf << "missing\t\n";
            mf << fs::file_size(dest / "Navmesh" / "Uid_10001" / "navmesh_2_10000031_101.nav")
               << "\t1\tNavmesh/Uid_10001/navmesh_2_10000031_101.nav\n";
        }
        EXPECT_FALSE(bpp::load_synced_snapshot(dest, key, "10001").ok());
        EXPECT_FALSE(bpp::load_synced_snapshot(dest, key, "20002").ok());
        EXPECT_FALSE(bpp::load_synced_snapshot(tmp.path / "nonexistent_dir", key, "20002").ok());
    }

    // (c) 异账号损坏 manifest 与本账号完整 manifest 共存时，跳过坏清单直接命中完整快照。
    {
        NavTempDir tmp("nav01_mixed_mf");
        const fs::path dest = tmp.path / "snapshot";
        nav01_populate_cache_uid(dest / "Navmesh" / "Uid_20002",
                                 dest / "BlockTerrainInfo" / "Uid_20002",
                                 key, "navmesh_2_10000031_202.nav", {{416, 208}}, false);
        nav01_write_manifest(dest, key, "20002",
                             "Navmesh/Uid_20002/navmesh_2_10000031_202.nav",
                             "BlockTerrainInfo/Uid_20002", false);
        // 写入账号 10001 的损坏残留 manifest（指向不存在的 .nav）。
        nav01_write_manifest(dest, key, "10001",
                             "Uid_10001/Navmesh/navmesh_2_10000031_missing.nav",
                             "Uid_10001/BlockTerrainInfo", false);

        const auto loaded_target = bpp::load_synced_snapshot(dest, key, "20002");
        EXPECT_TRUE(loaded_target.ok());
        EXPECT_EQ(loaded_target.value.uid, std::string("20002"));

        const auto loaded_auto = bpp::load_synced_snapshot(dest, key, "");
        EXPECT_TRUE(loaded_auto.ok());
        EXPECT_EQ(loaded_auto.value.uid, std::string("20002"));
    }
}

PETIT_TEST(WoodLinePlanNoMapStaticFrameAndLowTextureVoFallbackH05) {
    using namespace petit;
    const auto valid = nav::AutoWoodcuttingConfig::from_json(
        R"({"species_mode":"all","auto_init_if_missing":true,"sun_hours":"06:30-17:15"})");
    EXPECT_TRUE(valid.valid);
    EXPECT_EQ(valid.sunrise, 390);
    EXPECT_EQ(valid.sunset, 1035);
    for (auto hours : {"24:00-16:00", "07:30-07:30", "7:00-16:00", "07:00-16:88"}) {
        auto cfg =
            nav::AutoWoodcuttingConfig::from_json(std::string("{\"sun_hours\":\"") + hours + "\"}");
        EXPECT_FALSE(cfg.valid);
    }

    // 1. 静态缓存帧：绝不重复推杆（只推 1 步即因画面未更新停机）
    {
        NavMockTouch input;
        TouchGuard guard(input, capability_for_backend(BackendMode::Accessibility));
        NavFakeClock clock;
        CoordMapper mapper;
        Image road(1280, 720, 3);
        road.fill_bgr(55, 168, 72);
        road.fill_rect_bgr({600, 0, 80, 720}, 43, 85, 132);
        road.fill_rect_bgr({636, 0, 8, 720}, 232, 232, 232);
        NavScriptFrames still([&](int) { return road; });
        TaskContext ctx{};
        ctx.mapper = &mapper;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.frames = &still;
        for (auto mode : {"shake_only", "plain_only", "fruit_only", "invalid"}) {
            auto cfg = valid;
            cfg.species_mode = mode;
            EXPECT_FALSE(run_auto_woodcutting(ctx, cfg));
            EXPECT_TRUE(input.ops.empty());
        }
        EXPECT_FALSE(run_auto_woodcutting(ctx, valid));
        EXPECT_FALSE(input.map_open);
        EXPECT_EQ(input.ops.size(), std::size_t{1});
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 2. [H-05] 必增回归单测：低纹理地面连续 4 帧 VO Unknown，但画面更新且路线连续可见，绝不 3 帧误熔断
    {
        NavMockTouch input;
        TouchGuard guard(input, capability_for_backend(BackendMode::Accessibility));
        NavFakeClock clock;
        CoordMapper mapper;
        int frame_idx = 0;
        NavScriptFrames frames([&](int i) {
            frame_idx = i;
            if (i >= 5) clock.sleep_s(120.0); // 第 5 步后由超时正常停机
            Image f(1280, 720, 3);
            f.fill_bgr(55, 168, 72);
            f.fill_rect_bgr({600, 0, 80, 720}, 43, 85, 132);
            f.fill_rect_bgr({636, 0, 8, 720}, 232, 232, 232);
            // 低纹理单小块随步移动，确保 route_frame_changed=true 且 VO 低纹理返回 Unknown
            f.fill_rect_bgr({350, 180 + (i % 6) * 45, 16, 16}, 130, 140, 150);
            return f;
        });
        TaskContext ctx{};
        ctx.mapper = &mapper;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.frames = &frames;
        auto cfg = valid;
        cfg.nav_timeout_per_tree_s = 45.0;
        (void)run_auto_woodcutting(ctx, cfg);
        EXPECT_TRUE(input.ops.size() >= std::size_t{4}); // 连续推进至少 4 步，未在 3 帧内误熔断
        EXPECT_EQ(guard.active_count(), 0);
    }
}

PETIT_TEST(WoodLineStationFollowToEndSlideRecheckPassesH08) {
    // [H-08] 必增回归单测：站点停步前状态为 Follow，停步惯性微滑后复核帧状态变为 End（同侧站点），必须复核通过并成功砍树！
    using namespace petit;
    NavMockTouch input;
    TouchGuard guard(input, capability_for_backend(BackendMode::Shizuku));
    NavFakeClock clock;
    CoordMapper mapper;
    NavScriptFrames frames([&](int i) {
        Image frame(1280, 720, 3);
        frame.fill_bgr(55, 168, 72);
        // i==0: 尚在 Follow 态（白线通顶）；i>=1: 停步微滑进入末站 End 态（上方收尾）
        const int road = 640 - (i >= 2 ? 32 : 0);
        const int start_y = (i >= 1) ? 414 : 0;
        const int trunk_left = road + 120;
        frame.fill_rect_bgr({road - 40, start_y, 80, 720 - start_y}, 43, 85, 132);
        frame.fill_rect_bgr({road - 4, start_y, 8, 720 - start_y}, 232, 232, 232);
        // 右侧原始沙土砖站点
        frame.fill_rect_bgr({road + 40, 380, 76, 80}, 123, 180, 220);
        for (int x = trunk_left; x < trunk_left + 30; ++x) {
            const int shade = (x % 6 < 3) ? 0 : 12;
            frame.fill_rect_bgr({x, 250, 1, 170}, 56 + shade / 2, 92 + shade, 128 + shade);
        }
        // 挥斧后树干受击高亮反馈
        if (i >= 3) {
            frame.fill_rect_bgr({trunk_left, 335, 30, 50}, 25, 169, 238);
        }
        frame.fill_rect_bgr({395, 295, 22, 22}, i % 2 ? 99 : 60, 40, 160);
        return frame;
    });
    NavScriptOcr ocr([&](const Rect& roi) -> std::vector<OcrHit> {
        const Point c = mapper.point("cast_button");
        if (roi.center() == c) {
            return {{"砍树", {c.x - 20, c.y + 40, 40, 14}, 0.98}};
        }
        return {};
    });
    TaskContext ctx{};
    ctx.mapper = &mapper;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.frames = &frames;
    ctx.ocr = &ocr;
    nav::AutoWoodcuttingConfig cfg{};
    cfg.hits_per_tree = 1;
    cfg.max_trees = 1;
    cfg.auto_eat = false;
    cfg.now_epoch_sec_override = 1796616000LL; // 2026-12-07 12:00:00 UTC+8 (正午)
    EXPECT_TRUE(run_auto_woodcutting(ctx, cfg));
    EXPECT_EQ(guard.active_count(), 0);
}

PETIT_TEST(WoodLineDetectorOptionCvAiAndFallback) {
    using namespace petit;

    // 1. 解析默认值与 cv / ai（大小写兼容）及非法值拦截（后续合法 sun_hours 绝不可覆写 valid=false）。
    const auto def_cfg = nav::AutoWoodcuttingConfig::from_json("{}");
    EXPECT_TRUE(def_cfg.valid);
    EXPECT_EQ(def_cfg.line_detector, std::string("ai"));

    const auto ai_cfg = nav::AutoWoodcuttingConfig::from_json(R"({"line_detector":"AI","sun_hours":"07:00-16:00"})");
    EXPECT_TRUE(ai_cfg.valid);
    EXPECT_EQ(ai_cfg.line_detector, std::string("ai"));

    const auto bad_str = nav::AutoWoodcuttingConfig::from_json(R"({"line_detector":"onnx","sun_hours":"07:00-16:00"})");
    EXPECT_FALSE(bad_str.valid);
    const auto bad_type = nav::AutoWoodcuttingConfig::from_json(R"({"line_detector":true})");
    EXPECT_FALSE(bad_type.valid);

    // 2. 运行期拦截非法 line_detector（零触控）；选择 ai 但未加载 inland_seg 时自动告警回退传统 CV。
    NavMockTouch input;
    TouchGuard guard(input, capability_for_backend(BackendMode::Accessibility));
    NavFakeClock clock;
    CoordMapper mapper;
    Image road(1280, 720, 3);
    road.fill_bgr(55, 168, 72);
    road.fill_rect_bgr({600, 0, 80, 720}, 43, 85, 132);
    road.fill_rect_bgr({636, 0, 8, 720}, 232, 232, 232);
    NavScriptFrames still([&](int) { return road; });
    std::vector<std::string> logs;
    TaskContext ctx{};
    ctx.mapper = &mapper;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.frames = &still;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    nav::AutoWoodcuttingConfig bad_run{};
    bad_run.line_detector = "bad_backend";
    EXPECT_FALSE(run_auto_woodcutting(ctx, bad_run));
    EXPECT_TRUE(input.ops.empty());

    EXPECT_FALSE(run_auto_woodcutting(ctx, ai_cfg));
    EXPECT_EQ(input.ops.size(), std::size_t{1});
    bool saw_fallback_log = false;
    for (const auto& line : logs) {
        if (line.find("回退传统 CV") != std::string::npos) {
            saw_fallback_log = true;
            break;
        }
    }
    EXPECT_TRUE(saw_fallback_log);
}

PETIT_TEST(WoodLineSkippedEmptyStationContinuesToNextTree) {
    // 站点 #1 仅有路旁沙土砖但外侧无树干（空桩/杂色误停）：必须安全跳过该站并继续沿白线前进，成功砍倒站点 #2。
    using namespace petit;
    NavMockTouch input;
    TouchGuard guard(input, capability_for_backend(BackendMode::Shizuku));
    NavFakeClock clock;
    CoordMapper mapper;
    // 帧序列：
    // 0..1: 站点 #1（右侧沙土砖但无树干）-> harvest 复核无树干后返回 SkippedStation，进入 leaving 冷却
    // 2..5: 普通直路前进（每帧背景平移提供真实位移，满足 steps_since_harvest > 0 && clear_steps >= 2 解除 leaving）
    // 6.. : 站点 #2（右侧沙土砖 + 真实树干，挥斧后出现受击高亮）-> 成功砍倒 1 棵
    NavScriptFrames frames([&](int i) {
        Image frame(1280, 720, 3);
        frame.fill_bgr(55, 168, 72);
        // 用移动的纹理块模拟真实前行画面运动
        for (int k = 0; k < 5; ++k) {
            const int gy = (80 + k * 130 + i * 28) % 660;
            frame.fill_rect_bgr({220, gy, 36, 26}, 38, 128, 52);
            frame.fill_rect_bgr({1020, gy, 36, 26}, 38, 128, 52);
        }
        const int road = 640 - (i >= 8 ? 32 : 0);
        frame.fill_rect_bgr({road - 40, 0, 80, 720}, 43, 85, 132);
        frame.fill_rect_bgr({road - 4, 0, 8, 720}, 232, 232, 232);
        if (i <= 1) {
            // 站点 #1：无树干
            frame.fill_rect_bgr({road + 40, 380, 76, 80}, 123, 180, 220);
        } else if (i >= 6) {
            // 站点 #2：有沙土砖 + 树干 + 受击高亮
            frame.fill_rect_bgr({road + 40, 380, 76, 80}, 123, 180, 220);
            const int trunk_left = road + 120;
            for (int x = trunk_left; x < trunk_left + 30; ++x) {
                const int shade = (x % 6 < 3) ? 0 : 12;
                frame.fill_rect_bgr({x, 250, 1, 170}, 56 + shade / 2, 92 + shade, 128 + shade);
            }
            if (i >= 9) {
                frame.fill_rect_bgr({trunk_left, 335, 30, 50}, 25, 169, 238);
            }
        }
        return frame;
    });
    NavScriptOcr ocr([&](const Rect& roi) -> std::vector<OcrHit> {
        const Point c = mapper.point("cast_button");
        if (roi.center() == c) {
            return {{"砍树", {c.x - 20, c.y + 40, 40, 14}, 0.98}};
        }
        return {};
    });
    std::vector<std::string> logs;
    TaskContext ctx{};
    ctx.mapper = &mapper;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.frames = &frames;
    ctx.ocr = &ocr;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    nav::AutoWoodcuttingConfig cfg{};
    cfg.hits_per_tree = 1;
    cfg.max_trees = 1;
    cfg.auto_eat = false;
    cfg.now_epoch_sec_override = 1796616000LL;
    EXPECT_TRUE(run_auto_woodcutting(ctx, cfg));
    EXPECT_EQ(guard.active_count(), 0);
    bool saw_skip = false;
    for (const auto& line : logs) {
        if (line.find("跳过该站") != std::string::npos) {
            saw_skip = true;
            break;
        }
    }
    EXPECT_TRUE(saw_skip);
}

PETIT_TEST(WoodLineMultiHitCalmCooldownAndForwardPickupStep) {
    // 多斧连砍（hits_per_tree=3）在挥斧冷却窗口画面静止时不应误报"未确认下一次挥斧窗口"；
    // 树木倒下后应自动前移一小步补拾取并正常结束。
    using namespace petit;
    NavMockTouch input;
    TouchGuard guard(input, capability_for_backend(BackendMode::Shizuku));
    NavFakeClock clock;
    CoordMapper mapper;
    // 抓帧时序：
    // 0: 巡走命中右侧站点 -> 停步
    // 1: 停步后复核（静止帧即可通过）
    // 2: 靠树步后复核
    // 3: 第1斧后帧（树干受击高亮）
    // 4: 第1斧冷却帧（与第3帧完全相同，测试静止冷却窗口不假失败）
    // 5: 第2斧后帧（树干受击高亮位移变化）
    // 6: 第2斧冷却帧（与第5帧完全相同）
    // 7: 第3斧后帧（树干倒下消失，受击高亮/变化明显）
    // 8+: 倒树后拾取与前移拾取帧（无树干）
    NavScriptFrames frames([&](int i) {
        Image frame(1280, 720, 3);
        frame.fill_bgr(55, 168, 72);
        const int road = 640 - (i >= 2 ? 32 : 0);
        const int trunk_left = road + 120;
        frame.fill_rect_bgr({road - 40, 0, 80, 720}, 43, 85, 132);
        frame.fill_rect_bgr({road - 4, 0, 8, 720}, 232, 232, 232);
        frame.fill_rect_bgr({road + 40, 380, 76, 80}, 123, 180, 220);
        const bool tree_standing = (i <= 6);
        if (tree_standing) {
            for (int x = trunk_left; x < trunk_left + 30; ++x) {
                const int shade = (x % 6 < 3) ? 0 : 12;
                frame.fill_rect_bgr({x, 250, 1, 170}, 56 + shade / 2, 92 + shade, 128 + shade);
            }
            if (i == 3 || i == 4) {
                frame.fill_rect_bgr({trunk_left, 335, 30, 50}, 25, 169, 238);
            } else if (i == 5 || i == 6) {
                frame.fill_rect_bgr({trunk_left, 305, 30, 60}, 20, 185, 245);
            }
        }
        return frame;
    });
    NavScriptOcr ocr([&](const Rect& roi) -> std::vector<OcrHit> {
        const Point c = mapper.point("cast_button");
        if (roi.center() == c) {
            return {{"砍树", {c.x - 20, c.y + 40, 40, 14}, 0.98}};
        }
        return {};
    });
    TaskContext ctx{};
    ctx.mapper = &mapper;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.frames = &frames;
    ctx.ocr = &ocr;

    nav::AutoWoodcuttingConfig cfg{};
    cfg.hits_per_tree = 3;
    cfg.max_trees = 1;
    cfg.auto_eat = false;
    cfg.now_epoch_sec_override = 1796616000LL;
    EXPECT_TRUE(run_auto_woodcutting(ctx, cfg));
    EXPECT_EQ(guard.active_count(), 0);
}

PETIT_TEST(WoodLineCornerOvershootOfftrackReacquireRecovers) {
    // 沿白线直走后在直角弯冲出草地（Lost，右侧存在横向白线延伸臂）：
    // 必须触发脱线重获/回线引导恢复上路并最终完成站点砍树，而不是提前失锁报错。
    using namespace petit;
    NavMockTouch input;
    TouchGuard guard(input, capability_for_backend(BackendMode::Shizuku));
    NavFakeClock clock;
    CoordMapper mapper;
    const Point feet{640, 428};
    NavScriptFrames frames([&](int i) {
        Image frame(1280, 720, 3);
        frame.fill_bgr(55, 168, 72);
        for (int k = 0; k < 4; ++k) {
            const int gy = (60 + k * 150 + i * 32) % 660;
            frame.fill_rect_bgr({180, gy, 34, 24}, 38, 128, 52);
        }
        if (i == 0) {
            // 起点正常直路
            frame.fill_rect_bgr({feet.x - 40, 0, 80, 720}, 43, 85, 132);
            frame.fill_rect_bgr({feet.x - 4, 0, 8, 720}, 232, 232, 232);
        } else if (i == 1) {
            // 拐弯冲出草地：脚下无白线，脚右上方 120px 处有一条宽横向白线延续臂（触发 offtrack_reacquire / guide_back）
            frame.fill_rect_bgr({feet.x + 95, feet.y - 165, 320, 76}, 43, 85, 132);
            frame.fill_rect_bgr({feet.x + 100, feet.y - 130, 310, 10}, 235, 235, 235);
        } else {
            // 恢复回线并命中右侧站点
            const int road = feet.x - (i >= 4 ? 32 : 0);
            frame.fill_rect_bgr({road - 40, 0, 80, 720}, 43, 85, 132);
            frame.fill_rect_bgr({road - 4, 0, 8, 720}, 232, 232, 232);
            frame.fill_rect_bgr({road + 40, 380, 76, 80}, 123, 180, 220);
            const int trunk_left = road + 120;
            for (int x = trunk_left; x < trunk_left + 30; ++x) {
                const int shade = (x % 6 < 3) ? 0 : 12;
                frame.fill_rect_bgr({x, 250, 1, 170}, 56 + shade / 2, 92 + shade, 128 + shade);
            }
            if (i >= 5) {
                frame.fill_rect_bgr({trunk_left, 335, 30, 50}, 25, 169, 238);
            }
        }
        return frame;
    });
    NavScriptOcr ocr([&](const Rect& roi) -> std::vector<OcrHit> {
        const Point c = mapper.point("cast_button");
        if (roi.center() == c) {
            return {{"砍树", {c.x - 20, c.y + 40, 40, 14}, 0.98}};
        }
        return {};
    });
    TaskContext ctx{};
    ctx.mapper = &mapper;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.frames = &frames;
    ctx.ocr = &ocr;

    nav::AutoWoodcuttingConfig cfg{};
    cfg.hits_per_tree = 1;
    cfg.max_trees = 1;
    cfg.auto_eat = false;
    cfg.now_epoch_sec_override = 1796616000LL;
    EXPECT_TRUE(run_auto_woodcutting(ctx, cfg));
    EXPECT_EQ(guard.active_count(), 0);
}

PETIT_TEST(WoodLinePreExistingPickupPillDoesNotMaskWhiffedChop) {
    // 挥斧前画面已存在「拾取」胶囊（如摇果掉落），若本次挥斧挥空（树干无受击反馈，仅背景轻微波动），
    // 绝不能被旧拾取胶囊误判为命中，必须返回 false 并报错"树干未响应"。
    using namespace petit;
    NavMockTouch input;
    TouchGuard guard(input, capability_for_backend(BackendMode::Shizuku));
    NavFakeClock clock;
    CoordMapper mapper;
    NavScriptFrames frames([&](int i) {
        Image frame(1280, 720, 3);
        frame.fill_bgr(55, 168, 72);
        const int road = 640 - (i >= 2 ? 32 : 0);
        const int trunk_left = road + 120;
        frame.fill_rect_bgr({road - 40, 0, 80, 720}, 43, 85, 132);
        frame.fill_rect_bgr({road - 4, 0, 8, 720}, 232, 232, 232);
        frame.fill_rect_bgr({road + 40, 380, 76, 80}, 123, 180, 220);
        for (int x = trunk_left; x < trunk_left + 30; ++x) {
            const int shade = (x % 6 < 3) ? 0 : 12;
            frame.fill_rect_bgr({x, 250, 1, 170}, 56 + shade / 2, 92 + shade, 128 + shade);
        }
        // 右侧拾取互动区放置深色胶囊（挥斧前后均存在），模拟摇树后尚未拾取的掉落物
        frame.fill_rect_bgr({880, 360, 132, 34}, 28, 30, 34);
        // 左侧草地背景波动确保 capture_settled(require_change=true) 通过，但右侧树干本身完全无受击高亮
        frame.fill_rect_bgr({395, 295, 22, 22}, i % 2 ? 99 : 60, 40, 160);
        return frame;
    });
    NavScriptOcr ocr([&](const Rect& roi) -> std::vector<OcrHit> {
        const Point c = mapper.point("cast_button");
        if (roi.center() == c) {
            return {{"砍树", {c.x - 20, c.y + 40, 40, 14}, 0.98}};
        }
        if (roi.x >= 800 && roi.y >= 300 && roi.y <= 450) {
            return {{"拾取", {roi.x + 10, roi.y + 6, 48, 20}, 0.96}};
        }
        return {};
    });
    std::vector<std::string> logs;
    TaskContext ctx{};
    ctx.mapper = &mapper;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.frames = &frames;
    ctx.ocr = &ocr;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    nav::AutoWoodcuttingConfig cfg{};
    cfg.hits_per_tree = 1;
    cfg.max_trees = 1;
    cfg.auto_eat = false;
    cfg.now_epoch_sec_override = 1796616000LL;
    EXPECT_FALSE(run_auto_woodcutting(ctx, cfg));
    EXPECT_EQ(guard.active_count(), 0);
    bool saw_whiff = false;
    for (const auto& line : logs) {
        if (line.find("树干未响应") != std::string::npos) {
            saw_whiff = true;
            break;
        }
    }
    EXPECT_TRUE(saw_whiff);
}

// NAV-02：跨账号 6/7 层防串岛（含 privileged_sync_tree manifest 筛选与未烘焙模板拒落盘）。
PETIT_TEST(BppNav02CrossAccountSixVsSevenLayerAndUnbakedTemplateGuard) {
    namespace bpp = nav::bpp;
    const bpp::MapKey key{2, 10000031};

    // (a) 异账号 10001 完整 7 层 vs 本账号 20002 移动端 6 层（缺 Farmland）：
    //     discover / finalize_synced_snapshot_manifests / load_synced_snapshot 均须命中 20002。
    {
        NavTempDir src_tmp("nav02_src");
        NavTempDir dst_tmp("nav02_dst");
        const fs::path src = src_tmp.path / "game_cache";
        const fs::path dest = dst_tmp.path / "snapshot";

        nav01_populate_cache_uid(src / "Navmesh" / "Uid_10001",
                                 src / "BlockTerrainInfo" / "Uid_10001",
                                 key, "navmesh_2_10000031_101.nav", {{416, 208}}, true);
        nav01_populate_cache_uid(src / "Navmesh" / "Uid_20002",
                                 src / "BlockTerrainInfo" / "Uid_20002",
                                 key, "navmesh_2_10000031_202.nav", {{416, 208}, {417, 208}}, false);

        const auto disc_20002 = bpp::discover_cache_snapshots(key, src, "", "20002");
        EXPECT_EQ(disc_20002.snapshots.size(), std::size_t{1});
        EXPECT_TRUE(disc_20002.used_relaxed_farmland);
        EXPECT_EQ(disc_20002.snapshots.front().uid, std::string("20002"));
        EXPECT_EQ(disc_20002.snapshots.front().layer_paths.size(), std::size_t{6});

        // 仅存在 10001/20002 时请求第三账号 30003：绝不串岛返回其他账号。
        const auto disc_missing = bpp::discover_cache_snapshots(key, src, "", "30003");
        EXPECT_TRUE(disc_missing.snapshots.empty());

        // 未指定 UID 且双账号共存时，sync_read_only_snapshot 拒绝含糊盲选。
        const auto ambig_sync = bpp::sync_read_only_snapshot(dest, key, src, "", "");
        EXPECT_FALSE(ambig_sync.ok());

        // 模拟 privileged_sync_tree 将双账号树同步到 dest 后按本号 20002 写 manifest：
        // 仅产出 20002 manifest，不把异账号 10001 7 层写入 manifest。
        nav01_populate_cache_uid(dest / "Navmesh" / "Uid_10001",
                                 dest / "BlockTerrainInfo" / "Uid_10001",
                                 key, "navmesh_2_10000031_101.nav", {{416, 208}}, true);
        nav01_populate_cache_uid(dest / "Navmesh" / "Uid_20002",
                                 dest / "BlockTerrainInfo" / "Uid_20002",
                                 key, "navmesh_2_10000031_202.nav", {{416, 208}, {417, 208}}, false);
        EXPECT_TRUE(bpp::finalize_synced_snapshot_manifests(dest, src, key, "20002", ""));
        EXPECT_TRUE(fs::is_regular_file(dest / "manifest_2_10000031_Uid_20002.txt"));
        EXPECT_FALSE(fs::is_regular_file(dest / "manifest_2_10000031_Uid_10001.txt"));

        // 即使删掉 20002 manifest 且写入 10001 manifest，load_synced_snapshot("20002")
        // 仍应通过本号 6 层目录枚举命中 20002，绝不被 10001 7 层淹没。
        fs::remove(dest / "manifest_2_10000031_Uid_20002.txt");
        nav01_write_manifest(dest, key, "10001",
                             "Navmesh/Uid_10001/navmesh_2_10000031_101.nav",
                             "BlockTerrainInfo/Uid_10001", true);
        const auto loaded_20002 = bpp::load_synced_snapshot(dest, key, "20002");
        EXPECT_TRUE(loaded_20002.ok());
        EXPECT_EQ(loaded_20002.value.uid, std::string("20002"));
        EXPECT_EQ(loaded_20002.value.layer_paths.size(), std::size_t{6});

        // 未指定 UID 且双账号均在 dest 中时，load_synced_snapshot 拒绝多账号歧义。
        nav01_write_manifest(dest, key, "20002",
                             "Navmesh/Uid_20002/navmesh_2_10000031_202.nav",
                             "BlockTerrainInfo/Uid_20002", false);
        const auto loaded_ambig = bpp::load_synced_snapshot(dest, key, "");
        EXPECT_FALSE(loaded_ambig.ok());
    }

    // (b) 同账号 (uid, MapKey) 下存在多个 .nav 文件：必须视为唯一岛屿来源，绝不误判冲突。
    {
        NavTempDir src_tmp("nav02_multi_nav");
        NavTempDir dst_tmp("nav02_multi_nav_dst");
        const fs::path src = src_tmp.path / "game_cache";
        const fs::path dest = dst_tmp.path / "snapshot";
        nav01_populate_cache_uid(src / "Navmesh" / "Uid_55555",
                                 src / "BlockTerrainInfo" / "Uid_55555",
                                 key, "navmesh_2_10000031_1.nav", {{416, 208}}, false);
        nav01_write_bytes(src / "Navmesh" / "Uid_55555" / "navmesh_2_10000031_2.nav",
                          nav01_make_nvdb(key.map_id));

        const auto synced = bpp::sync_read_only_snapshot(dest, key, src, "", "");
        EXPECT_TRUE(synced.ok());
        EXPECT_EQ(synced.value.uid, std::string("55555"));
        EXPECT_TRUE(bpp::finalize_synced_snapshot_manifests(dest, src, key, "", ""));
    }

    // (c) 纯 B 建图仅命中未烘焙矩形模板缓存时，必须显式拒绝落盘为正式地形。
    {
        NavTempDir tmp("nav02_unbaked_b_only");
        const fs::path src = tmp.path / "game_cache";
        std::vector<std::pair<std::int16_t, std::int16_t>> rect_beach;
        rect_beach.reserve(72 * 72);
        for (int gz = 180; gz < 252; ++gz) {
            for (int gx = 380; gx < 452; ++gx) {
                rect_beach.emplace_back(static_cast<std::int16_t>(gx), static_cast<std::int16_t>(gz));
            }
        }
        const bpp::MapKey tpl_key{2, 10000032};
        nav01_populate_cache_uid(src / "Navmesh" / "Uid_88888",
                                 src / "BlockTerrainInfo" / "Uid_88888",
                                 tpl_key, "navmesh_2_10000032_1.nav", rect_beach, false);

        NavMockTouch touch_be;
        petit::TouchGuard tg(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        NavFakeClock clk;
        petit::CoordMapper mapper(1280, 720);
        NavScriptFrames frames([](int) { return petit::Image(1280, 720, petit::PixelFormat::BGR24, 0); });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &tg;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        nav::IslandMapInitConfig icfg{};
        icfg.pi_root = tmp.path / "pi";
        icfg.terrain_source = "b_only";
        icfg.allow_game_cache_read = true;
        icfg.use_game_cache_terrain = true;
        icfg.game_cache_root = src;
        icfg.game_cache_scene = 2;
        icfg.game_cache_map_id = 10000031;
        EXPECT_FALSE(petit::run_island_map_init(ctx, icfg));
        EXPECT_TRUE(nav::list_cached_island_ids(icfg.pi_root).empty());

        // 混合模式视觉退化/失败降级走 write_terrain_only_fallback 时，同样必须拦截未烘焙矩形模板。
        nav::IslandMapInitConfig hybrid_cfg = icfg;
        hybrid_cfg.pi_root = tmp.path / "pi_hybrid_deg";
        hybrid_cfg.terrain_source = "auto";
        hybrid_cfg.sweep_mode = "fixed_grid";
        hybrid_cfg.grid_cols = 1;
        hybrid_cfg.grid_rows = 1;
        hybrid_cfg.assume_min_zoom = true;
        EXPECT_FALSE(petit::run_island_map_init(ctx, hybrid_cfg));
        EXPECT_TRUE(nav::list_cached_island_ids(hybrid_cfg.pi_root).empty());

        // 混合模式多瓦片拼接失败走 write_terrain_only_fallback 时，同样拒绝落盘未烘焙矩形模板。
        nav::IslandMapInitConfig hybrid_stitch_fail_cfg = hybrid_cfg;
        hybrid_stitch_fail_cfg.pi_root = tmp.path / "pi_hybrid_stitch_fail";
        hybrid_stitch_fail_cfg.grid_cols = 2;
        hybrid_stitch_fail_cfg.grid_rows = 1;
        EXPECT_FALSE(petit::run_island_map_init(ctx, hybrid_stitch_fail_cfg));
        EXPECT_TRUE(nav::list_cached_island_ids(hybrid_stitch_fail_cfg.pi_root).empty());
    }
}

// NAV-03：纯 B 建图与 save_terrain_only_island 绝不得覆盖已有视觉岛，且 terrain_only 禁止投影残留全景。
PETIT_TEST(BppNav03TerrainOnlyPreservesExistingVisualIslandAndBlocksProjection) {
    namespace bpp = nav::bpp;
    const bpp::MapKey key{2, 10000031};

    NavTempDir tmp("nav03_visual_guard");
    const fs::path pi_root = tmp.path / "pi";
    const fs::path src = tmp.path / "game_cache";
    nav01_populate_cache_uid(src / "Navmesh" / "Uid_77777",
                             src / "BlockTerrainInfo" / "Uid_77777",
                             key, "navmesh_2_10000031_77.nav", {{416, 208}, {417, 208}}, false);

    // 预置一个同 UID 的已有 A+B 视觉岛（含 pano_rect.png / objects.json / pano_meta.json）。
    const std::string visual_id = "visual_home_ab";
    const fs::path visual_dir = nav::island_dir_path(pi_root, visual_id).value;
    fs::create_directories(visual_dir);
    nav::IslandMeta vmeta{};
    vmeta.island_id = visual_id;
    vmeta.display_name = "Home";
    vmeta.grid_w = 208;
    vmeta.grid_h = 144;
    vmeta.tile_size_px = 16.0;
    vmeta.pano_w = 640;
    vmeta.pano_h = 480;
    vmeta.terrain_only = false;
    vmeta.bpp_used = true;
    vmeta.bpp_uid = "77777";
    vmeta.rebuild_tier = "a_plus_b";
    EXPECT_TRUE(nav::save_island_meta(visual_dir / "pano_meta.json", vmeta).ok());
    petit::Image dummy_pano(64, 64, petit::PixelFormat::BGR24, 0);
    dummy_pano.fill_bgr(40, 120, 60);
    EXPECT_TRUE(nav::save_png_file(visual_dir / "pano_rect.png", dummy_pano.view()).ok());
    nav::MapObject tree{};
    tree.id = "tree_1";
    tree.species = "fruit";
    tree.x = 10.0;
    tree.y = 10.0;
    EXPECT_TRUE(nav::save_map_objects(visual_dir / "objects.json", {tree}).ok());

    auto read_all_bytes = [](const fs::path& p) {
        std::ifstream ifs(p, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    };
    const std::string orig_meta_bytes = read_all_bytes(visual_dir / "pano_meta.json");
    const std::string orig_pano_bytes = read_all_bytes(visual_dir / "pano_rect.png");
    const std::string orig_objs_bytes = read_all_bytes(visual_dir / "objects.json");

    // (a) 直接调用 save_terrain_only_island 指向视觉岛目录：必须失败且原文件零篡改。
    auto fusion = bpp::build_fusion_from_game_cache(pi_root / "cache" / "bpp_snapshot", key, src, "", 32, "77777");
    EXPECT_TRUE(fusion.ok());
    const auto direct_overwrite = bpp::save_terrain_only_island(
        visual_dir, fusion.value, visual_id, "Home", "0123456789abcdef", "should_reject");
    EXPECT_FALSE(direct_overwrite.ok());
    EXPECT_EQ(read_all_bytes(visual_dir / "pano_meta.json"), orig_meta_bytes);
    EXPECT_EQ(read_all_bytes(visual_dir / "pano_rect.png"), orig_pano_bytes);
    EXPECT_EQ(read_all_bytes(visual_dir / "objects.json"), orig_objs_bytes);

    // (b) 显式 b_only 初始化（同 UID）：必须落盘独立纯 B 目录，已有视觉岛原封不动。
    NavMockTouch touch_be;
    petit::TouchGuard tg(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    NavFakeClock clk;
    petit::CoordMapper mapper(1280, 720);
    NavScriptFrames frames([](int) { return petit::Image(1280, 720, petit::PixelFormat::BGR24, 0); });
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &tg;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    nav::IslandMapInitConfig icfg{};
    icfg.pi_root = pi_root;
    icfg.terrain_source = "b_only";
    icfg.allow_game_cache_read = true;
    icfg.use_game_cache_terrain = true;
    icfg.game_cache_root = src;
    icfg.game_cache_scene = 2;
    icfg.game_cache_map_id = 10000031;
    icfg.fallback_island_name = "Home";
    EXPECT_TRUE(petit::run_island_map_init(ctx, icfg));

    EXPECT_EQ(read_all_bytes(visual_dir / "pano_meta.json"), orig_meta_bytes);
    EXPECT_EQ(read_all_bytes(visual_dir / "pano_rect.png"), orig_pano_bytes);
    EXPECT_EQ(read_all_bytes(visual_dir / "objects.json"), orig_objs_bytes);

    const auto ids = nav::list_cached_island_ids(pi_root);
    EXPECT_EQ(ids.size(), std::size_t{2});
    std::string pure_b_id;
    for (const auto& id : ids) {
        if (id != visual_id) pure_b_id = id;
    }
    EXPECT_FALSE(pure_b_id.empty());
    EXPECT_EQ(pure_b_id.find("77777"), std::string::npos); // 本地 ID 不直接泄露明文 UID
    const fs::path pure_b_dir = nav::island_dir_path(pi_root, pure_b_id).value;
    EXPECT_FALSE(fs::exists(pure_b_dir / "pano_rect.png"));
    EXPECT_FALSE(fs::exists(pure_b_dir / "objects.json"));
    auto b_meta = nav::load_island_meta(pure_b_dir / "pano_meta.json");
    EXPECT_TRUE(b_meta.ok());
    EXPECT_TRUE(b_meta.value.terrain_only);

    // 同纯 B 目录不允许被异账号覆写，允许同账号同 ID 刷新。
    auto other_fusion = fusion.value;
    other_fusion.snapshot.uid = "99999";
    EXPECT_FALSE(bpp::save_terrain_only_island(pure_b_dir, other_fusion, pure_b_id, "Home", "abc", "x").ok());
    EXPECT_TRUE(bpp::save_terrain_only_island(pure_b_dir, fusion.value, pure_b_id, "Home", "abc", "refresh").ok());

    // (c) terrain_only=true 即使磁盘残留非空 pano_bgr，project_map_hit_to_pano_px 亦须返回 nullopt。
    nav::IslandMeta t_meta = b_meta.value;
    t_meta.terrain_only = true;
    t_meta.use_spherical_unwarp = false;
    nav::PlayerArrowHit screen_hit{};
    screen_hit.foot_px = {32.0, 32.0};
    screen_hit.centroid_px = {32.0, 32.0};
    screen_hit.apex_px = {32.0, 20.0};
    const auto proj = nav::project_map_hit_to_pano_px(dummy_pano.view(), screen_hit, dummy_pano.view(), t_meta);
    EXPECT_FALSE(proj.has_value());
}

// NAV-05：重扫微漂保留用户框选、框架真失配/损坏元数据/缺旧全景拒清空，空配置岛屿仍允许自由重建。
PETIT_TEST(Nav05PreserveUserOverridesToleranceAndGuard) {
    NavTempDir tmp("nav05_ov");

    auto build_map_frame = []() {
        petit::Image img(320, 180, petit::PixelFormat::BGR24, 0);
        img.fill_bgr(242, 240, 238);
        draw_synthetic_tree(img, 120, 80, 30, true);
        draw_isosceles_triangle(img, 200.0, 90.0, 0.0, 16.0, 8.0, 8.0, 15, 128, 255);
        return img;
    };
    const petit::Image map_img = build_map_frame();

    NavFakeClock clk;
    NavMockTouch touch_be;
    petit::TouchGuard tg(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    NavScriptFrames frames([&](int) { return map_img; });
    NavScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (touch_be.phone_open && roi.x == 90 && roi.y == 140) {
            return {{"友呼", {180, 220, 60, 40}, 0.99}, {"地图", {252, 550, 60, 40}, 0.99}};
        }
        if (touch_be.map_open && roi.x >= 300 && roi.y <= 40) {
            return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
        }
        if (touch_be.map_open && roi.x < 300 && roi.y < 100) {
            return {{"TestIsle", {40, 24, 120, 30}, 0.99}};
        }
        return {};
    });
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &tg;
    ctx.ocr = &ocr;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    nav::IslandMapInitConfig icfg{};
    icfg.pi_root = tmp.path;
    icfg.grid_cols = 1;
    icfg.grid_rows = 1;
    icfg.tile_size_px = 32.0;
    icfg.use_game_cache_terrain = false;
    icfg.run_auto_calibration = false;
    icfg.preserve_overrides = true;
    EXPECT_TRUE(petit::run_island_map_init(ctx, icfg));

    const auto ids = nav::list_cached_island_ids(tmp.path);
    EXPECT_EQ(ids.size(), std::size_t{1});
    const std::string island_id = ids.front();
    const fs::path idir = nav::island_dir_path(tmp.path, island_id).value;

    // (a) 空配置岛屿（Init 首建默认写入空 user_overrides.json）即使网格改变也必须允许重建，不可被误拦！
    {
        auto m = nav::load_island_meta(idir / "pano_meta.json");
        EXPECT_TRUE(m.ok());
        m.value.grid_w += 5;
        EXPECT_TRUE(nav::save_island_meta(idir / "pano_meta.json", m.value).ok());
        EXPECT_TRUE(petit::run_island_map_init(ctx, icfg));
    }

    // 写入真实非空用户框选与排除规则。
    nav::UserMapOverrides user_ov{};
    user_ov.schema_version = 1;
    user_ov.revision = 9;
    user_ov.island_id = island_id;
    nav::MapZone z{};
    z.id = "zone_west";
    z.x = 1.0;
    z.y = 1.0;
    z.w = 4.0;
    z.h = 3.0;
    z.tasks = {"woodcutting"};
    user_ov.include_zones.push_back(z);
    user_ov.excluded_ids = {"tree_keep_excluded"};
    EXPECT_TRUE(nav::save_user_overrides(idir / "user_overrides.json", user_ov).ok());

    // (b) 重扫产生微小浮点/原点漂移（远大于 1e-6，如 tile_size_px +0.25、origin +1.0）：
    //     必须判定兼容并完整保留用户框选与 revision，绝不静默清空！
    {
        auto m = nav::load_island_meta(idir / "pano_meta.json");
        EXPECT_TRUE(m.ok());
        m.value.tile_size_px += 0.25;
        m.value.origin_px_x += 1.0;
        m.value.origin_px_y -= 0.75;
        EXPECT_TRUE(nav::save_island_meta(idir / "pano_meta.json", m.value).ok());

        EXPECT_TRUE(petit::run_island_map_init(ctx, icfg));
        auto ov_after = nav::load_user_overrides(idir / "user_overrides.json");
        EXPECT_TRUE(ov_after.ok());
        EXPECT_EQ(ov_after.value.revision, std::int64_t{9});
        EXPECT_EQ(ov_after.value.include_zones.size(), std::size_t{1});
        EXPECT_EQ(ov_after.value.excluded_ids.size(), std::size_t{1});
        EXPECT_EQ(ov_after.value.excluded_ids[0], std::string("tree_keep_excluded"));
    }

    // (c) 网格尺寸发生实质变化（框架真不兼容）且存在非空框选：
    //     preserve_overrides=true 必须拒绝覆盖并返回 false，用户框选完好保留！
    {
        auto m = nav::load_island_meta(idir / "pano_meta.json");
        EXPECT_TRUE(m.ok());
        const int orig_gw = m.value.grid_w;
        m.value.grid_w = orig_gw + 8;
        EXPECT_TRUE(nav::save_island_meta(idir / "pano_meta.json", m.value).ok());

        EXPECT_FALSE(petit::run_island_map_init(ctx, icfg));
        auto ov_after = nav::load_user_overrides(idir / "user_overrides.json");
        EXPECT_TRUE(ov_after.ok());
        EXPECT_EQ(ov_after.value.revision, std::int64_t{9});
        EXPECT_EQ(ov_after.value.include_zones.size(), std::size_t{1});

        // 恢复合法 pano_meta 供下一步测试。
        m.value.grid_w = orig_gw;
        EXPECT_TRUE(nav::save_island_meta(idir / "pano_meta.json", m.value).ok());
    }

    // (d) 旧 pano_meta.json 损坏不可读且存在非空框选：绝不得盲认兼容并覆写。
    {
        const fs::path meta_path = idir / "pano_meta.json";
        std::ifstream orig_in(meta_path, std::ios::binary);
        const std::string orig_meta((std::istreambuf_iterator<char>(orig_in)), std::istreambuf_iterator<char>());
        orig_in.close();
        {
            std::ofstream bad(meta_path, std::ios::binary | std::ios::trunc);
            bad << "{corrupted_json";
        }
        EXPECT_FALSE(petit::run_island_map_init(ctx, icfg));
        auto ov_after = nav::load_user_overrides(idir / "user_overrides.json");
        EXPECT_TRUE(ov_after.ok());
        EXPECT_EQ(ov_after.value.include_zones.size(), std::size_t{1});

        std::ofstream restore(meta_path, std::ios::binary | std::ios::trunc);
        restore << orig_meta;
    }

    // (e) 增量更新缺少旧 pano_rect.png 且存在非空框选：必须拒绝跳过配准盲覆！
    {
        fs::remove(idir / "pano_rect.png");
        nav::IslandMapUpdateConfig ucfg{};
        ucfg.pi_root = tmp.path;
        ucfg.island_id = island_id;
        ucfg.grid_cols = 1;
        ucfg.grid_rows = 1;
        ucfg.use_game_cache_terrain = false;
        EXPECT_FALSE(petit::run_island_map_update(ctx, ucfg));
        EXPECT_FALSE(fs::exists(idir / "pano_rect.png"));
        auto ov_after = nav::load_user_overrides(idir / "user_overrides.json");
        EXPECT_TRUE(ov_after.ok());
        EXPECT_EQ(ov_after.value.revision, std::int64_t{9});
        EXPECT_EQ(ov_after.value.include_zones.size(), std::size_t{1});
    }
}

// NAV-09：行走中 record_motion 推进 override_revision 后立即打断并重排（绝不砍已排除树），且误标写入带锁合并绝不覆盖用户编辑。
PETIT_TEST(Nav09WoodcuttingHotReloadDuringWalkInterruptsAndMergesFalsePositives) {
    NavTempDir tmp("nav09_hot_reload");
    const std::string island_id = "isle_nav09";
    const fs::path idir = nav::island_dir_path(tmp.path, island_id).value;
    fs::create_directories(idir);

    // 合成 20x12 可行走岛屿：玩家位于 (2.5, 6.5)，tree_a 在 (7.5, 6.5)，tree_b 在 (12.5, 6.5)。
    nav::GridData grid{};
    grid.width = 20;
    grid.height = 12;
    grid.tile_size_px = 32.0;
    grid.cells.assign(static_cast<std::size_t>(grid.width * grid.height),
                      static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
    nav::IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = "Nav09";
    meta.grid_w = grid.width;
    meta.grid_h = grid.height;
    meta.tile_size_px = 32.0;
    meta.pano_w = 640;
    meta.pano_h = 384;
    meta.use_spherical_unwarp = false;

    nav::CalibrationData calib{};
    calib.v_walk = 2.0;
    calib.arrow_foot_offset_px = 0.0;

    nav::MapObject tree_a{};
    tree_a.id = "tree_a";
    tree_a.species = "plain";
    tree_a.x = 7.5;
    tree_a.y = 6.5;
    tree_a.trunk_x = 7.5;
    tree_a.trunk_y = 6.5;
    tree_a.approach_x = 6.5;
    tree_a.approach_y = 6.5;

    nav::MapObject tree_b{};
    tree_b.id = "tree_b";
    tree_b.species = "plain";
    tree_b.x = 12.5;
    tree_b.y = 6.5;
    tree_b.trunk_x = 12.5;
    tree_b.trunk_y = 6.5;
    tree_b.approach_x = 11.5;
    tree_b.approach_y = 6.5;

    nav::UserMapOverrides init_ov{};
    init_ov.schema_version = 1;
    init_ov.revision = 1;
    init_ov.island_id = island_id;

    EXPECT_TRUE(nav::save_island_meta(idir / "pano_meta.json", meta).ok());
    EXPECT_TRUE(nav::save_grid_bin(idir / "grid.bin", grid, true).ok());
    EXPECT_TRUE(nav::save_calibration(idir / "calibration.json", calib).ok());
    EXPECT_TRUE(nav::save_map_objects(idir / "objects.json", {tree_a, tree_b}).ok());
    EXPECT_TRUE(nav::save_user_overrides(idir / "user_overrides.json", init_ov).ok());

    petit::Image pano_bg(640, 384, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < pano_bg.height(); ++y) {
        std::uint8_t* row = pano_bg.row(y);
        for (int x = 0; x < pano_bg.width(); ++x) {
            const double wave = 132.0 + 34.0 * std::sin(x * 0.047 + y * 0.031) +
                                26.0 * std::cos(x * 0.083 - y * 0.071);
            const int r = static_cast<int>(std::clamp(wave - 12.0, 35.0, 200.0));
            const int g = static_cast<int>(std::clamp(wave + 16.0, 50.0, 225.0));
            const int b = static_cast<int>(std::clamp(wave - 4.0, 40.0, 210.0));
            row[x * 3 + 0] = static_cast<std::uint8_t>(b);
            row[x * 3 + 1] = static_cast<std::uint8_t>(std::max(g, r + 12));
            row[x * 3 + 2] = static_cast<std::uint8_t>(r);
        }
    }
    EXPECT_TRUE(nav::save_png_file(idir / "pano_rect.png", pano_bg.view()).ok());
    petit::Image map_frame = pano_bg.clone();
    draw_isosceles_triangle(map_frame, 2.5 * 32.0, 6.5 * 32.0, 90.0, 16.0, 8.0, 8.0, 15, 128, 255);

    // (a) NavSession::record_motion 内部调用 poll_overrides() 推进版本后，
    //     单次 poll_overrides() 返回 false，必须按 planned_rev != nav.override_revision() 捕获 rev=2/3 并重排目标；
    //     同时验证 B3 白线砍树在无白线画面下绝不开地图、零斧头点击、不写旧岛屿进度。
    {
        NavFakeClock clk;
        NavMockTouch touch_be;
        petit::TouchGuard tg(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        const petit::Point cast_pt = mapper.point("cast_button");

        petit::Image alt_a(1280, 720, petit::PixelFormat::BGR24, 235);
        petit::Image alt_b(1280, 720, petit::PixelFormat::BGR24, 235);
        alt_b.fill_rect_bgr({540, 220, 200, 180}, 40, 140, 60);

        NavScriptFrames frames([&](int i) {
            if (touch_be.map_open) return map_frame;
            return (i % 2 == 0) ? alt_a : alt_b;
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &tg;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        nav::NavSession nav;
        nav::NavSessionOptions nopt{};
        nopt.pi_root = tmp.path;
        nopt.island_id = island_id;
        nopt.use_cached_map = true;
        EXPECT_TRUE(nav.try_attach(ctx, "woodcutting", nopt));

        std::set<std::string> completed_set;
        std::int64_t planned_rev = nav.override_revision();
        EXPECT_EQ(planned_rev, std::int64_t{1});
        auto filt = nav::filter_targets_with_overrides(
            nav.objects(), nav.overrides(), "woodcutting", completed_set, "all");
        EXPECT_EQ(filt.active_targets.size(), std::size_t{2});

        // 写入 rev=2 排除 tree_a 后由 record_motion 内部推进 override_revision：
        nav::UserMapOverrides ov2 = init_ov;
        ov2.revision = 2;
        ov2.excluded_ids = {"tree_a"};
        EXPECT_TRUE(nav::save_user_overrides(idir / "user_overrides.json", ov2).ok());

        nav::MotionCommand mcmd{};
        mcmd.dt_s = 0.2;
        mcmd.moving = true;
        mcmd.move_magnitude = 1.0;
        (void)nav.record_motion(alt_a, alt_b, mcmd);
        EXPECT_FALSE(nav.poll_overrides()); // record_motion 已吞掉单次布尔返回
        EXPECT_TRUE(planned_rev != nav.override_revision());
        EXPECT_EQ(nav.override_revision(), std::int64_t{2});
        planned_rev = nav.override_revision();
        filt = nav::filter_targets_with_overrides(
            nav.objects(), nav.overrides(), "woodcutting", completed_set, "all");
        EXPECT_EQ(filt.active_targets.size(), std::size_t{1});
        EXPECT_EQ(filt.active_targets[0].id, std::string("tree_b"));

        // 写入 rev=3 排除 tree_a + tree_b 后由 record_motion 推进，剩余目标清空：
        nav::UserMapOverrides ov3 = init_ov;
        ov3.revision = 3;
        ov3.excluded_ids = {"tree_a", "tree_b"};
        EXPECT_TRUE(nav::save_user_overrides(idir / "user_overrides.json", ov3).ok());
        (void)nav.record_motion(alt_b, alt_a, mcmd);
        EXPECT_FALSE(nav.poll_overrides());
        EXPECT_TRUE(planned_rev != nav.override_revision());
        EXPECT_EQ(nav.override_revision(), std::int64_t{3});
        filt = nav::filter_targets_with_overrides(
            nav.objects(), nav.overrides(), "woodcutting", completed_set, "all");
        EXPECT_TRUE(filt.active_targets.empty());

        // B3 白线砍树正交语义：无白线画面下绝不开地图、零斧头点击、不写旧岛屿进度。
        touch_be.ops.clear();
        touch_be.map_open = false;
        nav::AutoWoodcuttingConfig wcfg{};
        wcfg.pi_root = tmp.path;
        wcfg.island_id = island_id;
        wcfg.max_trees = 10;
        wcfg.hits_per_tree = 1;
        wcfg.auto_eat = false;
        wcfg.nav_timeout_per_tree_s = 12.0;
        wcfg.now_epoch_sec_override = 1796594400LL;
        EXPECT_FALSE(petit::run_auto_woodcutting(ctx, wcfg));
        EXPECT_FALSE(touch_be.map_open);

        int chop_clicks = 0;
        for (const auto& op : touch_be.ops) {
            if (op.kind == "click" &&
                std::abs(op.x1 - cast_pt.x) <= 6 && std::abs(op.y1 - cast_pt.y) <= 6) {
                ++chop_clicks;
            }
        }
        EXPECT_EQ(chop_clicks, 0);
        auto dp = nav::load_daily_progress(idir / "daily_progress.json", "2026-12-07");
        EXPECT_TRUE(!dp.ok() || dp.value.completed_ids.empty());
    }

    // (b) append_runtime_false_positive 合并保护：磁盘上已有用户新保存的 rev=5（含框选与排除），
    //     追加运行期误标不得覆盖用户字段，且 revision 严格递增为 6。
    {
        nav::UserMapOverrides user_saved = init_ov;
        user_saved.revision = 5;
        nav::MapZone ez{};
        ez.id = "user_exclude_zone";
        ez.x = 1.0;
        ez.y = 1.0;
        ez.w = 3.0;
        ez.h = 3.0;
        ez.tasks = {"woodcutting"};
        user_saved.exclude_zones.push_back(ez);
        user_saved.excluded_ids = {"user_tree_keep"};
        EXPECT_TRUE(nav::save_user_overrides(idir / "user_overrides.json", user_saved).ok());

        const auto merged = nav::append_runtime_false_positive(idir, island_id, "fp_tree_99");
        EXPECT_TRUE(merged.ok());
        EXPECT_EQ(merged.value.revision, std::int64_t{6});
        EXPECT_EQ(merged.value.exclude_zones.size(), std::size_t{1});
        EXPECT_EQ(merged.value.exclude_zones[0].id, std::string("user_exclude_zone"));
        EXPECT_EQ(merged.value.excluded_ids.size(), std::size_t{1});
        EXPECT_EQ(merged.value.excluded_ids[0], std::string("user_tree_keep"));
        EXPECT_EQ(merged.value.runtime_false_positives.size(), std::size_t{1});
        EXPECT_EQ(merged.value.runtime_false_positives[0], std::string("fp_tree_99"));

        // 幂等校验：重复追加同一误标 ID 不重复插入、不虚增 revision。
        const auto again = nav::append_runtime_false_positive(idir, island_id, "fp_tree_99");
        EXPECT_TRUE(again.ok());
        EXPECT_EQ(again.value.revision, std::int64_t{6});
        EXPECT_EQ(again.value.runtime_false_positives.size(), std::size_t{1});
    }
}

PETIT_TEST(WoodcuttingCustomStopStepsAndAutoJump) {
    const auto def = nav::AutoWoodcuttingConfig::from_json("{}");
    EXPECT_FALSE(def.custom_stop);
    EXPECT_FALSE(def.auto_jump);
    EXPECT_EQ(def.effective_max_steps(), 0);

    const auto cfg = nav::AutoWoodcuttingConfig::from_json(
        R"({"custom_stop":true,"custom_target_trees":15,"custom_max_duration_minutes":10,"custom_max_steps":45,"auto_jump":true})");
    EXPECT_TRUE(cfg.custom_stop);
    EXPECT_EQ(cfg.effective_max_trees(), 15);
    EXPECT_NEAR(cfg.effective_max_total_minutes(), 10.0, 1e-6);
    EXPECT_EQ(cfg.effective_max_steps(), 45);
    EXPECT_TRUE(cfg.auto_jump);

    // 验证自定义最长时长在 capture() 期间到期时返回 true（正常完成）而非 false（误报截图失败）。
    NavFakeClock clk;
    NavMockTouch touch_be;
    petit::TouchGuard tg(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::Image blank(1280, 720, petit::PixelFormat::BGR24, 128);
    NavScriptFrames frames([&](int) {
        clk.sleep_s(610.0); // 超过 custom_max_duration_minutes = 10 分钟
        return blank;
    });
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &tg;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    nav::AutoWoodcuttingConfig run_cfg = cfg;
    run_cfg.line_detector = "cv";
    run_cfg.auto_eat = false;
    EXPECT_TRUE(petit::run_auto_woodcutting(ctx, run_cfg));
}

PETIT_TEST(WoodcuttingNoTreeStepBudgetPr829) {
    // 1. 默认值与 JSON 兼容解析：默认 100 步；传入过小值时按上游规则夹紧至 >= 10 步。
    const auto def = nav::AutoWoodcuttingConfig::from_json("{}");
    EXPECT_EQ(def.max_steps_without_tree, 100);
    const auto custom = nav::AutoWoodcuttingConfig::from_json(R"({"max_steps_without_tree":25})");
    EXPECT_EQ(custom.max_steps_without_tree, 25);
    const auto clamped = nav::AutoWoodcuttingConfig::from_json(R"({"max_steps_without_tree":3})");
    EXPECT_EQ(clamped.max_steps_without_tree, 10);

    // 2. 连续 N 步无树触发保护停止（返回 false，且日志包含「连续 N 步没有砍到树」）。
    NavFakeClock clk;
    NavMockTouch touch_be;
    petit::TouchGuard tg(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    std::vector<std::string> logs;
    // 构造带垂直白线、单宽土路与逐帧平移草地纹理的直路画面，使每步都产生有效 VO 位移但不出现砍树点。
    NavScriptFrames frames([&](int idx) {
        petit::Image img(1280, 720, 3);
        img.fill_bgr(55, 168, 72);
        for (int k = 0; k < 5; ++k) {
            const int gy = (80 + k * 130 + idx * 28) % 660;
            img.fill_rect_bgr({220, gy, 36, 26}, 38, 128, 52);
            img.fill_rect_bgr({1020, gy, 36, 26}, 38, 128, 52);
        }
        img.fill_rect_bgr({600, 0, 80, 720}, 43, 85, 132);
        img.fill_rect_bgr({636, 0, 8, 720}, 232, 232, 232);
        return img;
    });
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &tg;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view msg) { logs.emplace_back(msg); };

    nav::AutoWoodcuttingConfig run_cfg{};
    run_cfg.line_detector = "cv";
    run_cfg.auto_eat = false;
    run_cfg.max_steps = 0;
    run_cfg.max_steps_without_tree = 4;
    EXPECT_FALSE(petit::run_auto_woodcutting(ctx, run_cfg));
    bool saw_no_tree_stop = false;
    for (const auto& line : logs) {
        if (line.find("连续 4 步没有砍到树") != std::string::npos) {
            saw_no_tree_stop = true;
            break;
        }
    }
    EXPECT_TRUE(saw_no_tree_stop);
}

PETIT_TEST(IslandCacheZlibHuffmanAndTruncatedStoredHardening) {
    auto make_bin_packet = [](const char magic[4],
                              std::uint16_t flags,
                              std::uint32_t w,
                              std::uint32_t h,
                              std::uint32_t extra_u32,
                              const std::vector<std::uint8_t>& payload) {
        std::vector<std::uint8_t> out;
        out.reserve(24u + payload.size());
        auto put16 = [&](std::uint16_t v) {
            out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
            out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
        };
        auto put32 = [&](std::uint32_t v) {
            out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
            out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
            out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
            out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
        };
        out.insert(out.end(), magic, magic + 4);
        put16(nav::kGridBinVersion);
        put16(flags);
        put32(w);
        put32(h);
        put32(extra_u32);
        put32(static_cast<std::uint32_t>(payload.size()));
        out.insert(out.end(), payload.begin(), payload.end());
        return out;
    };

    auto make_stored_zlib = [](const std::vector<std::uint8_t>& raw) {
        std::vector<std::uint8_t> z;
        z.push_back(0x78u);
        z.push_back(0x01u);
        z.push_back(0x01u); // BFINAL=1, BTYPE=00 (stored)
        const auto len = static_cast<std::uint16_t>(raw.size());
        const auto nlen = static_cast<std::uint16_t>(~len);
        z.push_back(static_cast<std::uint8_t>(len & 0xFFu));
        z.push_back(static_cast<std::uint8_t>((len >> 8) & 0xFFu));
        z.push_back(static_cast<std::uint8_t>(nlen & 0xFFu));
        z.push_back(static_cast<std::uint8_t>((nlen >> 8) & 0xFFu));
        z.insert(z.end(), raw.begin(), raw.end());
        std::uint32_t s1 = 1u;
        std::uint32_t s2 = 0u;
        for (std::uint8_t b : raw) {
            s1 = (s1 + b) % 65521u;
            s2 = (s2 + s1) % 65521u;
        }
        const std::uint32_t adler = (s2 << 16) | s1;
        z.push_back(static_cast<std::uint8_t>((adler >> 24) & 0xFFu));
        z.push_back(static_cast<std::uint8_t>((adler >> 16) & 0xFFu));
        z.push_back(static_cast<std::uint8_t>((adler >> 8) & 0xFFu));
        z.push_back(static_cast<std::uint8_t>(adler & 0xFFu));
        return z;
    };

    const float tile_px = 32.0f;
    std::uint32_t tile_bits = 0u;
    std::memcpy(&tile_bits, &tile_px, sizeof(tile_bits));

    // 1. 标准 Fixed Huffman DEFLATE (BTYPE=01) 解压：grid.bin / elevation.bin / soft_cost.bin。
    const std::vector<std::uint8_t> huff_grid_payload = {
        0x78, 0xda, 0x63, 0x60, 0x64, 0x62, 0x66, 0x61, 0x65, 0x63, 0x67,
        0x00, 0x02, 0x46, 0x20, 0x00, 0x00, 0x01, 0x4e, 0x00, 0x21,
    };
    EXPECT_EQ(static_cast<int>((huff_grid_payload[2] >> 1) & 0x03u), 1);
    const auto huff_grid_pkt = make_bin_packet("PMGD", nav::kGridBinFlagZlib, 4, 4, tile_bits, huff_grid_payload);
    const auto dec_grid = nav::decode_grid_bin(huff_grid_pkt.data(), huff_grid_pkt.size());
    EXPECT_TRUE(dec_grid.ok());
    const std::vector<std::uint8_t> expected_grid = {
        0, 1, 2, 3, 4, 5, 6, 7, 0, 0, 0, 0, 1, 1, 1, 1,
    };
    EXPECT_EQ(dec_grid.value.cells, expected_grid);

    const std::vector<std::uint8_t> huff_elev_payload = {
        0x78, 0xda, 0x63, 0x60, 0x64, 0x62, 0x06, 0x22, 0x06, 0x26, 0x20,
        0x60, 0x66, 0x66, 0x64, 0x00, 0x00, 0x00, 0xed, 0x00, 0x1c,
    };
    const auto huff_elev_pkt = make_bin_packet("PMEL", nav::kGridBinFlagZlib, 4, 4, 0u, huff_elev_payload);
    const auto dec_elev = nav::decode_grid_elevation_bin(huff_elev_pkt.data(), huff_elev_pkt.size(), 4, 4);
    EXPECT_TRUE(dec_elev.ok());
    const std::vector<std::uint8_t> expected_elev = {
        0, 1, 2, 3, 1, 2, 3, 0, 2, 2, 2, 2, 3, 3, 1, 0,
    };
    EXPECT_EQ(dec_elev.value, expected_elev);

    const std::vector<std::uint8_t> huff_sc_payload = {
        0x78, 0xda, 0x63, 0x60, 0x00, 0x81, 0x03, 0xf6, 0x0c, 0x0c, 0x02, 0x0e,
        0x0c, 0x0c, 0x05, 0x0e, 0x0c, 0x24, 0xf2, 0x01, 0xf1, 0xbc, 0x07, 0xfd,
    };
    const auto huff_sc_pkt = make_bin_packet("PMSC", nav::kGridBinFlagZlib, 4, 4, 0u, huff_sc_payload);
    const auto dec_sc = nav::decode_grid_soft_cost_bin(huff_sc_pkt.data(), huff_sc_pkt.size(), 4, 4);
    EXPECT_TRUE(dec_sc.ok());
    EXPECT_EQ(dec_sc.value.size(), std::size_t{16});
    EXPECT_NEAR(dec_sc.value[0], 0.0f, 1e-6);
    EXPECT_NEAR(dec_sc.value[1], 1.5f, 1e-6);
    EXPECT_NEAR(dec_sc.value[2], 2.25f, 1e-6);
    EXPECT_NEAR(dec_sc.value[3], 3.75f, 1e-6);
    EXPECT_NEAR(dec_sc.value[15], 3.75f, 1e-6);

    // 2. 标准 Dynamic Huffman DEFLATE (BTYPE=10) 16x16 grid.bin 解压。
    const std::vector<std::uint8_t> dyn_huff_payload = {
        0x78, 0xda, 0x1d, 0x8f, 0xc7, 0x01, 0xc0, 0x30, 0x0c, 0x02, 0x11, 0x6d, 0xff, 0x91, 0x83, 0xf3,
        0x52, 0xb1, 0x38, 0x30, 0xdd, 0x83, 0xe5, 0x63, 0x4a, 0xf0, 0x2a, 0x01, 0x6b, 0x42, 0xc9, 0x70,
        0x0b, 0xd1, 0xd0, 0x8e, 0x8a, 0x5d, 0xf0, 0xa8, 0xb0, 0x01, 0xa2, 0x9d, 0x92, 0xa6, 0xa5, 0x6c,
        0x75, 0x69, 0x34, 0xe5, 0x58, 0xec, 0xee, 0x6f, 0xa8, 0x43, 0x1e, 0x03, 0x15, 0xb5, 0x39, 0x9e,
        0xc5, 0x46, 0x22, 0x48, 0x5a, 0xaf, 0x62, 0xba, 0x1e, 0xf9, 0x14, 0xde, 0xfb, 0xf5, 0xf4, 0xd8,
        0xd3, 0x67, 0xcc, 0x05, 0xcb, 0x30, 0xfe, 0xbb, 0x85, 0x4a, 0xa2, 0xd8, 0xa3, 0x6e, 0x37, 0x77,
        0xe1, 0xfc, 0x12, 0x66, 0x74, 0x6d, 0x5a, 0x35, 0xee, 0x7d, 0xc4, 0x59, 0xba, 0x8d, 0x42, 0x53,
        0xf3, 0x51, 0xe7, 0xb7, 0x2d, 0xae, 0xcf, 0x7f, 0xba, 0x17, 0xe1, 0x03, 0x7e, 0x08, 0x03, 0x00,
    };
    EXPECT_EQ(static_cast<int>((dyn_huff_payload[2] >> 1) & 0x03u), 2);
    std::vector<std::uint8_t> expected_dyn(256u, 0u);
    std::uint32_t lcg = 1337u;
    for (std::size_t i = 0; i < expected_dyn.size(); ++i) {
        lcg = (lcg * 1103515245u + 12345u) & 0x7FFFFFFFu;
        expected_dyn[i] = static_cast<std::uint8_t>((lcg >> 16) % 7u);
    }
    const auto dyn_pkt = make_bin_packet("PMGD", nav::kGridBinFlagZlib, 16, 16, tile_bits, dyn_huff_payload);
    const auto dec_dyn = nav::decode_grid_bin(dyn_pkt.data(), dyn_pkt.size());
    EXPECT_TRUE(dec_dyn.ok());
    EXPECT_EQ(dec_dyn.value.cells, expected_dyn);

    // 3. 短载荷合法 stored zlib（仅 4 字节但头声明 4x4=16/64 字节）：必须强校验失败，绝不堆越界读。
    const auto short_stored = make_stored_zlib({1, 2, 3, 4});
    const auto short_grid_pkt = make_bin_packet("PMGD", nav::kGridBinFlagZlib, 4, 4, tile_bits, short_stored);
    const auto short_elev_pkt = make_bin_packet("PMEL", nav::kGridBinFlagZlib, 4, 4, 0u, short_stored);
    const auto short_sc_pkt = make_bin_packet("PMSC", nav::kGridBinFlagZlib, 4, 4, 0u, short_stored);
    EXPECT_FALSE(nav::decode_grid_bin(short_grid_pkt.data(), short_grid_pkt.size()).ok());
    EXPECT_FALSE(nav::decode_grid_elevation_bin(short_elev_pkt.data(), short_elev_pkt.size(), 4, 4).ok());
    EXPECT_FALSE(nav::decode_grid_soft_cost_bin(short_sc_pkt.data(), short_sc_pkt.size(), 4, 4).ok());

    // 4. 短载荷合法 Huffman zlib（仅 4 字节但头声明 4x4=16/64 字节）：同样必须拒绝。
    const std::vector<std::uint8_t> short_huff = {
        0x78, 0xda, 0x63, 0x64, 0x62, 0x66, 0x01, 0x00, 0x00, 0x18, 0x00, 0x0b,
    };
    const auto short_huff_grid = make_bin_packet("PMGD", nav::kGridBinFlagZlib, 4, 4, tile_bits, short_huff);
    const auto short_huff_elev = make_bin_packet("PMEL", nav::kGridBinFlagZlib, 4, 4, 0u, short_huff);
    const auto short_huff_sc = make_bin_packet("PMSC", nav::kGridBinFlagZlib, 4, 4, 0u, short_huff);
    EXPECT_FALSE(nav::decode_grid_bin(short_huff_grid.data(), short_huff_grid.size()).ok());
    EXPECT_FALSE(nav::decode_grid_elevation_bin(short_huff_elev.data(), short_huff_elev.size(), 4, 4).ok());
    EXPECT_FALSE(nav::decode_grid_soft_cost_bin(short_huff_sc.data(), short_huff_sc.size(), 4, 4).ok());

    // 5. 截断的 stored zlib（半块/缺失 Adler-32）与超长 stored zlib（20 字节 > 期望 16 字节）均须拒绝。
    auto trunc_stored = make_stored_zlib(expected_grid);
    trunc_stored.resize(trunc_stored.size() - 6u);
    const auto trunc_grid_pkt = make_bin_packet("PMGD", nav::kGridBinFlagZlib, 4, 4, tile_bits, trunc_stored);
    const auto trunc_sc_pkt = make_bin_packet("PMSC", nav::kGridBinFlagZlib, 4, 4, 0u, trunc_stored);
    EXPECT_FALSE(nav::decode_grid_bin(trunc_grid_pkt.data(), trunc_grid_pkt.size()).ok());
    EXPECT_FALSE(nav::decode_grid_soft_cost_bin(trunc_sc_pkt.data(), trunc_sc_pkt.size(), 4, 4).ok());

    const auto over_stored = make_stored_zlib(std::vector<std::uint8_t>(20u, 1u));
    const auto over_grid_pkt = make_bin_packet("PMGD", nav::kGridBinFlagZlib, 4, 4, tile_bits, over_stored);
    const auto over_elev_pkt = make_bin_packet("PMEL", nav::kGridBinFlagZlib, 4, 4, 0u, over_stored);
    EXPECT_FALSE(nav::decode_grid_bin(over_grid_pkt.data(), over_grid_pkt.size()).ok());
    EXPECT_FALSE(nav::decode_grid_elevation_bin(over_elev_pkt.data(), over_elev_pkt.size(), 4, 4).ok());
}
