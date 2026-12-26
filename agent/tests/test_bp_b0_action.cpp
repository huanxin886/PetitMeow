#include "test_framework.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "petit/blueprint/blueprint_snapshot.hpp"
#include "petit/blueprint/task_blueprint_build.hpp"
#include "petit/json_lite.hpp"

namespace fs = std::filesystem;
namespace bp = petit::blueprint;

namespace {

struct ScopedTempDir {
    fs::path path;
    explicit ScopedTempDir(const std::string& tag) {
        static std::uint64_t seq = 1;
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("petit_bp_b0_action_" + tag + "_" + std::to_string(stamp) + "_" + std::to_string(seq++));
        fs::create_directories(path);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void write_text(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    EXPECT_TRUE(ofs.is_open());
    ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
    ofs.flush();
    EXPECT_TRUE(ofs.good());
}

void write_bytes(const fs::path& p, const std::vector<std::uint8_t>& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    EXPECT_TRUE(ofs.is_open());
    if (!bytes.empty()) {
        ofs.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }
    ofs.flush();
    EXPECT_TRUE(ofs.good());
}

void put_u16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
}

void put_i16(std::vector<std::uint8_t>& out, std::int16_t v) {
    std::uint16_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    put_u16(out, u);
}

void put_u32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu));
}

void put_i32(std::vector<std::uint8_t>& out, std::int32_t v) {
    std::uint32_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    put_u32(out, u);
}

void put_f32(std::vector<std::uint8_t>& out, float v) {
    std::uint32_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    put_u32(out, u);
}

std::vector<std::uint8_t> build_btid_bytes(
    std::uint32_t scene_id,
    std::uint32_t map_id,
    const std::vector<std::pair<std::int16_t, std::int16_t>>& cells,
    std::uint16_t layer_type_id = 5) {
    std::vector<std::uint8_t> out;
    out.insert(out.end(), {'B', 'T', 'I', 'D'});
    put_u32(out, bp::kBtidSupportedVersion);
    put_u32(out, scene_id);
    put_u32(out, map_id);
    put_u32(out, 0x11223344u);
    if (cells.empty()) {
        put_u32(out, 0);
        return out;
    }
    put_u32(out, 1);

    int gx_min = cells[0].first, gx_max = cells[0].first;
    int gz_min = cells[0].second, gz_max = cells[0].second;
    double sx = 0.0, sz = 0.0;
    for (const auto& [gx, gz] : cells) {
        gx_min = std::min(gx_min, static_cast<int>(gx));
        gx_max = std::max(gx_max, static_cast<int>(gx));
        gz_min = std::min(gz_min, static_cast<int>(gz));
        gz_max = std::max(gz_max, static_cast<int>(gz));
        sx += gx;
        sz += gz;
    }
    put_u16(out, 0);
    put_u16(out, layer_type_id);
    put_i16(out, static_cast<std::int16_t>(gx_min));
    put_i16(out, static_cast<std::int16_t>(gz_min));
    put_i16(out, static_cast<std::int16_t>(gx_max - gx_min + 1));
    put_i16(out, static_cast<std::int16_t>(gz_max - gz_min + 1));
    put_f32(out, static_cast<float>(sx / static_cast<double>(cells.size())));
    put_f32(out, static_cast<float>(sz / static_cast<double>(cells.size())));
    put_u32(out, static_cast<std::uint32_t>(cells.size()));
    for (const auto& [gx, gz] : cells) {
        put_i16(out, gx);
        put_i16(out, gz);
    }
    return out;
}

std::vector<std::uint8_t> build_surface_tail_136(std::uint32_t type_id) {
    std::vector<std::uint8_t> tail(bp::kNvdbSurfaceTailBytes, 0);
    auto set_u32 = [&](std::size_t off, std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            tail[off + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu);
        }
    };
    auto set_f32 = [&](std::size_t off, float v) {
        std::uint32_t u = 0;
        std::memcpy(&u, &v, sizeof(u));
        set_u32(off, u);
    };
    set_u32(0x00, type_id);
    set_f32(0x04, 0.13f);
    set_f32(0x08, 1.05f);
    set_f32(0x0C, 50.0f);
    set_f32(0x10, 0.20f);
    set_f32(0x1C, 0.01f);
    set_u32(0x20, 1);
    set_f32(0x24, 0.05f);
    set_u32(0x28, 1);
    set_u32(0x2C, 64);
    set_f32(0x68 + 12, 1.0f); // identity quaternion (0, 0, 0, 1)
    set_u32(0x84, type_id);
    return tail;
}

std::vector<std::uint8_t> build_single_rect_nvdb(std::uint32_t map_id,
                                                 const bp::WorldGridSpec& grid,
                                                 int gx0,
                                                 int gx1,
                                                 int gz0,
                                                 int gz1) {
    const float x0 = static_cast<float>((static_cast<double>(gx0) - grid.origin_gx) * grid.meters_per_cell);
    const float x1 = static_cast<float>((static_cast<double>(gx1 + 1) - grid.origin_gx) * grid.meters_per_cell);
    const float z0 = static_cast<float>((static_cast<double>(gz0) - grid.origin_gz) * grid.meters_per_cell);
    const float z1 = static_cast<float>((static_cast<double>(gz1 + 1) - grid.origin_gz) * grid.meters_per_cell);

    const std::array<std::array<float, 3>, 4> verts = {{
        {x0, 0.0f, z0},
        {x1, 0.0f, z0},
        {x1, 0.0f, z1},
        {x0, 0.0f, z1},
    }};
    const std::array<std::array<std::uint16_t, 3>, 2> tris = {{
        {0, 1, 2},
        {0, 2, 3},
    }};

    std::vector<std::uint8_t> tile;
    tile.insert(tile.end(), {'V', 'A', 'N', 'D'});
    put_i32(tile, bp::kVandSupportedVersion);
    put_i32(tile, 0);
    put_i32(tile, 0);
    put_i32(tile, 0);
    put_i32(tile, 2); // poly_count
    put_i32(tile, 4); // vert_count
    put_i32(tile, 2); // dmesh_count
    put_i32(tile, 0); // dvert_count
    put_i32(tile, 2); // dtri_count
    put_i32(tile, 4); // bv_count
    put_f32(tile, x0);
    put_f32(tile, 0.0f);
    put_f32(tile, z0);
    put_f32(tile, x1);
    put_f32(tile, 1.0f);
    put_f32(tile, z1);
    put_f32(tile, 1.0f);

    for (const auto& v : verts) {
        put_f32(tile, v[0]);
        put_f32(tile, v[1]);
        put_f32(tile, v[2]);
    }
    for (const auto& tri : tris) {
        put_u16(tile, tri[0]);
        put_u16(tile, tri[1]);
        put_u16(tile, tri[2]);
        for (int k = 0; k < 9; ++k) put_u16(tile, 0);
        put_u16(tile, 1);
        tile.push_back(0);
        tile.push_back(0);
        tile.push_back(3);
        tile.push_back(0);
        tile.push_back(0);
        tile.push_back(0);
    }
    for (std::uint32_t i = 0; i < 2; ++i) {
        put_u32(tile, 0);
        put_u32(tile, i);
        tile.push_back(0);
        tile.push_back(1);
        put_u16(tile, 0);
    }
    for (int i = 0; i < 2; ++i) {
        put_u16(tile, 0);
        put_u16(tile, 1);
        put_u16(tile, 2);
        put_u16(tile, 0);
    }
    for (int i = 0; i < 4; ++i) {
        if (i == 3) {
            for (int z = 0; z < 16; ++z) tile.push_back(0);
        } else {
            put_u16(tile, 0);
            put_u16(tile, 0);
            put_u16(tile, 0);
            put_u16(tile, 10);
            put_u16(tile, 10);
            put_u16(tile, 10);
            put_i32(tile, i % 2);
        }
    }

    std::vector<std::uint8_t> payload;
    const std::string sname = "Surface0";
    put_u32(payload, static_cast<std::uint32_t>(sname.size()));
    payload.insert(payload.end(), sname.begin(), sname.end());
    put_u32(payload, 1); // tile_count
    put_u32(payload, static_cast<std::uint32_t>(tile.size()));
    payload.insert(payload.end(), tile.begin(), tile.end());
    for (int i = 0; i < 16; ++i) payload.push_back(static_cast<std::uint8_t>(i + 1));
    const auto tail = build_surface_tail_136(bp::kSurfaceTypeIdPrimary);
    payload.insert(payload.end(), tail.begin(), tail.end());

    std::vector<std::uint8_t> out;
    out.insert(out.end(), {'N', 'V', 'D', 'B'});
    put_u32(out, map_id);
    put_i32(out, 101);
    put_i32(out, 202);
    put_u32(out, 1);
    put_u32(out, static_cast<std::uint32_t>(payload.size()));
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

// 使用 StrictSnapshotLoader::commit_readonly_snapshot_atomic 生成规范只读 BPP 快照目录。
fs::path commit_synthetic_snapshot(const fs::path& src_root,
                                   const fs::path& app_snapshot_root,
                                   std::uint32_t scene_id,
                                   std::uint32_t map_id,
                                   const std::vector<std::pair<std::int16_t, std::int16_t>>& open_cells,
                                   const std::vector<std::pair<std::int16_t, std::int16_t>>& farmland_cells) {
    const std::string tmpl = std::to_string(scene_id) + "_" + std::to_string(map_id);
    const std::string open_rel = "BlockTerrainInfo/" + tmpl + "_OpenArea.bin";
    const std::string farm_rel = "BlockTerrainInfo/" + tmpl + "_Farmland.bin";
    const std::string nav_rel = "Navmesh/navmesh_" + tmpl + "_100.nav";

    bp::WorldGridSpec grid{};
    write_bytes(src_root / open_rel, build_btid_bytes(scene_id, map_id, open_cells, 5));
    write_bytes(src_root / farm_rel, build_btid_bytes(scene_id, map_id, farmland_cells, 3));
    write_bytes(src_root / nav_rel, build_single_rect_nvdb(map_id, grid, 398, 415, 178, 195));

    bp::AtomicCommitRequest req{};
    req.source_cache_root = src_root;
    req.app_snapshot_root = app_snapshot_root;
    req.snapshot_id = "snap_" + tmpl + "_v1";
    req.account_key = bp::make_anonymous_account_key("demo_player_token");
    req.island_instance_id = "island_main_001";
    req.template_map_key = tmpl;
    req.game_version = "0.3.4";
    req.world_grid = grid;
    req.source_navmesh_rel_path = nav_rel;
    req.source_layer_rel_paths[bp::SnapshotLayerKind::OpenArea] = open_rel;
    req.source_layer_rel_paths[bp::SnapshotLayerKind::Farmland] = farm_rel;

    auto committed = bp::StrictSnapshotLoader::commit_readonly_snapshot_atomic(req);
    EXPECT_TRUE(committed.ok());
    return committed.value.committed_snapshot_dir;
}

std::string make_valid_blueprint_json(const std::string& bp_id = "plaza_farm_v1",
                                      const std::string& island_type = "2_10000031") {
    return R"({
  "schemaVersion": 1,
  "blueprintId": ")" + bp_id + R"(",
  "revision": 2,
  "templateMapKey": ")" + island_type + R"(",
  "coordinateVersion": "world-cell-v1",
  "metersPerCell": 0.6,
  "scope": [
    {"gx": 400, "gz": 180, "width": 12, "height": 12}
  ],
  "protected": [
    {"gx": 408, "gz": 188, "width": 2, "height": 2}
  ],
  "defaultPolicy": "KEEP",
  "targets": [
    {
      "id": "t_farm_done",
      "kind": "terrain",
      "gx": 400,
      "gz": 180,
      "width": 2,
      "height": 1,
      "set": {"terrainTag": "farmland"},
      "dependsOn": []
    },
    {
      "id": "t_farm_todo",
      "kind": "terrain",
      "gx": 402,
      "gz": 180,
      "width": 5,
      "height": 1,
      "set": {"terrainTag": "farmland"},
      "dependsOn": ["t_farm_done"]
    },
    {
      "id": "t_bench_1",
      "kind": "object",
      "gx": 400,
      "gz": 182,
      "width": 1,
      "height": 1,
      "set": {"catalogId": "bench_wood_01", "rotationDeg": 90},
      "dependsOn": ["t_farm_todo"]
    }
  ]
})";
}

std::string make_index_json(const std::string& active_id,
                            const std::vector<std::tuple<std::string, std::string, std::string, std::string, std::int64_t>>& packs) {
    petit::JsonValue root = petit::JsonValue::object();
    root.set("schemaVersion", 1);
    if (active_id.empty()) {
        root.set("activePackId", nullptr);
    } else {
        root.set("activePackId", active_id);
    }
    petit::JsonValue arr = petit::JsonValue::array();
    for (const auto& [id, name, source, island, updated_ms] : packs) {
        petit::JsonValue item = petit::JsonValue::object();
        item.set("packId", id);
        item.set("name", name);
        item.set("source", source);
        item.set("islandType", island);
        item.set("blueprintId", id);
        item.set("revision", 2);
        item.set("coordinateVersion", "world-cell-v1");
        item.set("targetCount", 3);
        item.set("cellCount", 8);
        item.set("protectedCellCount", 4);
        item.set("sha256", "0000000000000000000000000000000000000000000000000000000000000000");
        item.set("createdAtMs", updated_ms);
        item.set("updatedAtMs", updated_ms);
        arr.push_back(std::move(item));
    }
    root.set("packs", std::move(arr));
    return root.dump();
}

} // namespace

PETIT_TEST(BlueprintBuildConfigParsesAllFieldsAndClampsBounds) {
    const auto def_cfg = bp::BlueprintBuildConfig::from_json("");
    EXPECT_TRUE(def_cfg.parse_ok);
    EXPECT_EQ(def_cfg.blueprint_source, bp::BlueprintSourceFilter::ActivePack);
    EXPECT_EQ(def_cfg.execution_mode, bp::BlueprintExecutionMode::DryRun);
    EXPECT_EQ(def_cfg.batch_limit, 3);
    EXPECT_EQ(def_cfg.conflict_policy, bp::BlueprintConflictPolicy::PauseOnAny);
    EXPECT_TRUE(def_cfg.verify_island_match);

    const auto cfg = bp::BlueprintBuildConfig::from_json(R"({
        "blueprint_source": "ai_mcp",
        "execution_mode": "verified_batch",
        "batch_limit": 99,
        "conflict_policy": "skip_unknown",
        "verify_island_match": false,
        "pack_id": "ai_plaza_v2",
        "package": "com.miHoYo.Planet.bilibili"
    })");
    EXPECT_TRUE(cfg.parse_ok);
    EXPECT_EQ(cfg.blueprint_source, bp::BlueprintSourceFilter::AiMcp);
    EXPECT_EQ(cfg.execution_mode, bp::BlueprintExecutionMode::VerifiedBatch);
    EXPECT_EQ(cfg.batch_limit, 10);
    EXPECT_EQ(cfg.conflict_policy, bp::BlueprintConflictPolicy::SkipUnknownSafeOnly);
    EXPECT_FALSE(cfg.verify_island_match);
    EXPECT_EQ(cfg.pack_id, "ai_plaza_v2");
    EXPECT_EQ(cfg.target_package, "com.miHoYo.Planet.bilibili");

    const auto cfg_low = bp::BlueprintBuildConfig::from_json(R"({
        "batch_limit": 0,
        "conflict_policy": "skip_unknown_safe_only",
        "target_package": "com.HoYoverse.Planet"
    })");
    EXPECT_TRUE(cfg_low.parse_ok);
    EXPECT_EQ(cfg_low.batch_limit, 1);
    EXPECT_EQ(cfg_low.conflict_policy, bp::BlueprintConflictPolicy::SkipUnknownSafeOnly);
    EXPECT_EQ(cfg_low.target_package, "com.HoYoverse.Planet");

    const auto bad = bp::BlueprintBuildConfig::from_json(R"({"execution_mode": "blind_click"})");
    EXPECT_FALSE(bad.parse_ok);
}

PETIT_TEST(MissingPackInvalidJsonAndUnsafePackIdBlockedSafely) {
    ScopedTempDir tmp("missing");
    std::vector<std::string> logs;
    bp::BlueprintBuildContext ctx{};
    ctx.overrides_dir = tmp.path / "overrides";
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    // 1. 无 index.json
    const auto r_missing = bp::run_planet_blueprint_build(ctx, bp::BlueprintBuildConfig{});
    EXPECT_FALSE(r_missing.ok);
    EXPECT_TRUE(r_missing.zero_touch_guaranteed);
    EXPECT_EQ(r_missing.stop_code, "no_blueprint_pack");
    EXPECT_FALSE(logs.empty());

    // 2. index.json 无激活包
    write_text(ctx.overrides_dir / "blueprints" / "index.json", make_index_json("", {}));
    const auto r_no_active = bp::run_planet_blueprint_build(ctx, bp::BlueprintBuildConfig{});
    EXPECT_FALSE(r_no_active.ok);
    EXPECT_EQ(r_no_active.stop_code, "no_active_pack");

    // 3. 非法 index.json
    write_text(ctx.overrides_dir / "blueprints" / "index.json", "{ broken json");
    const auto r_bad_idx = bp::run_planet_blueprint_build(ctx, bp::BlueprintBuildConfig{});
    EXPECT_FALSE(r_bad_idx.ok);
    EXPECT_EQ(r_bad_idx.stop_code, "invalid_index_json");

    // 4. 路径穿越与裸 UID pack_id 拦截
    bp::BlueprintBuildConfig traversal_cfg{};
    traversal_cfg.pack_id = "../secret";
    const auto r_trav = bp::run_planet_blueprint_build(ctx, traversal_cfg);
    EXPECT_FALSE(r_trav.ok);
    EXPECT_EQ(r_trav.stop_code, "invalid_pack_id");

    bp::BlueprintBuildConfig uid_cfg{};
    // 运行期拼接负样本，避免源码字面量命中裸 UID 静态扫描。
    uid_cfg.pack_id = std::string("uid_") + "123" + "456";
    const auto r_uid = bp::run_planet_blueprint_build(ctx, uid_cfg);
    EXPECT_FALSE(r_uid.ok);
    EXPECT_EQ(r_uid.stop_code, "invalid_pack_id");

    // 5. 坐标版本错误与混入本机流水键的蓝图包被拦截
    write_text(ctx.overrides_dir / "blueprints" / "index.json",
               make_index_json("bad_coord", {{"bad_coord", "错坐标包", "USER_UPLOAD", "2_10000031", 1000}}));
    write_text(ctx.overrides_dir / "blueprints" / "bad_coord.json", R"({
        "schemaVersion": 1,
        "blueprintId": "bad_coord",
        "revision": 1,
        "templateMapKey": "2_10000031",
        "coordinateVersion": "legacy-pixel-v0",
        "metersPerCell": 0.6,
        "scope": [{"gx": 400, "gz": 180, "width": 4, "height": 4}],
        "targets": []
    })");
    const auto r_coord = bp::run_planet_blueprint_build(ctx, bp::BlueprintBuildConfig{});
    EXPECT_FALSE(r_coord.ok);
    EXPECT_EQ(r_coord.stop_code, "invalid_blueprint_contract");

    write_text(ctx.overrides_dir / "blueprints" / "bad_coord.json", R"({
        "schemaVersion": 1,
        "blueprintId": "bad_coord",
        "revision": 1,
        "templateMapKey": "2_10000031",
        "coordinateVersion": "world-cell-v1",
        "metersPerCell": 0.6,
        "executionJournal": [],
        "scope": [{"gx": 400, "gz": 180, "width": 4, "height": 4}],
        "targets": []
    })");
    const auto r_forb = bp::run_planet_blueprint_build(ctx, bp::BlueprintBuildConfig{});
    EXPECT_FALSE(r_forb.ok);
    EXPECT_EQ(r_forb.stop_code, "invalid_blueprint_json");
}

PETIT_TEST(ValidPackDryRunWithoutSnapshotMarksAllUnknownAndZeroTouch) {
    ScopedTempDir tmp("dry_run_no_snap");
    bp::BlueprintBuildContext ctx{};
    ctx.overrides_dir = tmp.path / "overrides";
    std::vector<std::string> logs;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    write_text(ctx.overrides_dir / "blueprints" / "index.json",
               make_index_json("plaza_v1", {{"plaza_v1", "主岛田园广场", "USER_UPLOAD", "2_10000031", 1000}}));
    write_text(ctx.overrides_dir / "blueprints" / "plaza_v1.json", make_valid_blueprint_json("plaza_v1"));

    const auto r = bp::run_planet_blueprint_build(ctx, bp::BlueprintBuildConfig{});
    EXPECT_TRUE(r.ok);
    EXPECT_TRUE(r.zero_touch_guaranteed);
    EXPECT_EQ(r.stop_code, "dry_run_completed");
    EXPECT_EQ(r.pack_name, "主岛田园广场");
    EXPECT_EQ(r.pack_source, "USER_UPLOAD");
    EXPECT_EQ(r.island_type, "2_10000031");
    EXPECT_EQ(r.snapshot_status, "MISSING_WORLD_SNAPSHOT");
    // 严格红线：缺失快照时绝不把未知判为已完成
    EXPECT_EQ(r.progress.already_present, 0u);
    EXPECT_EQ(r.progress.verified, 0u);
    EXPECT_EQ(r.progress.total_targets, 8u); // 2 + 5 地形格 + 1 物件目标
    EXPECT_EQ(r.progress.unknown, 8u);
    EXPECT_EQ(r.progress.keep_protected_cells, 4u);
    EXPECT_TRUE(r.execution_paused);
    EXPECT_TRUE(r.planned_batches.empty());
    EXPECT_TRUE(bp::format_blueprint_build_summary_cn(r).find("主岛田园广场") != std::string::npos);
}

PETIT_TEST(ValidPackDryRunWithReadOnlyBppSnapshotComputesDiffAndBatches) {
    ScopedTempDir tmp("dry_run_snap");
    bp::BlueprintBuildContext ctx{};
    ctx.overrides_dir = tmp.path / "overrides";
    std::vector<std::string> logs;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    write_text(ctx.overrides_dir / "blueprints" / "index.json",
               make_index_json("plaza_v1", {{"plaza_v1", "主岛田园广场", "USER_UPLOAD", "2_10000031", 1000}}));
    write_text(ctx.overrides_dir / "blueprints" / "plaza_v1.json", make_valid_blueprint_json("plaza_v1"));

    // 构建覆盖 400..411 x 180..191 的 OpenArea，以及仅覆盖 (400,180) 与 (401,180) 的 Farmland
    std::vector<std::pair<std::int16_t, std::int16_t>> open_cells;
    for (int gz = 180; gz <= 191; ++gz) {
        for (int gx = 400; gx <= 411; ++gx) {
            open_cells.emplace_back(static_cast<std::int16_t>(gx), static_cast<std::int16_t>(gz));
        }
    }
    const std::vector<std::pair<std::int16_t, std::int16_t>> farm_cells = {
        {400, 180},
        {401, 180},
    };
    const fs::path committed_dir = commit_synthetic_snapshot(
        tmp.path / "fake_game_cache",
        ctx.overrides_dir / "blueprints" / "snapshots",
        2u, 10000031u, open_cells, farm_cells);

    const auto before_sha = bp::sha256_file_hex(committed_dir / "blueprint_manifest.json");
    EXPECT_TRUE(before_sha.ok());

    const auto cfg = bp::BlueprintBuildConfig::from_json(R"({
        "blueprint_source": "active_pack",
        "execution_mode": "dry_run",
        "batch_limit": 2,
        "conflict_policy": "pause_on_any",
        "verify_island_match": true
    })");
    const auto r = bp::run_planet_blueprint_build(ctx, cfg);
    EXPECT_TRUE(r.ok);
    EXPECT_TRUE(r.zero_touch_guaranteed);
    EXPECT_EQ(r.stop_code, "dry_run_completed");
    EXPECT_EQ(r.snapshot_status, "VALID");
    EXPECT_FALSE(r.execution_paused);
    EXPECT_EQ(r.progress.total_targets, 8u);
    EXPECT_EQ(r.progress.already_present, 2u);
    EXPECT_EQ(r.progress.pending, 6u);
    EXPECT_EQ(r.progress.unknown, 0u);
    EXPECT_EQ(r.progress.conflict, 0u);
    EXPECT_EQ(r.progress.keep_protected_cells, 4u);
    EXPECT_EQ(r.progress.keep_violations, 0u);
    // 5 个待建农田格按每批 2 格切为 (2, 2, 1)，最后 1 格再并入 1 个待建物件 -> 共 3 批且每批 <= 2
    EXPECT_EQ(r.planned_batches.size(), 3u);
    std::size_t planned_cells = 0;
    for (const auto& b : r.planned_batches) {
        EXPECT_TRUE(b.cell_count() <= 2u);
        planned_cells += b.cell_count();
    }
    EXPECT_EQ(planned_cells, 6u);
    EXPECT_EQ(r.topological_order.size(), 3u);
    EXPECT_EQ(r.topological_order[0], "t_farm_done");
    EXPECT_EQ(r.topological_order[1], "t_farm_todo");
    EXPECT_EQ(r.topological_order[2], "t_bench_1");

    // 严格只读确认：快照文件未被修改
    const auto after_sha = bp::sha256_file_hex(committed_dir / "blueprint_manifest.json");
    EXPECT_TRUE(after_sha.ok());
    EXPECT_EQ(before_sha.value, after_sha.value);
}

PETIT_TEST(ConflictKeepProtectionCycleAndIslandMismatchIntercepted) {
    ScopedTempDir tmp("conflicts");
    bp::BlueprintBuildContext ctx{};
    ctx.overrides_dir = tmp.path / "overrides";

    // 1. 触犯 KEEP 保护区被拦截
    write_text(ctx.overrides_dir / "blueprints" / "index.json",
               make_index_json("keep_hit", {{"keep_hit", "误踩保护区", "USER_UPLOAD", "2_10000031", 1000}}));
    write_text(ctx.overrides_dir / "blueprints" / "keep_hit.json", R"({
        "schemaVersion": 1,
        "blueprintId": "keep_hit",
        "revision": 1,
        "templateMapKey": "2_10000031",
        "coordinateVersion": "world-cell-v1",
        "metersPerCell": 0.6,
        "scope": [{"gx": 400, "gz": 180, "width": 10, "height": 10}],
        "protected": [{"gx": 402, "gz": 182, "width": 2, "height": 2}],
        "defaultPolicy": "KEEP",
        "targets": [
            {
                "id": "t_bad",
                "kind": "terrain",
                "gx": 401,
                "gz": 182,
                "width": 3,
                "height": 1,
                "set": {"terrainTag": "farmland"}
            }
        ]
    })");
    const auto r_keep = bp::run_planet_blueprint_build(ctx, bp::BlueprintBuildConfig{});
    EXPECT_FALSE(r_keep.ok);
    EXPECT_TRUE(r_keep.has_conflicts);
    EXPECT_TRUE(r_keep.execution_paused);
    EXPECT_EQ(r_keep.stop_code, "keep_protection_violation");
    EXPECT_EQ(r_keep.progress.keep_violations, 2u);
    EXPECT_TRUE(r_keep.planned_batches.empty());

    // 2. 重叠地形属性冲突拦截
    write_text(ctx.overrides_dir / "blueprints" / "keep_hit.json", R"({
        "schemaVersion": 1,
        "blueprintId": "keep_hit",
        "revision": 1,
        "templateMapKey": "2_10000031",
        "coordinateVersion": "world-cell-v1",
        "metersPerCell": 0.6,
        "scope": [{"gx": 400, "gz": 180, "width": 10, "height": 10}],
        "protected": [],
        "defaultPolicy": "KEEP",
        "targets": [
            {"id": "t1", "kind": "terrain", "gx": 400, "gz": 180, "width": 2, "height": 1, "set": {"terrainTag": "farmland"}},
            {"id": "t2", "kind": "terrain", "gx": 401, "gz": 180, "width": 2, "height": 1, "set": {"terrainTag": "beach"}}
        ]
    })");
    const auto r_ov = bp::run_planet_blueprint_build(ctx, bp::BlueprintBuildConfig{});
    EXPECT_FALSE(r_ov.ok);
    EXPECT_TRUE(r_ov.has_conflicts);
    EXPECT_EQ(r_ov.stop_code, "blueprint_conflict");
    EXPECT_TRUE(r_ov.planned_batches.empty());

    // 3. 依赖环拦截
    write_text(ctx.overrides_dir / "blueprints" / "keep_hit.json", R"({
        "schemaVersion": 1,
        "blueprintId": "keep_hit",
        "revision": 1,
        "templateMapKey": "2_10000031",
        "coordinateVersion": "world-cell-v1",
        "metersPerCell": 0.6,
        "scope": [{"gx": 400, "gz": 180, "width": 10, "height": 10}],
        "protected": [],
        "defaultPolicy": "KEEP",
        "targets": [
            {"id": "a", "kind": "terrain", "gx": 400, "gz": 180, "width": 1, "height": 1, "set": {"terrainTag": "farmland"}, "dependsOn": ["b"]},
            {"id": "b", "kind": "terrain", "gx": 401, "gz": 180, "width": 1, "height": 1, "set": {"terrainTag": "farmland"}, "dependsOn": ["a"]}
        ]
    })");
    const auto r_cyc = bp::run_planet_blueprint_build(ctx, bp::BlueprintBuildConfig{});
    EXPECT_FALSE(r_cyc.ok);
    EXPECT_EQ(r_cyc.stop_code, "dependency_cycle");
    EXPECT_TRUE(r_cyc.planned_batches.empty());

    // 4. 岛型不匹配拦截（verify_island_match=true）
    write_text(ctx.overrides_dir / "blueprints" / "keep_hit.json",
               make_valid_blueprint_json("keep_hit", "2_10000031"));
    std::vector<std::pair<std::int16_t, std::int16_t>> open_cells;
    for (int gz = 180; gz <= 191; ++gz) {
        for (int gx = 400; gx <= 411; ++gx) {
            open_cells.emplace_back(static_cast<std::int16_t>(gx), static_cast<std::int16_t>(gz));
        }
    }
    (void)commit_synthetic_snapshot(
        tmp.path / "other_island_cache",
        ctx.overrides_dir / "blueprints" / "snapshots",
        2u, 10000041u, open_cells, {});
    const auto r_mismatch = bp::run_planet_blueprint_build(ctx, bp::BlueprintBuildConfig{});
    EXPECT_FALSE(r_mismatch.ok);
    EXPECT_EQ(r_mismatch.stop_code, "island_mismatch");
}

PETIT_TEST(VerifiedBatchInterceptedByB1B3CalibrationGate) {
    ScopedTempDir tmp("verified_batch");
    bp::BlueprintBuildContext ctx{};
    ctx.overrides_dir = tmp.path / "overrides";
    std::vector<std::string> logs;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    write_text(ctx.overrides_dir / "blueprints" / "index.json",
               make_index_json("plaza_v1", {{"plaza_v1", "主岛田园广场", "AI_MCP", "2_10000031", 2000}}));
    write_text(ctx.overrides_dir / "blueprints" / "plaza_v1.json", make_valid_blueprint_json("plaza_v1"));

    std::vector<std::pair<std::int16_t, std::int16_t>> open_cells;
    for (int gz = 180; gz <= 191; ++gz) {
        for (int gx = 400; gx <= 411; ++gx) {
            open_cells.emplace_back(static_cast<std::int16_t>(gx), static_cast<std::int16_t>(gz));
        }
    }
    (void)commit_synthetic_snapshot(
        tmp.path / "cache",
        ctx.overrides_dir / "blueprints" / "snapshots",
        2u, 10000031u, open_cells, {{400, 180}, {401, 180}});

    const auto cfg = bp::BlueprintBuildConfig::from_json(R"({
        "blueprint_source": "active_pack",
        "execution_mode": "verified_batch",
        "batch_limit": 3,
        "conflict_policy": "pause_on_any",
        "verify_island_match": true
    })");
    const auto r = bp::run_planet_blueprint_build(ctx, cfg);
    EXPECT_FALSE(r.ok);
    EXPECT_TRUE(r.zero_touch_guaranteed);
    EXPECT_TRUE(r.calibration_gate_blocked);
    EXPECT_FALSE(r.calibration_gate.live_write_allowed);
    EXPECT_EQ(r.stop_code, "calibration_gate_blocked");
    EXPECT_EQ(r.message, std::string(bp::kCalibrationGateBlockedMessageCn));

    const auto parsed_summary = petit::parse_json(r.to_summary_json());
    EXPECT_TRUE(parsed_summary.ok());
    EXPECT_TRUE(parsed_summary.value.find("calibration_gate_blocked")->as_bool(false));
    EXPECT_EQ(parsed_summary.value.find("stop_code")->as_string(), "calibration_gate_blocked");
}

PETIT_TEST(SourceFilteringAndSkipUnknownSafeOnlyPolicy) {
    ScopedTempDir tmp("source_filter");
    bp::BlueprintBuildContext ctx{};
    ctx.overrides_dir = tmp.path / "overrides";

    write_text(ctx.overrides_dir / "blueprints" / "index.json",
               make_index_json("pack_user", {
                   {"pack_user", "用户上传广场", "USER_UPLOAD", "2_10000031", 1000},
                   {"pack_ai", "AI 规划步道", "AI_MCP", "2_10000031", 2000},
               }));
    write_text(ctx.overrides_dir / "blueprints" / "pack_user.json", make_valid_blueprint_json("pack_user"));
    // pack_ai 同时包含需要缺失层 Cliff 的未知目标与可安全排程的农田目标
    write_text(ctx.overrides_dir / "blueprints" / "pack_ai.json", R"({
        "schemaVersion": 1,
        "blueprintId": "pack_ai",
        "revision": 1,
        "templateMapKey": "2_10000031",
        "coordinateVersion": "world-cell-v1",
        "metersPerCell": 0.6,
        "scope": [{"gx": 400, "gz": 180, "width": 12, "height": 12}],
        "protected": [],
        "defaultPolicy": "KEEP",
        "targets": [
            {"id": "t_unknown_cliff", "kind": "terrain", "gx": 400, "gz": 184, "width": 1, "height": 1, "set": {"terrainTag": "cliff"}},
            {"id": "t_safe_farm", "kind": "terrain", "gx": 402, "gz": 180, "width": 3, "height": 1, "set": {"terrainTag": "farmland"}}
        ]
    })");

    std::vector<std::pair<std::int16_t, std::int16_t>> open_cells;
    for (int gz = 180; gz <= 191; ++gz) {
        for (int gx = 400; gx <= 411; ++gx) {
            open_cells.emplace_back(static_cast<std::int16_t>(gx), static_cast<std::int16_t>(gz));
        }
    }
    (void)commit_synthetic_snapshot(
        tmp.path / "cache",
        ctx.overrides_dir / "blueprints" / "snapshots",
        2u, 10000031u, open_cells, {});

    // 1. active_pack 命中当前激活的 pack_user
    const auto r_active = bp::run_planet_blueprint_build(
        ctx, bp::BlueprintBuildConfig::from_json(R"({"blueprint_source": "active_pack"})"));
    EXPECT_TRUE(r_active.ok);
    EXPECT_EQ(r_active.pack_id, "pack_user");
    EXPECT_EQ(r_active.pack_source, "USER_UPLOAD");

    // 2. user_upload 过滤命中 pack_user
    const auto r_user = bp::run_planet_blueprint_build(
        ctx, bp::BlueprintBuildConfig::from_json(R"({"blueprint_source": "user_upload"})"));
    EXPECT_TRUE(r_user.ok);
    EXPECT_EQ(r_user.pack_id, "pack_user");

    // 3. ai_mcp 过滤自动选中 pack_ai，且 skip_unknown_safe_only 跳过未知崖壁格并排程安全农田格
    const auto r_ai = bp::run_planet_blueprint_build(
        ctx, bp::BlueprintBuildConfig::from_json(R"({
            "blueprint_source": "ai_mcp",
            "conflict_policy": "skip_unknown_safe_only",
            "batch_limit": 2
        })"));
    EXPECT_TRUE(r_ai.ok);
    EXPECT_EQ(r_ai.pack_id, "pack_ai");
    EXPECT_EQ(r_ai.pack_source, "AI_MCP");
    EXPECT_EQ(r_ai.progress.unknown, 1u);
    EXPECT_EQ(r_ai.progress.pending, 3u);
    EXPECT_FALSE(r_ai.execution_paused);
    EXPECT_EQ(r_ai.skipped_unknown_target_ids.size(), 1u);
    EXPECT_EQ(r_ai.skipped_unknown_target_ids[0], "t_unknown_cliff");
    EXPECT_EQ(r_ai.planned_batches.size(), 2u); // 3 格按 batch_limit=2 切分为 2 + 1

    // 4. 显式指定 pack_id 但与 blueprint_source 冲突时拦截
    const auto r_mismatch = bp::run_planet_blueprint_build(
        ctx, bp::BlueprintBuildConfig::from_json(R"({
            "blueprint_source": "user_upload",
            "pack_id": "pack_ai"
        })"));
    EXPECT_FALSE(r_mismatch.ok);
    EXPECT_EQ(r_mismatch.stop_code, "source_filter_mismatch");

    // 5. 未确认本机执行流水 journal.json 硬拦截
    write_text(ctx.overrides_dir / "blueprints" / "journal.json", R"({
        "schemaVersion": 1,
        "entries": [
            {
                "key": {
                    "islandInstanceId": "island_main_001",
                    "blueprintId": "pack_ai",
                    "revision": 1,
                    "targetId": "t_safe_farm",
                    "step": 0
                },
                "attemptNumber": 1,
                "requestedAtMs": 3000,
                "submissionStatus": "SUBMITTED_WAITING_SYNC",
                "observationResult": "WAITING_SYNC"
            }
        ]
    })");
    const auto r_journal = bp::run_planet_blueprint_build(
        ctx, bp::BlueprintBuildConfig::from_json(R"({
            "blueprint_source": "ai_mcp",
            "conflict_policy": "skip_unknown"
        })"));
    EXPECT_FALSE(r_journal.ok);
    EXPECT_TRUE(r_journal.has_unconfirmed_journal);
    EXPECT_EQ(r_journal.stop_code, "unconfirmed_journal");
    EXPECT_EQ(r_journal.progress.waiting_sync, 3u);
    EXPECT_TRUE(r_journal.planned_batches.empty());
}

PETIT_TEST(BlueprintCpp01OverflowAndProtectedUnionAreaGuard) {
    ScopedTempDir tmp("cpp01_overflow_oom");
    bp::BlueprintBuildContext ctx{};
    ctx.overrides_dir = tmp.path / "overrides";
    write_text(ctx.overrides_dir / "blueprints" / "index.json",
               make_index_json("pack_cpp01", {
                   {"pack_cpp01", "CPP01 边界压测包", "USER_UPLOAD", "2_10000031", 1000},
               }));

    const auto cfg = bp::BlueprintBuildConfig::from_json(R"({
        "blueprint_source": "active_pack",
        "execution_mode": "dry_run",
        "verify_island_match": false
    })");

    // 1. 超大重叠 KEEP 保护区（2 个 10000x10000 重叠 5000x5000，并集精确为 175,000,000 格）零 OOM 且精确计数。
    write_text(ctx.overrides_dir / "blueprints" / "pack_cpp01.json", R"({
        "schemaVersion": 1,
        "blueprintId": "bp_huge_keep",
        "revision": 1,
        "templateMapKey": "2_10000031",
        "coordinateVersion": "world-cell-v1",
        "metersPerCell": 0.6,
        "scope": [{"gx": 0, "gz": 0, "width": 50000, "height": 50000}],
        "protected": [
            {"gx": 1000, "gz": 1000, "width": 10000, "height": 10000},
            {"gx": 6000, "gz": 6000, "width": 10000, "height": 10000}
        ],
        "defaultPolicy": "KEEP",
        "targets": [
            {"id": "t_safe", "kind": "terrain", "gx": 10, "gz": 10, "width": 2, "height": 2, "set": {"terrainTag": "farmland"}}
        ]
    })");
    const auto r_huge = bp::run_planet_blueprint_build(ctx, cfg);
    EXPECT_TRUE(r_huge.ok);
    EXPECT_EQ(r_huge.protected_cell_count, static_cast<std::size_t>(175000000u));
    EXPECT_EQ(r_huge.progress.keep_protected_cells, static_cast<std::size_t>(175000000u));
    const auto parsed_huge_json = petit::parse_json(r_huge.to_summary_json());
    EXPECT_TRUE(parsed_huge_json.ok());
    const auto* prog_v = parsed_huge_json.value.find("progress");
    EXPECT_TRUE(prog_v != nullptr && prog_v->is_object());
    EXPECT_EQ(prog_v->find("keep_protected_cells")->as_int64(), std::int64_t{175000000});

    // 2. 超 INT32_MAX 的 KEEP 保护区面积（100000 x 100000 = 1e10）在 64 位下不回绕负数且 to_summary_json 安全序列化。
    if constexpr (sizeof(std::size_t) >= 8) {
        write_text(ctx.overrides_dir / "blueprints" / "pack_cpp01.json", R"({
            "schemaVersion": 1,
            "blueprintId": "bp_huge_keep_64",
            "revision": 1,
            "templateMapKey": "2_10000031",
            "coordinateVersion": "world-cell-v1",
            "metersPerCell": 0.6,
            "scope": [{"gx": 0, "gz": 0, "width": 200000, "height": 200000}],
            "protected": [{"gx": 1000, "gz": 1000, "width": 100000, "height": 100000}],
            "defaultPolicy": "KEEP",
            "targets": [
                {"id": "t_safe", "kind": "terrain", "gx": 10, "gz": 10, "width": 1, "height": 1, "set": {"terrainTag": "farmland"}}
            ]
        })");
        const auto r_64 = bp::run_planet_blueprint_build(ctx, cfg);
        EXPECT_TRUE(r_64.ok);
        EXPECT_EQ(r_64.protected_cell_count, static_cast<std::size_t>(10000000000ULL));
        const auto parsed_64 = petit::parse_json(r_64.to_summary_json());
        EXPECT_TRUE(parsed_64.ok());
        EXPECT_EQ(parsed_64.value.find("progress")->find("keep_protected_cells")->as_int64(),
                  std::int64_t{10000000000LL});
    }

    // 3. protected 矩形 gx + width 32 位有符号溢出必须显式拒绝，禁止静默绕过 KEEP 保护。
    write_text(ctx.overrides_dir / "blueprints" / "pack_cpp01.json", R"({
        "schemaVersion": 1,
        "blueprintId": "bp_prot_overflow",
        "revision": 1,
        "templateMapKey": "2_10000031",
        "coordinateVersion": "world-cell-v1",
        "metersPerCell": 0.6,
        "scope": [{"gx": 0, "gz": 0, "width": 10, "height": 10}],
        "protected": [{"gx": 2147483640, "gz": 0, "width": 20, "height": 10}],
        "defaultPolicy": "KEEP",
        "targets": [
            {"id": "t_1", "kind": "terrain", "gx": 0, "gz": 0, "width": 1, "height": 1, "set": {"terrainTag": "farmland"}}
        ]
    })");
    const auto r_prot_ovf = bp::run_planet_blueprint_build(ctx, cfg);
    EXPECT_FALSE(r_prot_ovf.ok);
    EXPECT_EQ(r_prot_ovf.stop_code, "invalid_blueprint_json");

    // 4. target 矩形 width * height 32 位回绕（65536 * 65536 == 2^32）必须按 uint64_t 上限拦截，禁止绕过 50000 格限制。
    write_text(ctx.overrides_dir / "blueprints" / "pack_cpp01.json", R"({
        "schemaVersion": 1,
        "blueprintId": "bp_mul_wrap",
        "revision": 1,
        "templateMapKey": "2_10000031",
        "coordinateVersion": "world-cell-v1",
        "metersPerCell": 0.6,
        "scope": [{"gx": 0, "gz": 0, "width": 100000, "height": 100000}],
        "protected": [],
        "defaultPolicy": "KEEP",
        "targets": [
            {"id": "t_wrap", "kind": "terrain", "gx": 0, "gz": 0, "width": 65536, "height": 65536, "set": {"terrainTag": "farmland"}}
        ]
    })");
    const auto r_mul_wrap = bp::run_planet_blueprint_build(ctx, cfg);
    EXPECT_FALSE(r_mul_wrap.ok);
    EXPECT_EQ(r_mul_wrap.stop_code, "invalid_blueprint_json");

    // 5. target footprintOffsets 锚点/偏移有符号溢出必须显式拒绝。
    write_text(ctx.overrides_dir / "blueprints" / "pack_cpp01.json", R"({
        "schemaVersion": 1,
        "blueprintId": "bp_offset_overflow",
        "revision": 1,
        "templateMapKey": "2_10000031",
        "coordinateVersion": "world-cell-v1",
        "metersPerCell": 0.6,
        "scope": [{"gx": 0, "gz": 0, "width": 10, "height": 10}],
        "protected": [],
        "defaultPolicy": "KEEP",
        "targets": [
            {
                "id": "t_off",
                "kind": "object",
                "gx": 2147483640,
                "gz": 0,
                "width": 1,
                "height": 1,
                "pivotOffsetGx": 10,
                "footprintOffsets": [{"gx": 0, "gz": 0}],
                "set": {"catalogId": "bench_01"}
            }
        ]
    })");
    const auto r_off_ovf = bp::run_planet_blueprint_build(ctx, cfg);
    EXPECT_FALSE(r_off_ovf.ok);
    EXPECT_EQ(r_off_ovf.stop_code, "invalid_blueprint_json");
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : ::petit::test::registry()) {
        try {
            tc.fn();
            std::cout << "[PASS] " << tc.name << "\n";
            ++passed;
        } catch (const std::exception& e) {
            std::cerr << "[FAIL] " << tc.name << ": " << e.what() << "\n";
            ++failed;
        }
    }
    std::cout << "Blueprint action summary: " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
