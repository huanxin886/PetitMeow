#include "test_framework.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/bpp_map_rebuild.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/terrain_zones.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"

namespace fs = std::filesystem;
namespace nav = petit::nav;
namespace bpp = petit::nav::bpp;

namespace {

struct TzTempDir {
    fs::path path;
    explicit TzTempDir(const std::string& tag) {
        static std::uint64_t seq = 1;
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("petit_tz_" + tag + "_" + std::to_string(stamp) + "_" + std::to_string(seq++));
        fs::create_directories(path);
    }
    ~TzTempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

struct DummyClock : petit::IClock {
    double now = 1.0;
    double now_s() const override { return now; }
    void sleep_s(double s) override { now += s; }
};

struct DummyTouch : petit::ITouchBackend {
    bool touch_down(int, int, int, int = 1) override { return true; }
    bool touch_move(int, int, int, int = 1) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int, int, int = 0, int = 1) override { return true; }
    bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
};

struct DummyFrames : petit::IFrameSource {
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::failure("dummy");
    }
};

void put_le16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
}

void put_le32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu));
}

void put_i32(std::vector<std::uint8_t>& out, std::int32_t v) {
    std::uint32_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    put_le32(out, u);
}

void put_f32(std::vector<std::uint8_t>& out, float v) {
    std::uint32_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    put_le32(out, u);
}

std::vector<std::uint8_t> make_btid(
    int scene,
    int map_id,
    const std::vector<std::pair<std::int16_t, std::int16_t>>& cells) {
    std::vector<std::uint8_t> out;
    out.insert(out.end(), {'B', 'T', 'I', 'D'});
    put_le32(out, 2);
    put_le32(out, static_cast<std::uint32_t>(scene));
    put_le32(out, static_cast<std::uint32_t>(map_id));
    put_le32(out, 0);
    put_le32(out, 1);
    for (int i = 0; i < 20; ++i) out.push_back(0);
    put_le32(out, static_cast<std::uint32_t>(cells.size()));
    for (const auto& [gx, gz] : cells) {
        put_le16(out, static_cast<std::uint16_t>(gx));
        put_le16(out, static_cast<std::uint16_t>(gz));
    }
    return out;
}

std::vector<std::uint8_t> make_nvdb_rect(int map_id,
                                         float x0,
                                         float x1,
                                         float z0,
                                         float z1,
                                         float y) {
    const std::array<std::array<float, 3>, 4> verts = {{
        {x0, y, z0},
        {x1, y, z0},
        {x1, y, z1},
        {x0, y, z1},
    }};
    const std::array<std::array<std::uint16_t, 3>, 2> polys = {{{0, 1, 2}, {0, 2, 3}}};

    std::vector<std::uint8_t> tile;
    tile.insert(tile.end(), {'V', 'A', 'N', 'D'});
    put_i32(tile, 16);
    for (int i = 0; i < 12; ++i) tile.push_back(0);
    put_i32(tile, static_cast<std::int32_t>(polys.size()));
    put_i32(tile, static_cast<std::int32_t>(verts.size()));
    for (int i = 28; i < 72; ++i) tile.push_back(0);
    for (const auto& v : verts) {
        put_f32(tile, v[0]);
        put_f32(tile, v[1]);
        put_f32(tile, v[2]);
    }
    for (const auto& p : polys) {
        const std::size_t start = tile.size();
        for (std::uint16_t idx : p) put_le16(tile, idx);
        tile.resize(start + 24, 0);
        put_le16(tile, 1);
        tile.resize(start + 27, 0);
        tile.push_back(0);
        tile.push_back(static_cast<std::uint8_t>(p.size()));
        tile.resize(start + 32, 0);
    }

    std::vector<std::uint8_t> surface_tiles;
    put_le32(surface_tiles, 1);
    put_le32(surface_tiles, static_cast<std::uint32_t>(tile.size()));
    surface_tiles.insert(surface_tiles.end(), tile.begin(), tile.end());
    for (int i = 0; i < 16; ++i) surface_tiles.push_back(0);

    const std::string name = "NavmeshSurface_0";
    std::vector<std::uint8_t> surface;
    put_le32(surface, 4u + static_cast<std::uint32_t>(name.size()) +
                          static_cast<std::uint32_t>(surface_tiles.size()));
    put_le32(surface, static_cast<std::uint32_t>(name.size()));
    surface.insert(surface.end(), name.begin(), name.end());
    surface.insert(surface.end(), surface_tiles.begin(), surface_tiles.end());

    std::vector<std::uint8_t> out;
    out.insert(out.end(), {'N', 'V', 'D', 'B'});
    put_le32(out, static_cast<std::uint32_t>(map_id));
    put_le32(out, 0x12345678u);
    put_le32(out, 0x9ABCDEF0u);
    put_le32(out, 1);
    out.insert(out.end(), surface.begin(), surface.end());
    return out;
}

void write_bytes(const fs::path& p, const std::vector<std::uint8_t>& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary);
    ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

void write_text(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary);
    ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
}

bpp::NavGrid make_empty_nav(int w, int h) {
    bpp::NavGrid nav{};
    nav.width = w;
    nav.height = h;
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    nav.heights.assign(n, std::numeric_limits<float>::quiet_NaN());
    nav.flags.assign(n, 0u);
    nav.coverage.assign(n, 0.0f);
    return nav;
}

bpp::LayerMasks make_empty_layers(int w, int h, bool has_sea_catching) {
    bpp::LayerMasks layers{};
    for (std::size_t i = 0; i < bpp::kLayerCount; ++i) {
        layers.masks[i] = bpp::LayerMask::filled(w, h, false);
        layers.present[i] = true;
    }
    layers.present[static_cast<std::size_t>(bpp::Layer::SeaCatchingArea)] = has_sea_catching;
    return layers;
}

void set_nav_rect(bpp::NavGrid& nav, int x0, int y0, int x1, int y1, float y, float cov = 1.0f) {
    for (int r = y0; r <= y1; ++r) {
        for (int c = x0; c <= x1; ++c) {
            if (c < 0 || r < 0 || c >= nav.width || r >= nav.height) continue;
            const std::size_t idx =
                static_cast<std::size_t>(r) * static_cast<std::size_t>(nav.width) +
                static_cast<std::size_t>(c);
            nav.heights[idx] = y;
            nav.coverage[idx] = cov;
            nav.flags[idx] = 1u;
        }
    }
}

void set_layer_rect(bpp::LayerMask& m, int x0, int y0, int x1, int y1, bool v = true) {
    for (int r = y0; r <= y1; ++r) {
        for (int c = x0; c <= x1; ++c) {
            m.set(c, r, v);
        }
    }
}

} // namespace

// 1) PMTZ v1 压缩与非压缩编解码 round-trip 与损坏头/尺寸失配拒绝
PETIT_TEST(TerrainZonesPmtzRoundTripAndValidation) {
    nav::TerrainZonesData src{};
    src.width = 40;
    src.height = 30;
    src.grid_gx_min = 304;
    src.grid_gz_min = 96;
    const std::size_t n = static_cast<std::size_t>(src.width * src.height);
    src.bits.assign(n, nav::TerrainZoneBits::DeepSeaExt);
    src.nav_y_mm.assign(n, nav::kNavYMissingMm);

    src.bits[src.index(10, 12)] =
        nav::TerrainZoneBits::TrueShoal | nav::TerrainZoneBits::NavWalkable;
    src.nav_y_mm[src.index(10, 12)] = -385;
    src.bits[src.index(15, 14)] =
        nav::TerrainZoneBits::Beach | nav::TerrainZoneBits::NavWalkable;
    src.nav_y_mm[src.index(15, 14)] = 20;
    src.bits[src.index(20, 15)] =
        nav::TerrainZoneBits::Grass | nav::TerrainZoneBits::NavWalkable;
    src.nav_y_mm[src.index(20, 15)] = 1210;

    for (bool compress : {false, true}) {
        auto enc = nav::encode_terrain_zones_bin(src, compress);
        EXPECT_TRUE(enc.ok());
        EXPECT_TRUE(enc.value.size() >= 24u);
        EXPECT_EQ(std::memcmp(enc.value.data(), "PMTZ", 4), 0);

        auto dec = nav::decode_terrain_zones_bin(enc.value.data(), enc.value.size(), 40, 30);
        EXPECT_TRUE(dec.ok());
        EXPECT_EQ(dec.value.width, 40);
        EXPECT_EQ(dec.value.height, 30);
        EXPECT_EQ(dec.value.grid_gx_min, 304);
        EXPECT_EQ(dec.value.grid_gz_min, 96);
        EXPECT_EQ(dec.value.bits, src.bits);
        EXPECT_EQ(dec.value.nav_y_mm, src.nav_y_mm);
        EXPECT_TRUE(dec.value.is_true_shoal(10, 12));
        EXPECT_NEAR(dec.value.nav_y_m(10, 12), -0.385f, 1e-4f);
        EXPECT_FALSE(dec.value.has_nav_y(0, 0));

        // 尺寸不匹配必须拒绝
        auto bad_dim = nav::decode_terrain_zones_bin(enc.value.data(), enc.value.size(), 41, 30);
        EXPECT_FALSE(bad_dim.ok());

        // 篡改 magic 必须拒绝
        auto corrupted = enc.value;
        corrupted[0] = 'X';
        EXPECT_FALSE(nav::decode_terrain_zones_bin(corrupted.data(), corrupted.size()).ok());
    }

    TzTempDir tmp("pmtz_io");
    const fs::path fpath = tmp.path / "terrain_zones.bin";
    EXPECT_TRUE(nav::save_terrain_zones_bin(fpath, src, true).ok());
    auto loaded = nav::load_terrain_zones_bin(fpath, 40, 30);
    EXPECT_TRUE(loaded.ok());
    EXPECT_EQ(loaded.value.grid_gx_min, 304);
    EXPECT_EQ(loaded.value.grid_gz_min, 96);
    EXPECT_EQ(loaded.value.bits, src.bits);
}

// 2) 主路径（有 SeaCatchingArea）：大浅滩 + 凹湾小浅滩全留，海浪边薄浅滩（r<=2.83）与未烘焙小方点全拦且绝不回退
PETIT_TEST(TrueShoalPrimaryPathFiltersWaveStripsAndUnbakedBlocks) {
    constexpr int kW = 90;
    constexpr int kH = 70;
    bpp::NavGrid nav_grid = make_empty_nav(kW, kH);
    bpp::LayerMasks layers = make_empty_layers(kW, kH, /*has_sea_catching=*/true);

    // 岛屿干沙滩基座（y=18..50, x=20..65）
    set_nav_rect(nav_grid, 20, 18, 65, 50, 0.15f, 1.0f);
    set_layer_rect(layers.masks[static_cast<std::size_t>(bpp::Layer::Beach)], 20, 18, 65, 50);

    // 真浅滩 A：大浅滩（20x12 = 240 格，r_max = 6.0，全覆盖 W_nav）
    set_nav_rect(nav_grid, 24, 51, 43, 62, -0.35f, 1.0f);
    set_layer_rect(layers.masks[static_cast<std::size_t>(bpp::Layer::SeaCatchingArea)], 24, 51, 43, 62);

    // 真浅滩 B：凹湾小浅滩（9x8 = 72 格 >= 64，r_max = 4.0 >= 3.2，全覆盖 W_nav）
    set_nav_rect(nav_grid, 52, 51, 60, 58, -0.32f, 1.0f);
    set_layer_rect(layers.masks[static_cast<std::size_t>(bpp::Layer::SeaCatchingArea)], 52, 51, 60, 58);

    // 薄海浪边 C：长 40 × 宽 4 = 160 格（面积 >= 64，但 r_max = 2.0 <= 2.83，必须剔除！）
    set_nav_rect(nav_grid, 22, 14, 61, 17, -0.30f, 1.0f);
    set_layer_rect(layers.masks[static_cast<std::size_t>(bpp::Layer::SeaCatchingArea)], 22, 14, 61, 17);

    // 未烘焙小方点 D：7x7 = 49 格 < 64，必须剔除
    set_nav_rect(nav_grid, 66, 22, 72, 28, -0.35f, 1.0f);
    set_layer_rect(layers.masks[static_cast<std::size_t>(bpp::Layer::SeaCatchingArea)], 66, 22, 72, 28);

    // 未烘焙低覆盖块 E：10x10 = 100 格，但仅 20% 有 Navmesh（< 50%），必须剔除
    set_layer_rect(layers.masks[static_cast<std::size_t>(bpp::Layer::SeaCatchingArea)], 66, 35, 75, 44);
    set_nav_rect(nav_grid, 66, 35, 75, 36, -0.35f, 1.0f);

    const nav::ShoalExtractionResult res = nav::extract_true_shoals(nav_grid, layers);
    EXPECT_FALSE(res.used_fallback_geometry);
    EXPECT_EQ(res.regions.size(), std::size_t{2});
    EXPECT_TRUE(res.is_true_shoal(32, 56));  // 大浅滩 A
    EXPECT_TRUE(res.is_true_shoal(56, 54));  // 凹湾小浅滩 B
    EXPECT_FALSE(res.is_true_shoal(40, 15)); // 薄海浪边 C 被剔
    EXPECT_FALSE(res.is_true_shoal(69, 25)); // 小方点 D 被剔
    EXPECT_FALSE(res.is_true_shoal(70, 40)); // 低覆盖块 E 被剔

    // 纯未烘焙模板（有 SeaCatchingArea 层但 14 个小方点全部不达标）：应返回 0 片真浅滩，绝不误回退降级路径
    bpp::LayerMasks unbaked = make_empty_layers(kW, kH, /*has_sea_catching=*/true);
    for (int i = 0; i < 14; ++i) {
        const int x0 = 5 + (i % 7) * 11;
        const int y0 = 5 + (i / 7) * 12;
        set_layer_rect(unbaked.masks[static_cast<std::size_t>(bpp::Layer::SeaCatchingArea)],
                       x0, y0, x0 + 6, y0 + 6); // 7x7 = 49 < 64
    }
    const nav::ShoalExtractionResult unbaked_res = nav::extract_true_shoals(nav_grid, unbaked);
    EXPECT_FALSE(unbaked_res.used_fallback_geometry);
    EXPECT_TRUE(unbaked_res.regions.empty());
}

// 3) 降级几何路径（缺 SeaCatchingArea 但有 Navmesh）：半径 R=3 开运算 + 2 格条件膨胀截交，真浅滩全留、薄海浪边全剔
PETIT_TEST(TrueShoalFallbackGeometryPathOpensThinWaveStrips) {
    constexpr int kW = 90;
    constexpr int kH = 70;
    bpp::NavGrid nav_grid = make_empty_nav(kW, kH);
    bpp::LayerMasks layers = make_empty_layers(kW, kH, /*has_sea_catching=*/false);

    // 干沙滩（y = 0.15m，不进入 y < -0.22m 浅水集）
    set_nav_rect(nav_grid, 20, 18, 65, 48, 0.15f, 1.0f);
    set_layer_rect(layers.masks[static_cast<std::size_t>(bpp::Layer::Beach)], 20, 18, 65, 48);

    // 大真浅滩（18x12 = 216 格，y = -0.38m，r_max = 6.0 >= 3.3）
    set_nav_rect(nav_grid, 22, 49, 39, 60, -0.38f, 1.0f);

    // 凹湾小真浅滩（10x8 = 80 格，y = -0.34m，r_max = 4.0 >= 3.3）
    set_nav_rect(nav_grid, 50, 49, 59, 56, -0.34f, 1.0f);

    // 薄海浪边 1：宽 4 × 长 42（r_max = 2.0 <= 2.83）
    set_nav_rect(nav_grid, 20, 14, 61, 17, -0.35f, 1.0f);

    // 薄海浪边 2：宽 5 × 长 30（r_max = 3.0，开运算 R=3 完全腐蚀剔除）
    set_nav_rect(nav_grid, 15, 18, 19, 47, -0.35f, 1.0f);

    const nav::ShoalExtractionResult res = nav::extract_true_shoals(nav_grid, layers);
    EXPECT_TRUE(res.used_fallback_geometry);
    EXPECT_EQ(res.regions.size(), std::size_t{2});
    EXPECT_TRUE(res.is_true_shoal(30, 54));  // 大真浅滩
    EXPECT_TRUE(res.is_true_shoal(54, 52));  // 凹湾真浅滩
    // 条件膨胀截交须恢复贴沙滩边界格（y=49），确保无缝进出干沙滩
    EXPECT_TRUE(res.is_true_shoal(30, 49));
    EXPECT_FALSE(res.is_true_shoal(40, 15)); // 宽 4 薄海浪边全剔
    EXPECT_FALSE(res.is_true_shoal(17, 32)); // 宽 5 薄海浪边全剔
}

// 4) 单侧外海内缩（陆地/沙滩侧零内缩）与 y_min 运行期动态裁剪
PETIT_TEST(SingleSidedDeepSeaInsetAndDynamicYMinClipping) {
    constexpr int kW = 48;
    constexpr int kH = 44;
    bpp::NavGrid nav_grid = make_empty_nav(kW, kH);
    bpp::LayerMasks layers = make_empty_layers(kW, kH, /*has_sea_catching=*/true);

    // 北侧干沙滩（y=10..18, x=12..35）
    set_nav_rect(nav_grid, 12, 10, 35, 18, 0.10f, 1.0f);
    set_layer_rect(layers.masks[static_cast<std::size_t>(bpp::Layer::Beach)], 12, 10, 35, 18);

    // 真浅滩从北到南渐深（x=14..31）：
    //   y=19..24: -0.30m（浅带，紧贴干沙滩 y=18）
    //   y=25..27: -0.52m（中深带，默认 -0.58m 可涉水，收紧到 -0.45m 时被裁）
    //   y=28..29: -0.65m（超深带，默认 -0.58m 被裁，放宽到 -0.70m 时解锁）
    //   y>=30: 无 Navmesh，属四边连通外海 D_sea
    set_nav_rect(nav_grid, 14, 19, 31, 24, -0.30f, 1.0f);
    set_nav_rect(nav_grid, 14, 25, 31, 27, -0.52f, 1.0f);
    set_nav_rect(nav_grid, 14, 28, 31, 29, -0.65f, 1.0f);
    set_layer_rect(layers.masks[static_cast<std::size_t>(bpp::Layer::SeaCatchingArea)], 14, 19, 31, 29);

    bpp::CacheFusion fusion{};
    fusion.grid.width = kW;
    fusion.grid.height = kH;
    fusion.nav = nav_grid;
    fusion.layers = layers;
    const nav::TerrainZonesData zones = nav::build_terrain_zones_from_fusion(fusion);
    EXPECT_FALSE(zones.empty());

    // 默认阈值：shoal_nav_y_min = -0.58f, deep_sea_inset = 2.0f
    // y=28..29 (-0.65m) 退出 W_nav 并入 D_sea -> 距 D_sea 仅 1 格的 y=27 必须被单侧内缩排除；
    // y=26 距 D_sea 为 2.0 格保留；紧贴干沙滩的 y=19 必须保持零内缩！
    nav::ShoalExtractConfig cfg_default{};
    const auto r_def = nav::extract_true_shoals(zones, cfg_default);
    EXPECT_EQ(r_def.regions.size(), std::size_t{1});
    EXPECT_TRUE(r_def.is_safe_wade(22, 19));  // 紧贴干沙滩：零内缩
    EXPECT_TRUE(r_def.is_safe_wade(22, 26));  // 距 D_sea(y=28) 正好 2.0 格：安全
    EXPECT_FALSE(r_def.is_safe_wade(22, 27)); // 距 D_sea(y=28) 仅 1.0 格：内缩剔除
    EXPECT_FALSE(r_def.is_safe_wade(22, 28)); // y=-0.65m < -0.58m：剔除

    // 动态收紧 shoal_nav_y_min = -0.45f -> y=25..27 (-0.52m) 并入 D_sea，内缩线同步北移：
    // y=24 距新 D_sea(y=25) 仅 1.0 格被剔，y=23 距 2.0 格安全，y=19 紧贴沙滩仍零内缩。
    nav::ShoalExtractConfig cfg_shallow{};
    cfg_shallow.shoal_nav_y_min = -0.45f;
    const auto r_shallow = nav::extract_true_shoals(zones, cfg_shallow);
    EXPECT_EQ(r_shallow.regions.size(), std::size_t{1});
    EXPECT_TRUE(r_shallow.is_safe_wade(22, 19));
    EXPECT_TRUE(r_shallow.is_safe_wade(22, 23));
    EXPECT_FALSE(r_shallow.is_safe_wade(22, 24));
    EXPECT_FALSE(r_shallow.is_safe_wade(22, 25));

    // 动态放宽 shoal_nav_y_min = -0.70f -> y=28..29 (-0.65m) 解锁为 W_nav，D_sea 退至 y=30，
    // y=28 距 D_sea(y=30) 为 2.0 格变为安全可涉水！
    nav::ShoalExtractConfig cfg_deep{};
    cfg_deep.shoal_nav_y_min = -0.70f;
    const auto r_deep = nav::extract_true_shoals(zones, cfg_deep);
    EXPECT_EQ(r_deep.regions.size(), std::size_t{1});
    EXPECT_TRUE(r_deep.is_safe_wade(22, 28));
    EXPECT_FALSE(r_deep.is_safe_wade(22, 29)); // 距 y=30 仅 1.0 格仍受内缩保护
}

// 5) 208x192 动态扩图热回退精确对齐 + 宽/高、原点偏移与跨岛 navmesh 错位严格拒绝 + NavSession 挂载
PETIT_TEST(Expanded208x192HotFallbackAlignmentAndMismatchRejection) {
    TzTempDir tmp("fallback_208x192");
    const fs::path pi_root = tmp.path;
    const fs::path snap_root = pi_root / "cache" / "bpp_snapshot";
    const std::string uid = "999001";
    const int scene = 2;
    const int map_id = 10000041;
    const std::string nav_file = "navmesh_2_10000041_1.nav";

    // 构造超出默认 208x144 (gz in [128, 272)) 的 208x192 扩图缓存（gz_min=112, gz_max=304）
    const fs::path nav_path = snap_root / "Navmesh" / ("Uid_" + uid) / nav_file;
    const fs::path btid_dir = snap_root / "BlockTerrainInfo" / ("Uid_" + uid);

    // 令 Navmesh 覆盖世界坐标对应 gx in [370..430], gz in [115..290]（超出默认 128..272 触发扩图至 208x192）
    // world_x = (gx - 416) * 0.6, world_z = (gz - 208) * 0.6
    write_bytes(nav_path, make_nvdb_rect(map_id, -27.6f, 8.4f, -55.8f, 49.2f, -0.35f));

    std::vector<std::pair<std::int16_t, std::int16_t>> beach_cells;
    for (int gz = 140; gz <= 165; ++gz) {
        for (int gx = 385; gx <= 415; ++gx) {
            beach_cells.emplace_back(static_cast<std::int16_t>(gx), static_cast<std::int16_t>(gz));
        }
    }
    // 真浅滩放在扩图新增的高 gz 区间（gz=275..288, gx=390..405 -> 16x14=224 格），确保非默认 gz_min=112 时仍精确对齐！
    std::vector<std::pair<std::int16_t, std::int16_t>> shoal_cells;
    for (int gz = 275; gz <= 288; ++gz) {
        for (int gx = 390; gx <= 405; ++gx) {
            shoal_cells.emplace_back(static_cast<std::int16_t>(gx), static_cast<std::int16_t>(gz));
        }
    }
    write_bytes(btid_dir / "2_10000041_Beach.bin", make_btid(scene, map_id, beach_cells));
    write_bytes(btid_dir / "2_10000041_SeaCatchingArea.bin", make_btid(scene, map_id, shoal_cells));
    write_bytes(btid_dir / "2_10000041_OpenArea.bin", make_btid(scene, map_id, {}));
    write_bytes(btid_dir / "2_10000041_Cliff.bin", make_btid(scene, map_id, {}));
    write_bytes(btid_dir / "2_10000041_Farmland.bin", make_btid(scene, map_id, {}));
    write_bytes(btid_dir / "2_10000041_Fishing.bin", make_btid(scene, map_id, {}));
    write_bytes(btid_dir / "2_10000041_RiverBank.bin", make_btid(scene, map_id, {}));

    // 先验证自动扩图后的真实尺寸（预期 208x192, gz_min=112）
    bpp::MapKey key{scene, map_id};
    const auto snaps = bpp::enumerate_valid_sets(snap_root, key, bpp::kRequiredLayers, uid);
    EXPECT_EQ(snaps.size(), std::size_t{1});
    auto fusion_res = bpp::build_fusion_from_snapshot(snaps[0], key);
    EXPECT_TRUE(fusion_res.ok());
    EXPECT_EQ(fusion_res.value.grid.width, 208);
    EXPECT_EQ(fusion_res.value.grid.height, 192);
    EXPECT_EQ(fusion_res.value.grid.gz_min, 112);

    // 写快照 manifest，模拟历史已同步的 bpp_snapshot
    EXPECT_TRUE(bpp::finalize_synced_snapshot_manifests(snap_root, snap_root, key, uid));

    // 构造旧岛屿缓存目录（有意不写 terrain_zones.bin，仅保留 grid.bin + pano_meta.json + bpp_terrain.json）
    const std::string island_id = "isle_expanded_208x192";
    const fs::path island_dir = nav::island_dir_path(pi_root, island_id).value;
    fs::create_directories(island_dir);

    nav::GridData grid = bpp::terrain_model_to_grid_data(fusion_res.value.model);
    bpp::apply_exact_cache_nav_fusion(grid, fusion_res.value);
    nav::IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = "ExpandedIsland";
    meta.grid_w = 208;
    meta.grid_h = 192;
    meta.tile_size_px = 32.0;
    meta.terrain_only = true;
    meta.rebuild_tier = "B";
    meta.bpp_used = true;
    meta.bpp_uid = uid;
    meta.bpp_navmesh = nav_file;

    EXPECT_TRUE(nav::save_island_meta(island_dir / "pano_meta.json", meta).ok());
    EXPECT_TRUE(nav::save_grid_bin(island_dir / "grid.bin", grid, true).ok());
    EXPECT_TRUE(nav::save_calibration(island_dir / "calibration.json", nav::CalibrationData{}).ok());
    EXPECT_TRUE(bpp::save_terrain_model_sidecar(
        island_dir, fusion_res.value.model, &fusion_res.value, 32.0, 0.0, 0.0, "B", true).ok());

    // A) 精确对齐 208x192 热回退成功，且扩图高 gz 区间真浅滩坐标精确对齐零半格漂移
    auto rebuilt = nav::try_rebuild_terrain_zones_from_snapshot(
        island_dir, snap_root, meta, 208, 192);
    EXPECT_TRUE(rebuilt.ok());
    EXPECT_EQ(rebuilt.value.width, 208);
    EXPECT_EQ(rebuilt.value.height, 192);
    EXPECT_EQ(rebuilt.value.grid_gz_min, 112);
    // gx=396, gz=280 -> col = 396 - 320 = 76, row = 280 - 112 = 168
    const auto pos = fusion_res.value.grid.grid_position(396.0, 280.0);
    EXPECT_TRUE(rebuilt.value.is_true_shoal(
        static_cast<int>(std::lround(pos.first)), static_cast<int>(std::lround(pos.second))));

    // B) NavSession::try_attach 无 terrain_zones.bin 时自动内存热回退挂载成功
    DummyClock clk;
    DummyTouch touch;
    petit::TouchGuard guard(touch, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    DummyFrames frames;
    petit::TaskContext ctx{};
    ctx.touch = &guard;
    ctx.mapper = &mapper;
    ctx.frames = &frames;
    ctx.clock = &clk;

    nav::NavSession session;
    nav::NavSessionOptions opt{};
    opt.use_cached_map = true;
    opt.island_id = island_id;
    opt.allow_initial_map_open = false;
    opt.pi_root = pi_root;
    EXPECT_TRUE(session.try_attach(ctx, "coastal_pickup", opt));
    EXPECT_TRUE(session.has_terrain_zones());
    EXPECT_TRUE(session.terrain_zones() != nullptr);
    EXPECT_EQ(session.terrain_zones()->height, 192);

    // C) 尺寸错配（期望 208x144）必须安全拒绝
    auto bad_h = nav::try_rebuild_terrain_zones_from_snapshot(
        island_dir, snap_root, meta, 208, 144);
    EXPECT_FALSE(bad_h.ok());

    // D) 跨岛 bpp_navmesh 错配必须安全拒绝
    nav::IslandMeta wrong_island = meta;
    wrong_island.bpp_navmesh = "navmesh_2_10000031_1.nav";
    auto bad_island = nav::try_rebuild_terrain_zones_from_snapshot(
        island_dir, snap_root, wrong_island, 208, 192);
    EXPECT_FALSE(bad_island.ok());

    // E) bpp_terrain.json 篡改 grid_gz_min 原点偏移，必须与权威扩图原点核验失败并拒绝
    const fs::path bad_dir = tmp.path / "bad_offset_dir";
    fs::create_directories(bad_dir);
    write_text(
        bad_dir / "bpp_terrain.json",
        R"({"cols":208,"rows":192,"grid_gx_min":320,"grid_gz_min":128,"meters_per_cell":0.6,"origin_gx":416.0,"origin_gz":208.0,"uid":"999001","navmesh":"navmesh_2_10000041_1.nav"})");
    auto bad_offset = nav::try_rebuild_terrain_zones_from_snapshot(
        bad_dir, snap_root, meta, 208, 192);
    EXPECT_FALSE(bad_offset.ok());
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
