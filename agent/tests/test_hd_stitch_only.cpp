#include "test_framework.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/text/sha256.hpp"
#include "petit/common/vision/uid_mask.hpp"
#include "petit/hd_stitch_only.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/png_loader.hpp"

#ifdef PETIT_HD_STITCH_STANDALONE_STUBS
#include "petit/nav/nav_session.hpp"

namespace petit {
bool TaskContext::should_stop() const { return is_stopping ? is_stopping() : false; }
void TaskContext::emit_log(std::string_view msg) const {
    if (log) log(msg);
}
} // namespace petit

namespace petit::nav {
bool open_mobile_map(TaskContext&, double, std::string*, MapOpenFailure*) { return false; }
bool close_mobile_map(TaskContext&, double) { return true; }
bool ensure_max_map_zoom(TaskContext&, double) { return false; }
bool set_mobile_region_load_grid(TaskContext&, bool) { return false; }
void swipe_controlled_no_inertia(TaskContext&, int, int, int, int, int, int, double, int,
                                 const std::function<bool()>&) {}
void sleep_interruptible(TaskContext& ctx, double seconds) {
    if (ctx.clock && seconds > 0.0) ctx.clock->sleep_s(seconds);
}
std::filesystem::path resolve_pi_root(const TaskContext&, const std::filesystem::path& explicit_root) {
    return explicit_root;
}
} // namespace petit::nav
#endif

namespace {

namespace fs = std::filesystem;
namespace nav = petit::nav;

struct ScopedTempDir {
    fs::path path;
    explicit ScopedTempDir(const std::string& tag) {
        static std::atomic<std::uint64_t> g_seq{1};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto seq = g_seq.fetch_add(1, std::memory_order_relaxed);
        path = fs::temp_directory_path() /
               ("petit_hd_stitch_test_" + tag + "_" + std::to_string(stamp) + "_" + std::to_string(seq));
        fs::create_directories(path);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

class FakeClock final : public petit::IClock {
public:
    double now = 100.0;
    double now_s() const override { return now; }
    void sleep_s(double seconds) override { now += std::max(0.0, seconds); }
};

std::string read_file_bytes(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

// 构造高纹理合成岛屿世界画布（含非周期彩色地标、海岸线、森林块与南端栈桥，确保任意重叠帧高置信配准）。
petit::Image make_textured_island_world(int w, int h) {
    petit::Image world(w, h, petit::PixelFormat::BGR24, 0);
    // 深蓝外海底色
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = world.row(y);
        for (int x = 0; x < w; ++x) {
            const double wave = std::sin(x * 0.031 + y * 0.019) * 10.0 + std::cos(x * 0.073 - y * 0.041) * 7.0;
            row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(165.0 + wave, 110.0, 210.0));
            row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(112.0 + wave * 0.8, 70.0, 155.0));
            row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(48.0 + wave * 0.5, 25.0, 80.0));
        }
    }

    // 中央岛屿椭圆陆地 + 多频独特纹理 + 南侧突出栈桥
    const double cx = w * 0.5;
    const double cy = h * 0.46;
    const double rx = w * 0.36;
    const double ry = h * 0.34;
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = world.row(y);
        for (int x = 0; x < w; ++x) {
            const double nx = (static_cast<double>(x) - cx) / rx;
            const double ny = (static_cast<double>(y) - cy) / ry;
            const bool on_island = (nx * nx + ny * ny) <= 1.0;
            const bool on_pier =
                (std::abs(x - static_cast<int>(cx)) <= 24) && (y >= static_cast<int>(cy + ry * 0.78)) &&
                (y <= static_cast<int>(h * 0.93));
            if (on_pier) {
                const int plank = ((y / 9) % 2) * 18;
                row[x * 3 + 0] = static_cast<std::uint8_t>(72 + plank);
                row[x * 3 + 1] = static_cast<std::uint8_t>(118 + plank);
                row[x * 3 + 2] = static_cast<std::uint8_t>(168 + plank);
            } else if (on_island) {
                const double t1 = std::sin(x * 0.047 + y * 0.013) * 28.0;
                const double t2 = std::cos(x * 0.023 - y * 0.059) * 24.0;
                const double t3 = std::sin((x + y) * 0.11) * 12.0;
                const int b = static_cast<int>(std::clamp(74.0 + t1 * 0.4 + t3, 30.0, 210.0));
                const int g = static_cast<int>(std::clamp(158.0 + t2 * 0.8 + t3, 70.0, 235.0));
                const int r = static_cast<int>(std::clamp(96.0 + t1 * 0.9 - t2 * 0.4, 35.0, 225.0));
                row[x * 3 + 0] = static_cast<std::uint8_t>(b);
                row[x * 3 + 1] = static_cast<std::uint8_t>(g);
                row[x * 3 + 2] = static_cast<std::uint8_t>(r);
            }
        }
    }

    // 确定性伪随机独特彩色房屋/地标方块，彻底消除平移周期歧义。
    std::uint32_t rng = 0x13579BDFu;
    auto next_u32 = [&]() {
        rng ^= (rng << 13);
        rng ^= (rng >> 17);
        rng ^= (rng << 5);
        return rng;
    };
    for (int i = 0; i < 180; ++i) {
        const int bw = 18 + static_cast<int>(next_u32() % 44u);
        const int bh = 18 + static_cast<int>(next_u32() % 40u);
        const int bx = 40 + static_cast<int>(next_u32() % static_cast<std::uint32_t>(std::max(1, w - 80 - bw)));
        const int by = 40 + static_cast<int>(next_u32() % static_cast<std::uint32_t>(std::max(1, h - 80 - bh)));
        const std::uint8_t b = static_cast<std::uint8_t>(40u + (next_u32() % 190u));
        const std::uint8_t g = static_cast<std::uint8_t>(40u + (next_u32() % 190u));
        const std::uint8_t r = static_cast<std::uint8_t>(40u + (next_u32() % 190u));
        world.fill_rect_bgr(petit::Rect{bx, by, bw, bh}, b, g, r);
    }
    return world;
}

// 在模拟帧中涂上醒目高亮假 UID 像素（右下角常驻 UID + 手机标题栏 UID），用于校验强制双区遮罩。
void paint_synthetic_dual_uid_markers(petit::Image& frame) {
    const petit::Rect corner = petit::common::compute_uid_mask_rect(frame.width(), frame.height());
    const petit::Rect phone = petit::common::compute_phone_uid_mask_rect(frame.width(), frame.height());
    frame.fill_rect_bgr(corner, 240, 245, 250);
    frame.fill_rect_bgr(phone, 250, 240, 245);
}

void assert_rect_rgb_zeroed(const petit::Image& img, const petit::Rect& r) {
    const int ch = img.channels();
    EXPECT_TRUE(ch >= 3);
    const int x0 = std::clamp(r.x, 0, img.width());
    const int y0 = std::clamp(r.y, 0, img.height());
    const int x1 = std::clamp(r.x + r.w, x0, img.width());
    const int y1 = std::clamp(r.y + r.h, y0, img.height());
    EXPECT_TRUE(x1 > x0 && y1 > y0);
    for (int y = y0; y < y1; ++y) {
        const std::uint8_t* row = img.row(y);
        for (int x = x0; x < x1; ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            EXPECT_EQ(static_cast<int>(p[0]), 0);
            EXPECT_EQ(static_cast<int>(p[1]), 0);
            EXPECT_EQ(static_cast<int>(p[2]), 0);
        }
    }
}

class VirtualMapFrameSource final : public petit::IFrameSource {
public:
    petit::Image world;
    int view_w = 1280;
    int view_h = 720;
    int cam_x = 0;
    int cam_y = 0;
    bool paint_uid = true;

    VirtualMapFrameSource(petit::Image w, int vw, int vh)
        : world(std::move(w)), view_w(vw), view_h(vh) {
        cam_x = std::max(0, (world.width() - view_w) / 2);
        cam_y = std::max(0, (world.height() - view_h) / 2);
    }

    void pan_view(int dx, int dy) {
        const int max_x = std::max(0, world.width() - view_w);
        const int max_y = std::max(0, world.height() - view_h);
        cam_x = std::clamp(cam_x + dx, 0, max_x);
        cam_y = std::clamp(cam_y + dy, 0, max_y);
    }

    petit::Result<petit::Image> capture() override {
        petit::Image frame = world.crop(petit::Rect{cam_x, cam_y, view_w, view_h});
        if (paint_uid) {
            paint_synthetic_dual_uid_markers(frame);
        }
        return petit::Result<petit::Image>::success(std::move(frame));
    }
};

PETIT_TEST(HdStitchConfigAndSafetyValidation) {
    const nav::HdStitchConfig def = nav::HdStitchConfig::from_json("{}");
    EXPECT_TRUE(def.mode == nav::HdStitchMode::HdDrag);
    EXPECT_FALSE(def.share_quality_telemetry);
    EXPECT_TRUE(def.enable_staggered_return);
    EXPECT_TRUE(def.enable_south_edge_supplement);
    EXPECT_TRUE(def.require_16_by_9);

    const nav::HdStitchConfig parsed = nav::HdStitchConfig::from_json(
        R"({"mode":"planar_grid","max_cols":99,"overlap_ratio":0.10,"share_quality_telemetry":true})");
    EXPECT_TRUE(parsed.mode == nav::HdStitchMode::PlanarGrid);
    EXPECT_EQ(parsed.max_cols, 24);
    EXPECT_NEAR(parsed.overlap_ratio, 0.35, 1e-6);
    EXPECT_TRUE(parsed.share_quality_telemetry);

    // 16:9 画幅严格校验
    EXPECT_TRUE(nav::is_valid_hd_stitch_aspect_16_9(1280, 720));
    EXPECT_TRUE(nav::is_valid_hd_stitch_aspect_16_9(1920, 1080));
    EXPECT_TRUE(nav::is_valid_hd_stitch_aspect_16_9(1600, 900));
    EXPECT_FALSE(nav::is_valid_hd_stitch_aspect_16_9(1920, 1200));
    EXPECT_FALSE(nav::is_valid_hd_stitch_aspect_16_9(1280, 800));
    EXPECT_FALSE(nav::is_valid_hd_stitch_aspect_16_9(2400, 1080));
    EXPECT_FALSE(nav::is_valid_hd_stitch_aspect_16_9(160, 90));

    // stitch_id 防路径穿越校验
    EXPECT_TRUE(nav::is_safe_stitch_id("20260412-102030-deadbeef"));
    EXPECT_FALSE(nav::is_safe_stitch_id(""));
    EXPECT_FALSE(nav::is_safe_stitch_id(".."));
    EXPECT_FALSE(nav::is_safe_stitch_id("../escape"));
    EXPECT_FALSE(nav::is_safe_stitch_id("a/b"));
    EXPECT_FALSE(nav::is_safe_stitch_id("a\\b"));
    EXPECT_FALSE(nav::is_safe_stitch_id(".hidden"));
    EXPECT_FALSE(nav::is_safe_stitch_id("bad:id"));

    const std::string gen_id = nav::make_hd_stitch_id(1776000000000LL, 0xCAFEBABEull);
    EXPECT_TRUE(nav::is_safe_stitch_id(gen_id));
    EXPECT_EQ(gen_id.size(), std::size_t{24});

    // 错列折返与南缘补采步距计算
    const nav::HdSweepStepGeometry geom =
        nav::compute_hd_sweep_step_geometry(nav::HdSweepPlanParams{1126, 500, 0.42, true, true});
    EXPECT_TRUE(geom.step_x_px >= 100);
    EXPECT_TRUE(geom.step_y_px >= 80);
    EXPECT_TRUE(geom.stagger_offset_x_px > 0 && geom.stagger_offset_x_px < geom.step_x_px);
    EXPECT_TRUE(geom.south_supplement_step_x_px > 0 && geom.south_supplement_step_x_px < geom.step_x_px);
}

PETIT_TEST(HdStitchDirectTilesMaskDualUidAndPreserveTerrainCache) {
    ScopedTempDir tmp("direct");
    const fs::path pi_root = tmp.path;

    // 预置既有岛屿地形导航缓存哨兵文件，断言仅拼图绝不修改。
    const fs::path terrain_dir = pi_root / "cache" / "islands" / "existing_island_01";
    fs::create_directories(terrain_dir);
    const std::string sentinel_meta = R"({"island_id":"existing_island_01","grid_w":208,"grid_h":144})";
    const std::string sentinel_grid = "PMGD_SENTINEL_DO_NOT_TOUCH";
    {
        std::ofstream(terrain_dir / "meta.json", std::ios::binary) << sentinel_meta;
        std::ofstream(terrain_dir / "grid.bin", std::ios::binary) << sentinel_grid;
    }

    // 2x2 重叠高纹理瓦片 + 1 张南缘补采瓦片，且每张均带双 UID 高亮标记。
    const petit::Image world = make_textured_island_world(1800, 1180);
    constexpr int kFw = 1280;
    constexpr int kFh = 720;
    constexpr int kDx = 360;
    constexpr int kDy = 240;

    std::vector<nav::StitchTileInput> main_tiles;
    for (int r = 0; r < 2; ++r) {
        for (int c = 0; c < 2; ++c) {
            const int ox = c * kDx + (r == 1 ? 60 : 0); // 第 1 行错列 60px
            const int oy = r * kDy;
            nav::StitchTileInput t{};
            t.bgr = world.crop(petit::Rect{ox, oy, kFw, kFh});
            paint_synthetic_dual_uid_markers(t.bgr);
            t.grid_row = r;
            t.grid_col = c;
            t.has_measured_pos = true;
            t.measured_x_px = static_cast<double>(ox);
            t.measured_y_px = static_cast<double>(oy);
            main_tiles.push_back(std::move(t));
        }
    }
    std::vector<nav::StitchTileInput> south_sup;
    {
        nav::StitchTileInput st{};
        st.bgr = world.crop(petit::Rect{180, kDy + 140, kFw, kFh});
        paint_synthetic_dual_uid_markers(st.bgr);
        st.grid_row = 2;
        st.grid_col = 0;
        st.has_measured_pos = true;
        st.measured_x_px = 180.0;
        st.measured_y_px = static_cast<double>(kDy + 140);
        south_sup.push_back(std::move(st));
    }

    nav::HdStitchConfig cfg{};
    cfg.mode = nav::HdStitchMode::HdDrag;
    cfg.enable_south_edge_supplement = true;
    cfg.require_16_by_9 = true;
    cfg.apply_safe_crop = true;
    cfg.max_median_residual_px = 8.0;

    const nav::HdStitchResult res = nav::stitch_and_save_hd_tiles(
        main_tiles, south_sup, pi_root, cfg, "20260412-120000-a1b2c3d4", 1776000000000LL);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.stitch_id, std::string("20260412-120000-a1b2c3d4"));
    EXPECT_TRUE(fs::is_regular_file(res.image_path));
    EXPECT_TRUE(fs::is_regular_file(res.manifest_path));
    EXPECT_TRUE(res.width > 1000 && res.height > 600);
    EXPECT_EQ(res.south_supplement_tiles, 1);

    // 校验地形导航缓存 100% 未被改动。
    EXPECT_EQ(read_file_bytes(terrain_dir / "meta.json"), sentinel_meta);
    EXPECT_EQ(read_file_bytes(terrain_dir / "grid.bin"), sentinel_grid);

    // 校验落盘 PNG 的 SHA-256、双 UID 强遮罩与透明像素 RGB 清零不变量。
    const std::string png_bytes = read_file_bytes(res.image_path);
    const std::string actual_sha = petit::common::sha256_hex_lower(png_bytes);
    EXPECT_EQ(actual_sha, res.sha256);

    auto decoded = petit::load_png_file(res.image_path);
    EXPECT_TRUE(decoded.ok());
    EXPECT_EQ(decoded.value.width(), res.width);
    EXPECT_EQ(decoded.value.height(), res.height);
    assert_rect_rgb_zeroed(decoded.value, petit::common::compute_uid_mask_rect(res.width, res.height));
    assert_rect_rgb_zeroed(decoded.value, petit::common::compute_phone_uid_mask_rect(res.width, res.height));

    if (decoded.value.channels() == 4) {
        std::int64_t zero_alpha = 0;
        for (int y = 0; y < decoded.value.height(); ++y) {
            const std::uint8_t* row = decoded.value.row(y);
            for (int x = 0; x < decoded.value.width(); ++x) {
                const std::uint8_t* p = row + static_cast<std::size_t>(x) * 4u;
                if (p[3] == 0) {
                    ++zero_alpha;
                    EXPECT_EQ(static_cast<int>(p[0]), 0);
                    EXPECT_EQ(static_cast<int>(p[1]), 0);
                    EXPECT_EQ(static_cast<int>(p[2]), 0);
                }
            }
        }
        EXPECT_EQ(zero_alpha, res.transparent_pixels);
    }

    // 校验 manifest.json 字段完整且零明文 UID。
    const std::string manifest_raw = read_file_bytes(res.manifest_path);
    auto m_res = petit::parse_json(manifest_raw);
    EXPECT_TRUE(m_res.ok());
    EXPECT_TRUE(m_res.value.is_object());
    EXPECT_EQ(m_res.value.find("stitch_id")->as_string(), res.stitch_id);
    EXPECT_EQ(m_res.value.find("mode")->as_string(), std::string("hd_drag"));
    EXPECT_EQ(m_res.value.find("sha256")->as_string(), actual_sha);
    EXPECT_TRUE(m_res.value.find("dual_uid_masked")->as_bool(false));
    EXPECT_EQ(m_res.value.find("width")->as_int(0), res.width);
    EXPECT_EQ(m_res.value.find("height")->as_int(0), res.height);
    EXPECT_TRUE(m_res.value.find("border") != nullptr);
    EXPECT_TRUE(m_res.value.find("cropped_border") != nullptr);
}

PETIT_TEST(HdStitchEndToEndSweepAndTelemetryPrivacy) {
    ScopedTempDir tmp("e2e");
    const fs::path pi_root = tmp.path;
    VirtualMapFrameSource frames(make_textured_island_world(1760, 1080), 1280, 720);
    FakeClock clock;

    std::vector<std::string> logs;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.clock = &clock;
    ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

    int open_count = 0;
    int close_count = 0;
    nav::HdStitchRuntimeHooks hooks{};
    hooks.open_map = [&](petit::TaskContext&) {
        ++open_count;
        return true;
    };
    hooks.close_map = [&](petit::TaskContext&) {
        ++close_count;
        return true;
    };
    hooks.ensure_max_zoom = [&](petit::TaskContext&) { return true; };
    hooks.set_region_load_grid = [&](petit::TaskContext&, bool) { return true; };
    hooks.swipe_no_inertia = [&](petit::TaskContext&, int x0, int y0, int x1, int y1, int) {
        // 手指从 (x0, y0) 拖向 (x1, y1)，视口向相反方向移动 (x0 - x1, y0 - y1)。
        frames.pan_view(x0 - x1, y0 - y1);
    };
    hooks.sleep_s = [&](petit::TaskContext& c, double s) {
        if (c.clock) c.clock->sleep_s(s);
    };
    hooks.resolve_pi_root = [&](const petit::TaskContext&, const fs::path&) { return pi_root; };

    // 1. 默认遥测开关关闭：成功成图、正确开闭地图，且零 task_summary 指标发射。
    nav::HdStitchConfig cfg{};
    cfg.pi_root = pi_root;
    cfg.max_cols = 5;
    cfg.max_rows = 4;
    cfg.max_median_residual_px = 12.0;
    cfg.share_quality_telemetry = false;

    const nav::HdStitchResult res = nav::run_hd_stitch_only_detailed(ctx, cfg, &hooks);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(open_count, 1);
    EXPECT_EQ(close_count, 1);
    EXPECT_TRUE(res.tile_count >= 4);
    EXPECT_TRUE(fs::is_regular_file(res.image_path));
    EXPECT_TRUE(fs::is_regular_file(res.manifest_path));
    for (const auto& line : logs) {
        EXPECT_TRUE(line.find("task_summary") == std::string::npos);
    }

    // 2. 显式开启 share_quality_telemetry：仅发射 1 条受限摘要，绝不含路径或 SHA-256。
    logs.clear();
    cfg.share_quality_telemetry = true;
    const nav::HdStitchResult res2 = nav::run_hd_stitch_only_detailed(ctx, cfg, &hooks);
    EXPECT_TRUE(res2.ok);
    int summary_hits = 0;
    for (const auto& line : logs) {
        if (line.find("task_summary") != std::string::npos) {
            ++summary_hits;
            EXPECT_TRUE(line.find(res2.sha256) == std::string::npos);
            EXPECT_TRUE(line.find(pi_root.string()) == std::string::npos);
            EXPECT_TRUE(line.find("PetitIslandHdStitch") != std::string::npos);
        }
    }
    EXPECT_EQ(summary_hits, 1);
}

PETIT_TEST(HdStitchRejectsNon16By9WithoutPublishing) {
    ScopedTempDir tmp("aspect");
    const fs::path pi_root = tmp.path;
    VirtualMapFrameSource frames(make_textured_island_world(1600, 1000), 1280, 800); // 16:10 非 16:9
    FakeClock clock;

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.clock = &clock;

    int close_count = 0;
    nav::HdStitchRuntimeHooks hooks{};
    hooks.open_map = [&](petit::TaskContext&) { return true; };
    hooks.close_map = [&](petit::TaskContext&) {
        ++close_count;
        return true;
    };
    hooks.ensure_max_zoom = [&](petit::TaskContext&) { return true; };
    hooks.resolve_pi_root = [&](const petit::TaskContext&, const fs::path&) { return pi_root; };

    nav::HdStitchConfig cfg{};
    cfg.require_16_by_9 = true;
    const nav::HdStitchResult res = nav::run_hd_stitch_only_detailed(ctx, cfg, &hooks);
    EXPECT_FALSE(res.ok);
    EXPECT_EQ(res.stage, std::string("aspect_check"));
    EXPECT_EQ(close_count, 1); // RAII 守卫确保失败路径也关闭大地图
    EXPECT_FALSE(fs::exists(nav::hd_stitches_root_dir(pi_root)));
}

} // namespace

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
        }
    }
    std::cout << "[test_hd_stitch_only] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
