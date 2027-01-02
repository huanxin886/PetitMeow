#include "test_framework.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/text/sha256.hpp"
#include "petit/common/vision/uid_mask.hpp"
#include "petit/image.hpp"
#include "petit/nav/bpp_map_rebuild.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/png_loader.hpp"
#include "../src/tasks/nav/nav_action_internal.hpp"

namespace fs = std::filesystem;
namespace bpp = petit::nav::bpp;

namespace {

struct BppTempDir {
    fs::path path;
    explicit BppTempDir(const std::string& tag) {
        static std::uint64_t seq = 1;
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("petit_bpp_" + tag + "_" + std::to_string(stamp) + "_" + std::to_string(seq++));
        fs::create_directories(path);
    }
    ~BppTempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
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

std::vector<std::uint8_t> make_nvdb(int map_id) {
    const std::array<std::array<float, 3>, 4> verts = {{
        {-5.0f, 1.0f, -5.0f},
        {5.0f, 1.0f, -5.0f},
        {5.0f, 1.0f, 5.0f},
        {-5.0f, 1.0f, 5.0f},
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
    put_le32(surface, 4 + static_cast<std::uint32_t>(name.size()) +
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
    std::FILE* f = std::fopen(p.string().c_str(), "wb");
    if (f == nullptr) throw std::runtime_error("open failed: " + p.string());
    if (!bytes.empty()) std::fwrite(bytes.data(), 1, bytes.size(), f);
    std::fclose(f);
}

fs::path find_real_cache_fixture() {
    if (const char* env = std::getenv("PETIT_BPP_CACHE_ROOT"); env != nullptr && env[0] != '\0') {
        return fs::path(env);
    }
#ifdef PETIT_REPO_RESOURCE_DIR
    const fs::path repo = fs::path(PETIT_REPO_RESOURCE_DIR).parent_path().parent_path();
    const fs::path candidate = repo / "blk-probe" / "bpp_mobile_cache";
    std::error_code ec;
    if (fs::is_directory(candidate / "Navmesh", ec) &&
        fs::is_directory(candidate / "BlockTerrainInfo", ec)) {
        return candidate;
    }
#endif
    return {};
}

} // namespace

PETIT_TEST(BppBtidParseExactFieldsAndErrors) {
    const auto bytes = make_btid(2, 10000031, {{416, 208}, {417, 209}});
    auto parsed = bpp::parse_btid(std::span<const std::uint8_t>(bytes.data(), bytes.size()));
    EXPECT_TRUE(parsed.ok());
    EXPECT_EQ(static_cast<int>(parsed.value.size()), 2);
    EXPECT_EQ(static_cast<int>(parsed.value[0].gx), 416);
    EXPECT_EQ(static_cast<int>(parsed.value[0].gz), 208);

    bpp::MapKey key{};
    EXPECT_TRUE(bpp::parse_btid(std::span<const std::uint8_t>(bytes.data(), bytes.size()), &key).ok());
    bpp::MapKey wrong{2, 10000032};
    EXPECT_FALSE(
        bpp::parse_btid(std::span<const std::uint8_t>(bytes.data(), bytes.size()), &wrong).ok());

    auto truncated = bytes;
    truncated.resize(20);
    EXPECT_FALSE(bpp::parse_btid(
                     std::span<const std::uint8_t>(truncated.data(), truncated.size()))
                     .ok());
    auto trailing = bytes;
    trailing.push_back(0);
    EXPECT_FALSE(bpp::parse_btid(
                     std::span<const std::uint8_t>(trailing.data(), trailing.size()))
                     .ok());
    auto bad_version = bytes;
    bad_version[4] = 3;
    EXPECT_FALSE(bpp::parse_btid(
                     std::span<const std::uint8_t>(bad_version.data(), bad_version.size()))
                     .ok());
}

PETIT_TEST(BppNvdbParseAndRasterizeMatchesWorldGrid) {
    const auto bytes = make_nvdb(10000031);
    bpp::MapKey key{};
    auto polygons =
        bpp::parse_nvdb(std::span<const std::uint8_t>(bytes.data(), bytes.size()), 0, &key);
    EXPECT_TRUE(polygons.ok());
    EXPECT_EQ(static_cast<int>(polygons.value.size()), 2);
    EXPECT_EQ(static_cast<int>(polygons.value[0].flags), 1);
    EXPECT_EQ(static_cast<int>(polygons.value[0].vertices.size()), 3);

    bpp::WorldGrid grid{};
    auto nav = bpp::rasterize_navmesh(polygons.value, grid);
    EXPECT_TRUE(nav.ok());
    EXPECT_EQ(nav.value.width, 208);
    EXPECT_EQ(nav.value.height, 144);
    EXPECT_NEAR(nav.value.height_at(96, 63), 1.0f, 1e-4);
    EXPECT_NEAR(nav.value.coverage_at(96, 63), 1.0f, 1e-4);
    EXPECT_EQ(static_cast<int>(nav.value.flags_at(96, 63)), 1);
    EXPECT_TRUE(std::isnan(nav.value.height_at(10, 10)));
    EXPECT_NEAR(nav.value.coverage_at(10, 10), 0.0f, 1e-6);

    auto bad_magic = bytes;
    bad_magic[0] = 'X';
    EXPECT_FALSE(bpp::parse_nvdb(
                     std::span<const std::uint8_t>(bad_magic.data(), bad_magic.size()), 0, &key)
                     .ok());
    auto bad_tile_version = bytes;
    const std::size_t tile_start = 20 + 4 + 4 + std::string("NavmeshSurface_0").size() + 4 + 4;
    bad_tile_version[tile_start + 4] = 17;
    EXPECT_FALSE(bpp::parse_nvdb(std::span<const std::uint8_t>(bad_tile_version.data(),
                                                               bad_tile_version.size()),
                                 0, &key)
                     .ok());
}

PETIT_TEST(BppDiscoveryStrictSevenLayersThenFarmlandRelaxed) {
    BppTempDir tmp("discover");
    const fs::path root = tmp.path / "cache_root";
    const fs::path nav_dir = root / "Navmesh" / "Uid_42";
    const fs::path btid_dir = root / "BlockTerrainInfo" / "Uid_42";
    fs::create_directories(nav_dir);
    fs::create_directories(btid_dir);
    write_bytes(nav_dir / "navmesh_2_10000031_7.nav", make_nvdb(10000031));
    const auto btid = make_btid(2, 10000031, {{416, 208}});
    for (const auto layer : bpp::kRequiredLayers) {
        write_bytes(btid_dir / ("2_10000031_" + std::string(layer) + ".bin"), btid);
    }

    bpp::MapKey key{};
    const auto roots = bpp::collect_candidate_cache_roots(root);
    EXPECT_FALSE(roots.empty());
    EXPECT_TRUE(std::any_of(roots.begin(), roots.end(), [&](const fs::path& p) {
        return p.lexically_normal() == root.lexically_normal();
    }));

    auto strict = bpp::enumerate_valid_sets(root, key);
    EXPECT_EQ(static_cast<int>(strict.size()), 1);
    EXPECT_EQ(strict.front().uid, std::string("42"));
    EXPECT_EQ(static_cast<int>(strict.front().layer_paths.size()), 7);

    fs::remove(btid_dir / "2_10000031_Farmland.bin");
    EXPECT_TRUE(bpp::enumerate_valid_sets(root, key).empty());
    auto relaxed = bpp::discover_cache_snapshots(key, root);
    EXPECT_EQ(static_cast<int>(relaxed.snapshots.size()), 1);
    EXPECT_TRUE(relaxed.used_relaxed_farmland);
    EXPECT_EQ(static_cast<int>(relaxed.snapshots.front().layer_paths.size()), 6);
    EXPECT_EQ(static_cast<int>(relaxed.snapshots.front().missing_layers.size()), 1);
    EXPECT_EQ(relaxed.snapshots.front().missing_layers.front(), std::string("Farmland"));

    BppTempDir snap_tmp("snapshot");
    auto snap = bpp::sync_read_only_snapshot(snap_tmp.path / "snap", key, root);
    EXPECT_TRUE(snap.ok());
    EXPECT_EQ(snap.value.uid, std::string("42"));
    EXPECT_TRUE(fs::is_regular_file(snap.value.navmesh_path));
    EXPECT_EQ(static_cast<int>(snap.value.layer_paths.size()), 6);
    // 第二次同步按 (size, mtime) 命中 manifest，不重拷 navmesh。
    const auto first_mtime = fs::last_write_time(snap.value.navmesh_path);
    auto snap_again = bpp::sync_read_only_snapshot(snap_tmp.path / "snap", key, root);
    EXPECT_TRUE(snap_again.ok());
    EXPECT_EQ(fs::last_write_time(snap_again.value.navmesh_path), first_mtime);
    // 源缓存被卸载/拒权时，B 侧仍能读上次同步快照。
    fs::remove_all(root);
    auto cached = bpp::sync_read_only_snapshot(snap_tmp.path / "snap", key, root);
    EXPECT_TRUE(cached.ok());
    EXPECT_EQ(cached.value.uid, std::string("42"));
    EXPECT_TRUE(fs::is_regular_file(cached.value.navmesh_path));
    auto fusion = bpp::build_fusion_from_snapshot(snap.value, key, {}, 32);
    EXPECT_TRUE(fusion.ok());
    EXPECT_EQ(fusion.value.model.cols, 208);
    EXPECT_EQ(fusion.value.model.rows, 144);
}

PETIT_TEST(BppRealCacheFusionMatchesReferenceCounts) {
    const fs::path root = find_real_cache_fixture();
    if (root.empty()) {
        const char* req = std::getenv("PETIT_REQUIRE_REAL_BPP_CACHE");
        const bool require_real = (req != nullptr && std::string_view(req) == "1");
        if (require_real) {
            EXPECT_TRUE(false); // PETIT_REQUIRE_REAL_BPP_CACHE=1 要求真实 BPP 缓存存在
        }
        std::fprintf(stderr,
                     "[SKIP] BppRealCacheFusionMatchesReferenceCounts: 未检测到真实 BPP 缓存目录"
                     "（设置 PETIT_REQUIRE_REAL_BPP_CACHE=1 可改为严格失败）\n");
        return;
    }
    auto discovery = bpp::discover_cache_snapshots({}, root);
    EXPECT_FALSE(discovery.snapshots.empty());
    EXPECT_TRUE(discovery.used_relaxed_farmland);
    auto fusion = bpp::build_fusion_from_snapshot(discovery.snapshots.front(), {}, {}, 32);
    EXPECT_TRUE(fusion.ok());
    const auto& m = fusion.value.model;
    EXPECT_EQ(m.cols, 208);
    EXPECT_EQ(m.rows, 144);
    EXPECT_EQ(static_cast<int>(fusion.value.polygons.size()), 4526);
    EXPECT_EQ(m.beach_cells, 3602);
    EXPECT_EQ(m.fishing_cells, 77);
    EXPECT_EQ(m.cliff_cells, 107);
    EXPECT_EQ(m.farmland_cells, 0);
    EXPECT_EQ(m.grass_cells, 8087);
    EXPECT_EQ(m.class_counts[0], 16019);
    EXPECT_EQ(m.class_counts[1], 2321);
    EXPECT_EQ(m.class_counts[2], 3602);
    EXPECT_EQ(m.class_counts[3], 7903);
    EXPECT_EQ(m.class_counts[5], 107);
    EXPECT_EQ(m.elevation_counts[0], 21942);
    EXPECT_EQ(m.elevation_counts[1], 3789);
    EXPECT_EQ(m.elevation_counts[2], 3665);
    EXPECT_EQ(m.elevation_counts[3], 556);

    auto grid = bpp::terrain_model_to_grid_data(m);
    EXPECT_EQ(grid.width, 208);
    EXPECT_EQ(grid.height, 144);
    EXPECT_NEAR(grid.tile_size_px, 32.0, 1e-9);
    EXPECT_EQ(static_cast<int>(grid.cells.size()), 208 * 144);
    bool saw_deep = false, saw_sand = false, saw_cliff = false;
    for (int r = 0; r < m.rows; ++r) {
        for (int c = 0; c < m.cols; ++c) {
            const auto kind = grid.get(c, r);
            if (m.at(c, r) == 0) {
                saw_deep = saw_deep || kind == petit::nav::GridCellKind::WaterDeep;
            } else if (m.at(c, r) == 2) {
                saw_sand = saw_sand || kind == petit::nav::GridCellKind::Walkable;
            } else if (m.at(c, r) == 5) {
                saw_cliff = saw_cliff || kind == petit::nav::GridCellKind::CliffHigh;
            }
        }
    }
    EXPECT_TRUE(saw_deep);
    EXPECT_TRUE(saw_sand);
    EXPECT_TRUE(saw_cliff);

    // 只读快照路径也必须能处理真实 2.3MB NVDB + 6 层 BTID。
    BppTempDir snap_tmp("real_snapshot");
    auto synced = bpp::sync_read_only_snapshot(snap_tmp.path / "snap", {}, root);
    EXPECT_TRUE(synced.ok());
    auto synced_fusion = bpp::build_fusion_from_snapshot(synced.value, {}, {}, 32);
    EXPECT_TRUE(synced_fusion.ok());
    EXPECT_EQ(synced_fusion.value.model.beach_cells, m.beach_cells);

    auto cfg = petit::nav::IslandMapInitConfig::from_json(
        R"({"use_game_cache_terrain":false,"game_cache_scene":7,"game_cache_map_id":42,"game_cache_cell_px":16})");
    EXPECT_FALSE(cfg.use_game_cache_terrain);
    EXPECT_EQ(cfg.game_cache_scene, 7);
    EXPECT_EQ(cfg.game_cache_map_id, 42);
    EXPECT_EQ(cfg.game_cache_cell_px, 16);
}

PETIT_TEST(BppRebuildTierFallbackChain) {
    using bpp::RebuildTier;
    EXPECT_EQ(std::string(bpp::rebuild_tier_name(bpp::resolve_rebuild_tier(true, true))),
              std::string("A+B"));
    EXPECT_EQ(std::string(bpp::rebuild_tier_name(bpp::resolve_rebuild_tier(true, false))),
              std::string("A"));
    EXPECT_EQ(std::string(bpp::rebuild_tier_name(bpp::resolve_rebuild_tier(false, true))),
              std::string("B"));
    EXPECT_EQ(std::string(bpp::rebuild_tier_name(bpp::resolve_rebuild_tier(false, false))),
              std::string("original"));
    EXPECT_TRUE(bpp::tier_has_visual(RebuildTier::APlusB));
    EXPECT_TRUE(bpp::tier_has_terrain(RebuildTier::APlusB));
    EXPECT_TRUE(bpp::tier_allows_woodcutting(RebuildTier::APlusB));
    EXPECT_TRUE(bpp::tier_allows_woodcutting(RebuildTier::A));
    EXPECT_FALSE(bpp::tier_allows_woodcutting(RebuildTier::B));
    EXPECT_FALSE(bpp::tier_allows_woodcutting(RebuildTier::Original));
    EXPECT_FALSE(bpp::tier_has_visual(RebuildTier::B));

    // A+B：B 地形基底 + A 视觉树干覆盖，B 仍提供水陆/高程。
    bpp::TerrainModel model{};
    model.cols = 4;
    model.rows = 3;
    model.cell_px = 32;
    model.terrain.assign(12, static_cast<int>(bpp::TerrainClass::Grass));
    model.elevation.assign(12, 1);
    model.cliff_mask.assign(12, 0);
    model.walkable.assign(12, 1);
    model.terrain[5] = static_cast<int>(bpp::TerrainClass::DeepOcean);
    model.walkable[5] = 0;
    auto base = bpp::terrain_model_to_grid_data(model);
    petit::nav::GridData visual{};
    visual.width = 4;
    visual.height = 3;
    visual.cells.assign(12, static_cast<std::uint8_t>(petit::nav::GridCellKind::Walkable));
    visual.set(2, 1, petit::nav::GridCellKind::Trunk);
    bpp::overlay_visual_obstacles(base, visual);
    EXPECT_EQ(base.get(1, 1), petit::nav::GridCellKind::WaterDeep);
    EXPECT_EQ(base.get(2, 1), petit::nav::GridCellKind::Trunk);
    EXPECT_EQ(base.get(0, 0), petit::nav::GridCellKind::Walkable);
}

PETIT_TEST(BppTerrainOnlyIslandIsNavigableButNotWoodcuttable) {
    BppTempDir tmp("terrain_only");
    bpp::CacheFusion fusion{};
    fusion.snapshot.uid = "102863335";
    fusion.snapshot.root = "/game/root";
    fusion.snapshot.source_root = "/game/root";
    fusion.snapshot.navmesh_path =
        "/game/root/Navmesh/Uid_102863335/navmesh_2_10000031_-1201530994.nav";
    fusion.snapshot.source_navmesh_path = fusion.snapshot.navmesh_path;
    fusion.snapshot.missing_layers = {"Farmland"};
    fusion.model.cols = 208;
    fusion.model.rows = 144;
    fusion.model.cell_px = 32;
    fusion.model.terrain.assign(208 * 144, static_cast<int>(bpp::TerrainClass::Grass));
    fusion.model.elevation.assign(208 * 144, 1);
    fusion.model.cliff_mask.assign(208 * 144, 0);
    fusion.model.walkable.assign(208 * 144, 1);
    fusion.polygons.resize(3);

    auto saved = bpp::save_terrain_only_island(tmp.path / "island", fusion, "island_b",
                                               "测试岛", "dhash", "A 失败");
    EXPECT_TRUE(saved.ok());
    EXPECT_TRUE(fs::is_regular_file(tmp.path / "island" / "grid.bin"));
    EXPECT_TRUE(fs::is_regular_file(tmp.path / "island" / "bpp_terrain.json"));
    EXPECT_TRUE(fs::is_regular_file(tmp.path / "island" / "bpp_terrain_only.json"));
    EXPECT_FALSE(fs::is_regular_file(tmp.path / "island" / "pano_rect.png"));

    auto meta = petit::nav::load_island_meta(tmp.path / "island" / "pano_meta.json");
    EXPECT_TRUE(meta.ok());
    EXPECT_TRUE(meta.value.terrain_only);
    EXPECT_TRUE(meta.value.bpp_used);
    EXPECT_EQ(meta.value.rebuild_tier, std::string("B"));
    EXPECT_EQ(meta.value.bpp_uid, std::string("102863335"));
    EXPECT_EQ(meta.value.bpp_navmesh,
              std::string("navmesh_2_10000031_-1201530994.nav"));
    EXPECT_EQ(meta.value.bpp_source_root, std::string("/game/root"));
    EXPECT_EQ(static_cast<int>(meta.value.bpp_missing_layers.size()), 1);
    EXPECT_TRUE(petit::nav::is_degenerate_island_cache(meta.value, {}, 1) == false);

    auto grid = petit::nav::load_grid_bin(tmp.path / "island" / "grid.bin");
    EXPECT_TRUE(grid.ok());
    EXPECT_EQ(grid.value.width, 208);
    EXPECT_EQ(grid.value.height, 144);
    EXPECT_FALSE(grid.value.empty());
}

PETIT_TEST(BppPanoGridMappingAndSidecar) {
    bpp::TerrainModel model{};
    model.cols = 208;
    model.rows = 144;
    model.terrain.assign(static_cast<std::size_t>(model.cols) * model.rows, 0);
    model.elevation.assign(model.terrain.size(), 0);
    model.cliff_mask.assign(model.terrain.size(), 0);
    model.walkable.assign(model.terrain.size(), 0);
    for (int r = 30; r < 90; ++r) {
        for (int c = 20; c < 120; ++c) {
            model.terrain[static_cast<std::size_t>(r) * model.cols + c] = 3;
            model.walkable[static_cast<std::size_t>(r) * model.cols + c] = 1;
        }
    }
    petit::Image pano(400, 300, petit::PixelFormat::BGR24, 0);
    pano.fill_bgr(150, 80, 30);
    for (int y = 60; y < 180; ++y) {
        std::uint8_t* row = pano.row(y);
        for (int x = 40; x < 240; ++x) {
            row[x * 3 + 0] = 60;
            row[x * 3 + 1] = 160;
            row[x * 3 + 2] = 70;
        }
    }
    auto mapping = bpp::estimate_pano_grid_mapping(pano.view(), model);
    EXPECT_TRUE(mapping.ok());
    EXPECT_TRUE(mapping.value.used_land_bbox);
    EXPECT_NEAR(mapping.value.tile_size_px, 2.0, 0.25);
    EXPECT_NEAR(mapping.value.origin_px_x, 0.0, 16.0);
    EXPECT_NEAR(mapping.value.origin_px_y, 0.0, 16.0);

    BppTempDir tmp("sidecar");
    auto saved = bpp::save_terrain_model_sidecar(tmp.path, model, nullptr,
                                                 mapping.value.tile_size_px,
                                                 mapping.value.origin_px_x,
                                                 mapping.value.origin_px_y);
    EXPECT_TRUE(saved.ok());
    EXPECT_TRUE(fs::is_regular_file(tmp.path / "bpp_terrain.json"));
    auto full = bpp::full_frame_pano_grid_mapping(pano.view());
    EXPECT_NEAR(full.tile_size_px, 300.0 / 144.0, 1e-9);
}

PETIT_TEST(BppLoadSyncedSnapshotSupportsPrivilegedNavmeshLayoutAndTerrainSourceJson) {
    BppTempDir tmp("priv_sync");
    bpp::MapKey key{};
    key.scene = 2;
    key.map_id = 10000031;
    const fs::path nav_dir = tmp.path / "Navmesh" / "Uid_102863335";
    const fs::path btid_dir = tmp.path / "BlockTerrainInfo" / "Uid_102863335";
    fs::create_directories(nav_dir);
    fs::create_directories(btid_dir);

    const fs::path nav_file = nav_dir / "navmesh_2_10000031_1.nav";
    {
        std::ofstream nf(nav_file, std::ios::binary);
        nf << "NVDB";
    }
    const std::array<const char*, 6> layers = {
        "Beach", "Cliff", "Fishing", "OpenArea", "RiverBank", "SeaCatchingArea"};
    for (const char* ly : layers) {
        std::ofstream lf(btid_dir / (std::string("2_10000031_") + ly + ".bin"), std::ios::binary);
        lf << "BTID";
    }
    {
        std::ofstream mf(tmp.path / "manifest_2_10000031_Uid_102863335.txt");
        mf << "PETIT_BPP_SNAPSHOT_V1\n";
        mf << "uid\t102863335\n";
        mf << "source\t/data/media/0/Android/data/com.miHoYo.Planet/files\n";
        mf << "missing\tFarmland\n";
        mf << "4\t1\tNavmesh/Uid_102863335/navmesh_2_10000031_1.nav\n";
        for (const char* ly : layers) {
            mf << "4\t1\tBlockTerrainInfo/Uid_102863335/2_10000031_" << ly << ".bin\n";
        }
    }

    auto loaded = bpp::load_synced_snapshot(tmp.path, key);
    EXPECT_TRUE(loaded.ok());
    EXPECT_EQ(loaded.value.uid, std::string("102863335"));
    EXPECT_EQ(loaded.value.navmesh_path.filename().string(),
              std::string("navmesh_2_10000031_1.nav"));
    EXPECT_EQ(static_cast<int>(loaded.value.layer_paths.size()), 6);

    // #1927 合规红线：默认关闭游戏缓存读取与 terrain_source=a_only；仅当全局 allow_game_cache_read=true 才放行。
    const petit::nav::IslandMapInitConfig def_init{};
    EXPECT_FALSE(def_init.allow_game_cache_read);
    EXPECT_FALSE(def_init.use_game_cache_terrain);
    EXPECT_EQ(def_init.terrain_source, std::string("a_only"));
    EXPECT_FALSE(def_init.effective_use_game_cache_terrain());

    const petit::nav::IslandMapUpdateConfig def_upd{};
    EXPECT_FALSE(def_upd.allow_game_cache_read);
    EXPECT_FALSE(def_upd.use_game_cache_terrain);
    EXPECT_EQ(def_upd.terrain_source, std::string("a_only"));
    EXPECT_FALSE(def_upd.effective_use_game_cache_terrain());

    // 全局开关未开时，无论任务级传 use_game_cache_terrain=true 还是 terrain_source=b_only/a_plus_b 均强压关闭。
    const auto blocked_b = petit::nav::IslandMapUpdateConfig::from_json(
        R"({"use_game_cache_terrain":true,"terrain_source":"b_only"})");
    EXPECT_EQ(blocked_b.terrain_source, std::string("b_only"));
    EXPECT_FALSE(blocked_b.allow_game_cache_read);
    EXPECT_FALSE(blocked_b.use_game_cache_terrain);
    EXPECT_FALSE(blocked_b.effective_use_game_cache_terrain());

    const auto blocked_init = petit::nav::IslandMapInitConfig::from_json(
        R"({"allow_game_cache_read":"off","use_game_cache_terrain":true,"terrain_source":"a_plus_b"})");
    EXPECT_FALSE(blocked_init.allow_game_cache_read);
    EXPECT_FALSE(blocked_init.use_game_cache_terrain);

    // 全局开启 allow_game_cache_read=true 时，任务级 b_only 放行，但 a_only 仍严格禁读缓存。
    const auto upd_b = petit::nav::IslandMapUpdateConfig::from_json(
        R"({"allow_game_cache_read":true,"use_game_cache_terrain":false,"terrain_source":"b_only"})");
    EXPECT_EQ(upd_b.terrain_source, std::string("b_only"));
    EXPECT_TRUE(upd_b.allow_game_cache_read);
    EXPECT_TRUE(upd_b.use_game_cache_terrain);
    EXPECT_TRUE(upd_b.effective_use_game_cache_terrain());
    const auto upd_a = petit::nav::IslandMapUpdateConfig::from_json(
        R"({"allow_game_cache_read":true,"use_game_cache_terrain":true,"terrain_source":"a_only"})");
    EXPECT_EQ(upd_a.terrain_source, std::string("a_only"));
    EXPECT_FALSE(upd_a.use_game_cache_terrain);
    EXPECT_FALSE(upd_a.effective_use_game_cache_terrain());

    // #1936 面向报告/UI 错误路径脱敏：bpp_map_io_parse 失败错误绝不泄露本机路径或原始系统文本。
    const fs::path secret_missing = tmp.path / "secret_uid_1936_dir" / "missing_secret.nav";
    const auto miss_res = bpp::read_file_bytes(secret_missing);
    EXPECT_FALSE(miss_res.ok());
    EXPECT_TRUE(miss_res.error.find("secret_uid_1936_dir") == std::string::npos);
    EXPECT_TRUE(miss_res.error.find("missing_secret.nav") == std::string::npos);
    EXPECT_TRUE(miss_res.error.find("文件或目录不存在") != std::string::npos ||
                miss_res.error.find("系统错误") != std::string::npos);
}

PETIT_TEST(BppPrivilegedCommandsNoXmlCopyNoPermWideningAndSaltedUidHash) {
    const bpp::MapKey key{2, 10000031};
    const std::string tree_cmd = bpp::build_privileged_sync_tree_command(
        "/data/user/0/com.petit/files/cache/bpp_snapshot",
        "/data/media/0/Android/data/com.miHoYo.Planet/files",
        key);
    const std::string scene_cmd = bpp::build_privileged_sync_scene_command(
        "/data/user/0/com.petit/files/cache/bpp_snapshot",
        "/data/media/0/Android/data/com.miHoYo.Planet/files",
        2);

    // 1. 特权同步命令绝不得复制游戏私有 XML 或放宽文件权限（禁止 a+rX / 0644 / o+r / g+r）。
    for (const std::string& cmd : {tree_cmd, scene_cmd}) {
        EXPECT_FALSE(cmd.empty());
        EXPECT_TRUE(cmd.find("Navmesh") != std::string::npos);
        EXPECT_TRUE(cmd.find("BlockTerrainInfo") != std::string::npos);
        EXPECT_TRUE(cmd.find("mihoyo_sdk_preference.xml") == std::string::npos);
        EXPECT_TRUE(cmd.find("shared_prefs") == std::string::npos);
        EXPECT_TRUE(cmd.find("chmod -R a+rX") == std::string::npos);
        EXPECT_TRUE(cmd.find("a+r") == std::string::npos);
        EXPECT_TRUE(cmd.find("0644") == std::string::npos);
        EXPECT_TRUE(cmd.find("644") == std::string::npos);
        EXPECT_TRUE(cmd.find("o+r") == std::string::npos);
        EXPECT_TRUE(cmd.find("g+r") == std::string::npos);
        EXPECT_TRUE(cmd.find("chown") != std::string::npos);
        EXPECT_TRUE(cmd.find("chmod 0700") != std::string::npos);
        EXPECT_TRUE(cmd.find("chmod 0600") != std::string::npos);
    }

    // 2. 特权 UID 提取命令仅用只读 awk 管道输出纯数字 UID 到 stdout：零 cp / 零 chmod / 零 shell 重定向落盘。
    const std::string uid_cmd = bpp::build_privileged_extract_uid_command("com.miHoYo.Planet");
    EXPECT_FALSE(uid_cmd.empty());
    EXPECT_TRUE(uid_cmd.find("awk '") != std::string::npos);
    EXPECT_TRUE(uid_cmd.find("uid_for_jpush") != std::string::npos);
    EXPECT_TRUE(uid_cmd.find("cp ") == std::string::npos);
    EXPECT_TRUE(uid_cmd.find("cp\t") == std::string::npos);
    EXPECT_TRUE(uid_cmd.find("mv ") == std::string::npos);
    EXPECT_TRUE(uid_cmd.find("chmod") == std::string::npos);
    EXPECT_TRUE(uid_cmd.find("tee ") == std::string::npos);
    std::string uid_cmd_shell_outer;
    bool in_single_quote = false;
    for (const char ch : uid_cmd) {
        if (ch == '\'') {
            in_single_quote = !in_single_quote;
            continue;
        }
        if (!in_single_quote) {
            uid_cmd_shell_outer.push_back(ch);
        }
    }
    EXPECT_FALSE(in_single_quote);
    EXPECT_TRUE(uid_cmd_shell_outer.find('>') == std::string::npos);

    // 非法包名直接拒绝生成特权命令。
    EXPECT_TRUE(bpp::build_privileged_extract_uid_command("").empty());
    EXPECT_TRUE(bpp::build_privileged_extract_uid_command("com.miHoYo.Planet;id").empty());
    EXPECT_TRUE(bpp::build_privileged_extract_uid_command("../evil.pkg").empty());
    EXPECT_TRUE(bpp::build_privileged_extract_uid_command("com.bad pkg").empty());

    // 3. 单文件特权复制禁止放权 0644 且硬拦截 shared_prefs / mihoyo_sdk_preference.xml。
    const std::string copy_nav_cmd = bpp::build_privileged_copy_file_command(
        "/data/media/0/Android/data/com.miHoYo.Planet/files/Navmesh/Uid_102863335/navmesh_2_10000031_1.nav",
        "/data/user/0/com.petit/files/cache/bpp_snapshot/Navmesh/Uid_102863335/navmesh_2_10000031_1.nav");
    EXPECT_FALSE(copy_nav_cmd.empty());
    EXPECT_TRUE(copy_nav_cmd.find("0644") == std::string::npos);
    EXPECT_TRUE(copy_nav_cmd.find("a+r") == std::string::npos);
    EXPECT_TRUE(copy_nav_cmd.find("&& { ") != std::string::npos);
    EXPECT_TRUE(copy_nav_cmd.find("&& chmod 0600") != std::string::npos);

    EXPECT_TRUE(bpp::build_privileged_copy_file_command(
                    "/data/data/com.miHoYo.Planet/shared_prefs/mihoyo_sdk_preference.xml",
                    "/tmp/out.xml")
                    .empty());
    EXPECT_TRUE(bpp::build_privileged_copy_file_command(
                    "/data/user/0/com.miHoYo.Planet/shared_prefs/other.xml",
                    "/tmp/out.xml")
                    .empty());

    // 4. 落盘只保存加盐 SHA-256 哈希，自动清理历史明文/XML 残留，并在多账号快照中通过哈希精准回匹配活跃 UID。
    BppTempDir tmp("salted_uid");
    const fs::path snap = tmp.path / "snap";
    fs::create_directories(snap / "Navmesh" / "Uid_102863335");
    fs::create_directories(snap / "Navmesh" / "Uid_200000001");
    {
        std::ofstream stale_xml(snap / "mihoyo_sdk_preference.xml", std::ios::binary);
        stale_xml << "<map><string name=\"token\">SECRET_TOKEN</string><string name=\"uid_for_jpush\">200000001</string></map>";
        std::ofstream stale_txt(snap / "active_uid.txt", std::ios::binary);
        stale_txt << "200000001\n";
    }
    EXPECT_FALSE(bpp::privileged_copy_file(
                     snap / "mihoyo_sdk_preference.xml",
                     tmp.path / "leaked.xml")
                     .ok());
    EXPECT_FALSE(fs::exists(tmp.path / "leaked.xml"));

    EXPECT_TRUE(bpp::save_active_account_uid(snap, "102863335").ok());
    EXPECT_FALSE(fs::exists(snap / "mihoyo_sdk_preference.xml"));
    EXPECT_FALSE(fs::exists(snap / "active_uid.txt"));
    EXPECT_TRUE(fs::is_regular_file(snap / "active_uid_hash.txt"));

    auto read_all = [](const fs::path& p) {
        std::ifstream ifs(p, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    };
    const std::string saved1 = read_all(snap / "active_uid_hash.txt");
    EXPECT_TRUE(saved1.rfind("salted_sha256_v1:", 0) == 0);
    EXPECT_TRUE(saved1.find("102863335") == std::string::npos);

    EXPECT_EQ(bpp::resolve_active_account_uid(snap, {}, {}), std::string("102863335"));

    // 再次保存应生成独立随机盐，且仍能唯一匹配同一活跃账号。
    EXPECT_TRUE(bpp::save_active_account_uid(snap, "102863335").ok());
    const std::string saved2 = read_all(snap / "active_uid_hash.txt");
    EXPECT_TRUE(saved2 != saved1);
    EXPECT_TRUE(saved2.find("102863335") == std::string::npos);
    EXPECT_EQ(bpp::resolve_active_account_uid(snap, {}, {}), std::string("102863335"));
}

PETIT_TEST(BppUidHashSummaryMaskedCenterThumbAndDebugTilesCleanup) {
    using namespace petit::nav::action_detail;

    // 1. bpp_source_summary 必须输出 uid_hash=<8位小写sha256("bpp:"+uid)>，严禁暴露明文 UID 或 "UID=" 键名。
    BppTerrainProbe probe{};
    probe.requested = true;
    probe.available = true;
    probe.fusion.snapshot.uid = "102863335";
    probe.fusion.snapshot.root = "/game/root";
    probe.fusion.snapshot.source_root = "/game/root";
    probe.fusion.snapshot.navmesh_path = "/game/root/Navmesh/Uid_102863335/navmesh_2_10000031_1.nav";
    probe.fusion.snapshot.missing_layers = {"Farmland"};
    probe.fusion.model.cols = 4;
    probe.fusion.model.rows = 4;
    probe.fusion.model.cell_px = 16;
    probe.fusion.model.terrain.assign(16, static_cast<int>(bpp::TerrainClass::Grass));
    probe.fusion.model.elevation.assign(16, 1);
    probe.fusion.model.cliff_mask.assign(16, 0);
    probe.fusion.model.walkable.assign(16, 1);

    const std::string expected_hash = petit::common::sha256_hex_lower("bpp:102863335").substr(0, 8u);
    const std::string summary = bpp_source_summary(probe);
    EXPECT_TRUE(summary.find("uid_hash=" + expected_hash) != std::string::npos);
    EXPECT_TRUE(summary.find("102863335") == std::string::npos);
    EXPECT_TRUE(summary.find("UID=") == std::string::npos);

    BppTerrainProbe empty_uid_probe = probe;
    empty_uid_probe.fusion.snapshot.uid.clear();
    const std::string empty_summary = bpp_source_summary(empty_uid_probe);
    EXPECT_TRUE(empty_summary.find("uid_hash=none") != std::string::npos);
    EXPECT_TRUE(empty_summary.find("UID=") == std::string::npos);

    // 2. commit_visual_island_generation 写出的 center_thumb.png 右下角 UID 区域涂黑且不污染原帧，
    //    同时 pano_meta.json 中 bpp_uid 保持原 schema 兼容。
    BppTempDir tmp("uid_mask_thumb");
    const fs::path island_dir = tmp.path / "island_01";
    fs::create_directories(island_dir);

    petit::Image pano(64, 64, petit::PixelFormat::BGR24, 0);
    pano.fill_bgr(70, 150, 80);
    petit::Image center_thumb(1280, 720, petit::PixelFormat::BGR24, 0);
    center_thumb.fill_bgr(180, 190, 200);

    petit::nav::IslandMeta meta{};
    meta.island_id = "island_01";
    meta.display_name = "测试岛";
    meta.pano_w = 64;
    meta.pano_h = 64;
    meta.grid_w = 4;
    meta.grid_h = 4;
    meta.tile_size_px = 16.0;
    fill_bpp_meta(meta, probe, bpp::RebuildTier::APlusB);

    petit::nav::GridData grid{};
    grid.width = 4;
    grid.height = 4;
    grid.tile_size_px = 16.0;
    grid.cells.assign(16, static_cast<std::uint8_t>(petit::nav::GridCellKind::Walkable));

    const auto committed = commit_visual_island_generation(
        island_dir, pano.view(), center_thumb.view(), meta, grid, {}, probe);
    EXPECT_TRUE(committed.ok());

    // 原 center_thumb 不得被原地涂黑。
    EXPECT_EQ(static_cast<int>(center_thumb.ptr(1200, 700)[0]), 180);
    EXPECT_EQ(static_cast<int>(center_thumb.ptr(1200, 700)[1]), 190);
    EXPECT_EQ(static_cast<int>(center_thumb.ptr(1200, 700)[2]), 200);

    const auto loaded_thumb = petit::load_png_file(island_dir / "center_thumb.png");
    EXPECT_TRUE(loaded_thumb.ok());
    const petit::Rect uid_r = petit::common::compute_uid_mask_rect(1280, 720);
    for (int y = uid_r.y; y < uid_r.y + uid_r.h; y += 5) {
        for (int x = uid_r.x; x < uid_r.x + uid_r.w; x += 9) {
            const std::uint8_t* p = loaded_thumb.value.ptr(x, y);
            EXPECT_EQ(static_cast<int>(p[0]), 0);
            EXPECT_EQ(static_cast<int>(p[1]), 0);
            EXPECT_EQ(static_cast<int>(p[2]), 0);
        }
    }
    EXPECT_EQ(static_cast<int>(loaded_thumb.value.ptr(100, 100)[0]), 180);
    EXPECT_EQ(static_cast<int>(loaded_thumb.value.ptr(100, 100)[1]), 190);
    EXPECT_EQ(static_cast<int>(loaded_thumb.value.ptr(100, 100)[2]), 200);

    const auto loaded_meta = petit::nav::load_island_meta(island_dir / "pano_meta.json");
    EXPECT_TRUE(loaded_meta.ok());
    EXPECT_EQ(loaded_meta.value.bpp_uid, std::string("102863335"));

    // 3. save_scanned_debug_tiles 克隆涂黑 center_frame 与 tile_*.png；
    //    cleanup_stale_debug_tiles 仅清理 debug_tiles/*.{png,json}，绝不删目录与 overrides/。
    petit::TaskContext ctx{};
    petit::nav::detail::SweepCaptureResult sweep{};
    sweep.center_frame = petit::Image::from_view(center_thumb.view());
    petit::nav::StitchTileInput tile0{};
    tile0.bgr = petit::Image::from_view(center_thumb.view());
    tile0.grid_row = 0;
    tile0.grid_col = 0;
    sweep.tiles.push_back(std::move(tile0));

    save_scanned_debug_tiles(ctx, island_dir, sweep, "flat_grid");
    const fs::path dbg_dir = island_dir / "debug_tiles";
    EXPECT_TRUE(fs::is_regular_file(dbg_dir / "center_frame.png"));
    EXPECT_TRUE(fs::is_regular_file(dbg_dir / "tile_000_r00_c00.png"));
    EXPECT_TRUE(fs::is_regular_file(dbg_dir / "tiles_manifest.json"));

    // 原帧保留未涂黑，落盘图右下角已涂黑。
    EXPECT_EQ(static_cast<int>(sweep.center_frame.ptr(1200, 700)[0]), 180);
    EXPECT_EQ(static_cast<int>(sweep.tiles[0].bgr.ptr(1200, 700)[0]), 180);
    for (const char* fn : {"center_frame.png", "tile_000_r00_c00.png"}) {
        const auto dec = petit::load_png_file(dbg_dir / fn);
        EXPECT_TRUE(dec.ok());
        EXPECT_EQ(static_cast<int>(dec.value.ptr(1200, 700)[0]), 0);
        EXPECT_EQ(static_cast<int>(dec.value.ptr(1200, 700)[1]), 0);
        EXPECT_EQ(static_cast<int>(dec.value.ptr(1200, 700)[2]), 0);
        EXPECT_EQ(static_cast<int>(dec.value.ptr(100, 100)[0]), 180);
    }

    // 放入非白名单文件、子目录与 overrides/ 目录文件，校验 cleanup_stale_debug_tiles 精准清理边界。
    write_bytes(dbg_dir / "keep.txt", {'o', 'k'});
    write_bytes(dbg_dir / "nested" / "keep.png", {'p', 'n', 'g'});
    write_bytes(island_dir / "overrides" / "user_mask.png", {'u', 's', 'r'});
    write_bytes(island_dir / "overrides" / "user_note.json", {'{', '}'});

    cleanup_stale_debug_tiles(island_dir);
    EXPECT_TRUE(fs::is_directory(dbg_dir));
    EXPECT_FALSE(fs::exists(dbg_dir / "center_frame.png"));
    EXPECT_FALSE(fs::exists(dbg_dir / "tile_000_r00_c00.png"));
    EXPECT_FALSE(fs::exists(dbg_dir / "tiles_manifest.json"));
    EXPECT_TRUE(fs::exists(dbg_dir / "keep.txt"));
    EXPECT_TRUE(fs::exists(dbg_dir / "nested" / "keep.png"));
    EXPECT_TRUE(fs::exists(island_dir / "overrides" / "user_mask.png"));
    EXPECT_TRUE(fs::exists(island_dir / "overrides" / "user_note.json"));
}

// 回归：动态缓存环境解析（单路径 & `|` 多候选含 Windows 盘符）、PETIT_GAME_USER_ID 校验与分身路径拼装、
// 以及纯 Shizuku 无 su 时诊断文案严禁误报 "su 失败"。
PETIT_TEST(BppDynamicCacheEnvMultiRootsUserIdAndShizukuDiag) {
    struct EnvResetGuard {
        ~EnvResetGuard() { petit::common::clear_managed_runtime_env(); }
    } env_guard;

    // 1. parse_bpp_cache_root_env：单路径 & `|` 分隔多候选，Windows 盘符 `:` 绝不被误切，自动去重与去空段。
    {
        const auto single = bpp::parse_bpp_cache_root_env("/storage/emulated/999/Android/data/com.miHoYo.Planet/files");
        EXPECT_EQ(static_cast<int>(single.size()), 1);
        EXPECT_EQ(single[0].generic_string(),
                  std::string("/storage/emulated/999/Android/data/com.miHoYo.Planet/files"));

        const auto multi = bpp::parse_bpp_cache_root_env(
            "  C:\\Games\\Planet\\files | D:\\SDCard\\Planet\\files | | C:\\Games\\Planet\\files  ");
        EXPECT_EQ(static_cast<int>(multi.size()), 2);
        EXPECT_EQ(multi[0].generic_string(), std::string("C:/Games/Planet/files"));
        EXPECT_EQ(multi[1].generic_string(), std::string("D:/SDCard/Planet/files"));
    }

    // 2. collect_candidate_cache_roots 消费 `|` 多候选目录（均存在真实 Navmesh/BlockTerrainInfo）。
    {
        BppTempDir tmp("multi_env_roots");
        const fs::path root_a = tmp.path / "root_a";
        const fs::path root_b = tmp.path / "root_b";
        fs::create_directories(root_a / "Navmesh");
        fs::create_directories(root_a / "BlockTerrainInfo");
        fs::create_directories(root_b / "Navmesh");
        fs::create_directories(root_b / "BlockTerrainInfo");

        petit::common::set_managed_runtime_env({
            {"PETIT_BPP_CACHE_ROOT", root_a.string() + "|" + root_b.string()},
            {"PETIT_GAME_USER_ID", "999"},
        });
        const auto roots = bpp::collect_candidate_cache_roots({}, "com.miHoYo.Planet");
        EXPECT_TRUE(roots.size() >= 2u);
        EXPECT_EQ(fs::weakly_canonical(roots[0]), fs::weakly_canonical(root_a));
        EXPECT_EQ(fs::weakly_canonical(roots[1]), fs::weakly_canonical(root_b));
    }

    // 3. parse_android_user_id 与 PETIT_GAME_USER_ID 合法/非法值校验及分身 shared_prefs 路径拼装。
    EXPECT_EQ(bpp::parse_android_user_id("0"), 0);
    EXPECT_EQ(bpp::parse_android_user_id(" 999 "), 999);
    EXPECT_EQ(bpp::parse_android_user_id(""), 0);
    EXPECT_EQ(bpp::parse_android_user_id("-1"), 0);
    EXPECT_EQ(bpp::parse_android_user_id("abc"), 0);
    EXPECT_EQ(bpp::parse_android_user_id("999;id"), 0);
    EXPECT_EQ(bpp::parse_android_user_id("1234567"), 0);

    petit::common::set_managed_runtime_env({{"PETIT_GAME_USER_ID", "999"}});
    EXPECT_EQ(bpp::resolve_game_user_id(), 999);
    const std::string cmd_u999 = bpp::build_privileged_extract_uid_command("com.miHoYo.Planet");
    EXPECT_TRUE(cmd_u999.find("/data/user/999/com.miHoYo.Planet/shared_prefs/mihoyo_sdk_preference.xml") !=
                std::string::npos);
    EXPECT_TRUE(cmd_u999.find("/data/user/0/") == std::string::npos);

    petit::common::set_managed_runtime_env({{"PETIT_GAME_USER_ID", "bad;uid"}});
    EXPECT_EQ(bpp::resolve_game_user_id(), 0);
    const std::string cmd_u0 = bpp::build_privileged_extract_uid_command("com.miHoYo.Planet");
    EXPECT_TRUE(cmd_u0.find("/data/user/0/com.miHoYo.Planet/shared_prefs/mihoyo_sdk_preference.xml") !=
                std::string::npos);

    // 4. 纯 Shizuku（非 Root 且无 su 二进制）诊断文案严禁误报 "su 失败"，须清晰区分权限与通道。
    const std::string shizuku_msg = bpp::format_privileged_sync_unavailable_reason(false, false);
    EXPECT_TRUE(shizuku_msg.find("su 失败") == std::string::npos);
    EXPECT_TRUE(shizuku_msg.find("Shizuku") != std::string::npos);
    const std::string root_msg = bpp::format_privileged_sync_unavailable_reason(true, false);
    EXPECT_TRUE(root_msg.find("Root") != std::string::npos);
    EXPECT_TRUE(root_msg.find("su 失败") == std::string::npos);
}
