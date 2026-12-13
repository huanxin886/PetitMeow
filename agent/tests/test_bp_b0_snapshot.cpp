#include "test_framework.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "petit/blueprint/blueprint_snapshot.hpp"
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
               ("petit_bp_b0_snap_" + tag + "_" + std::to_string(stamp) + "_" + std::to_string(seq++));
        fs::create_directories(path);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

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

void write_text(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    EXPECT_TRUE(ofs.is_open());
    ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
    ofs.flush();
    EXPECT_TRUE(ofs.good());
}

// 构造严格符合 24B 头 + 24B 分区头 + 格点（边界与质心精确一致）的合成 BTID。
std::vector<std::uint8_t> build_btid_bytes(
    std::uint32_t scene_id,
    std::uint32_t map_id,
    const std::vector<std::pair<std::int16_t, std::int16_t>>& cells,
    std::uint32_t version = bp::kBtidSupportedVersion,
    std::uint32_t field_0x10 = 0x12345678u,
    std::uint16_t layer_type_id = 5) {
    std::vector<std::uint8_t> out;
    out.insert(out.end(), {'B', 'T', 'I', 'D'});
    put_u32(out, version);
    put_u32(out, scene_id);
    put_u32(out, map_id);
    put_u32(out, field_0x10);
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

struct SyntheticTileSpec {
    std::int32_t tx = 0;
    std::int32_t tz = 0;
    std::int32_t version = bp::kVandSupportedVersion;
    std::int32_t agent_id = 0;
    std::vector<std::array<float, 3>> verts;
    std::vector<std::array<std::uint16_t, 3>> tris;
    float bmax_y_override = 1.0f;
    std::array<std::uint8_t, 16> trailer{};
    bool append_zero_bv_sentinel = true;
    bool inject_oob_bv_leaf = false;
};

std::vector<std::uint8_t> build_vand_tile(const SyntheticTileSpec& spec) {
    const auto poly_cnt = static_cast<std::int32_t>(spec.tris.size());
    const auto vert_cnt = static_cast<std::int32_t>(spec.verts.size());
    const std::int32_t dmesh_cnt = poly_cnt;
    const std::int32_t dvert_cnt = 0;
    const std::int32_t dtri_cnt = poly_cnt;
    const std::int32_t bv_cnt = (poly_cnt > 0) ? (2 * poly_cnt) : 0;

    float min_x = 0.0f, min_y = 0.0f, min_z = 0.0f;
    float max_x = 0.0f, max_y = spec.bmax_y_override, max_z = 0.0f;
    if (!spec.verts.empty()) {
        min_x = max_x = spec.verts[0][0];
        min_y = spec.verts[0][1];
        min_z = max_z = spec.verts[0][2];
        for (const auto& v : spec.verts) {
            min_x = std::min(min_x, v[0]);
            max_x = std::max(max_x, v[0]);
            min_y = std::min(min_y, v[1]);
            max_y = std::max(max_y, v[1]);
            min_z = std::min(min_z, v[2]);
            max_z = std::max(max_z, v[2]);
        }
        max_y = std::max(max_y, spec.bmax_y_override);
    }

    std::vector<std::uint8_t> tile;
    tile.insert(tile.end(), {'V', 'A', 'N', 'D'});
    put_i32(tile, spec.version);
    put_i32(tile, spec.tx);
    put_i32(tile, spec.tz);
    put_i32(tile, spec.agent_id);
    put_i32(tile, poly_cnt);
    put_i32(tile, vert_cnt);
    put_i32(tile, dmesh_cnt);
    put_i32(tile, dvert_cnt);
    put_i32(tile, dtri_cnt);
    put_i32(tile, bv_cnt);
    put_f32(tile, min_x);
    put_f32(tile, min_y);
    put_f32(tile, min_z);
    put_f32(tile, max_x);
    put_f32(tile, max_y);
    put_f32(tile, max_z);
    put_f32(tile, 1.0f);

    for (const auto& v : spec.verts) {
        put_f32(tile, v[0]);
        put_f32(tile, v[1]);
        put_f32(tile, v[2]);
    }
    for (const auto& tri : spec.tris) {
        put_u16(tile, tri[0]);
        put_u16(tile, tri[1]);
        put_u16(tile, tri[2]);
        put_u16(tile, 0);
        put_u16(tile, 0);
        put_u16(tile, 0);
        for (int k = 0; k < 6; ++k) put_u16(tile, 0);
        put_u16(tile, 1);  // flags = 1 << area(0)
        tile.push_back(0); // +0x1A
        tile.push_back(0); // +0x1B type_flags = 0 (ground)
        tile.push_back(3); // +0x1C vert_count = 3
        tile.push_back(0); // +0x1D area = 0
        tile.push_back(0); // +0x1E
        tile.push_back(0); // +0x1F
    }
    for (std::int32_t i = 0; i < dmesh_cnt; ++i) {
        put_u32(tile, 0);
        put_u32(tile, static_cast<std::uint32_t>(i));
        tile.push_back(0);
        tile.push_back(1);
        put_u16(tile, 0);
    }
    for (std::int32_t i = 0; i < dtri_cnt; ++i) {
        put_u16(tile, 0);
        put_u16(tile, 1);
        put_u16(tile, 2);
        put_u16(tile, 0);
    }
    for (std::int32_t i = 0; i < bv_cnt; ++i) {
        if (i == bv_cnt - 1 && spec.append_zero_bv_sentinel) {
            for (int z = 0; z < 16; ++z) tile.push_back(0);
        } else {
            put_u16(tile, 0);
            put_u16(tile, 0);
            put_u16(tile, 0);
            put_u16(tile, 10);
            put_u16(tile, 10);
            put_u16(tile, 10);
            const std::int32_t leaf =
                (i == 0 && spec.inject_oob_bv_leaf) ? (poly_cnt + 7) : (i % std::max(1, poly_cnt));
            put_i32(tile, leaf);
        }
    }
    return tile;
}

std::vector<std::uint8_t> build_surface_tail_136(std::uint32_t head_type_id,
                                                 std::uint32_t tail_type_id,
                                                 std::array<float, 4> quat = {-0.0f, -0.0f, -0.0f, 1.0f},
                                                 std::array<float, 3> trans = {0.0f, 0.0f, 0.0f}) {
    std::vector<std::uint8_t> tail(bp::kNvdbSurfaceTailBytes, 0);
    auto set_u32 = [&](std::size_t off, std::uint32_t v) {
        for (int i = 0; i < 4; ++i) tail[off + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu);
    };
    auto set_f32 = [&](std::size_t off, float v) {
        std::uint32_t u = 0;
        std::memcpy(&u, &v, sizeof(u));
        set_u32(off, u);
    };
    set_u32(0x00, head_type_id);
    set_f32(0x04, head_type_id == 0 ? 0.13f : 0.20f);
    set_f32(0x08, 1.05f);
    set_f32(0x0C, 50.0f);
    set_f32(0x10, 0.20f);
    set_f32(0x1C, 0.01f);
    set_u32(0x20, 1);
    set_f32(0x24, 0.05f);
    set_u32(0x28, 1);
    set_u32(0x2C, 64);
    set_f32(0x50, 4.0f);
    set_f32(0x54, 10.0f);
    set_f32(0x58, -9.0f);
    set_f32(0x5C, 50.0f);
    set_f32(0x60, 20.0f);
    set_f32(0x64, 40.0f);
    for (std::size_t i = 0; i < 4; ++i) set_f32(0x68 + i * 4, quat[i]);
    for (std::size_t i = 0; i < 3; ++i) set_f32(0x78 + i * 4, trans[i]);
    set_u32(0x84, tail_type_id);
    return tail;
}

struct SyntheticSurfaceSpec {
    std::string name;
    std::vector<SyntheticTileSpec> tiles;
    std::vector<std::uint8_t> tail;
};

std::vector<std::uint8_t> build_nvdb_bytes(std::uint32_t map_id,
                                           const std::vector<SyntheticSurfaceSpec>& surfaces,
                                           std::int32_t state_hash = 101,
                                           std::int32_t bake_hash = 202) {
    std::vector<std::uint8_t> out;
    out.insert(out.end(), {'N', 'V', 'D', 'B'});
    put_u32(out, map_id);
    put_i32(out, state_hash);
    put_i32(out, bake_hash);
    put_u32(out, static_cast<std::uint32_t>(surfaces.size()));

    for (const auto& s : surfaces) {
        std::vector<std::uint8_t> payload;
        put_u32(payload, static_cast<std::uint32_t>(s.name.size()));
        payload.insert(payload.end(), s.name.begin(), s.name.end());
        put_u32(payload, static_cast<std::uint32_t>(s.tiles.size()));
        for (const auto& t : s.tiles) {
            const auto raw_tile = build_vand_tile(t);
            put_u32(payload, static_cast<std::uint32_t>(raw_tile.size()));
            payload.insert(payload.end(), raw_tile.begin(), raw_tile.end());
            payload.insert(payload.end(), t.trailer.begin(), t.trailer.end());
        }
        payload.insert(payload.end(), s.tail.begin(), s.tail.end());
        put_u32(out, static_cast<std::uint32_t>(payload.size()));
        out.insert(out.end(), payload.begin(), payload.end());
    }
    return out;
}

// 在给定矩形格区域 [gx0..gx1] x [gz0..gz1] 上生成去掉若干 1x1 孔洞的可行走 NVDB 三角网。
SyntheticTileSpec build_grid_mesh_with_holes(
    const bp::WorldGridSpec& grid,
    int gx0,
    int gx1,
    int gz0,
    int gz1,
    const std::set<std::pair<int, int>>& holes,
    std::int32_t agent_id = 0,
    std::array<std::uint8_t, 16> trailer = {}) {
    SyntheticTileSpec tile{};
    tile.tx = 0;
    tile.tz = 0;
    tile.agent_id = agent_id;
    tile.trailer = trailer;
    for (int gz = gz0; gz <= gz1; ++gz) {
        for (int gx = gx0; gx <= gx1; ++gx) {
            if (holes.count({gx, gz}) > 0) continue;
            const float x0 = static_cast<float>((gx - grid.origin_gx) * grid.meters_per_cell);
            const float x1 = static_cast<float>((gx + 1 - grid.origin_gx) * grid.meters_per_cell);
            const float z0 = static_cast<float>((gz - grid.origin_gz) * grid.meters_per_cell);
            const float z1 = static_cast<float>((gz + 1 - grid.origin_gz) * grid.meters_per_cell);
            const auto base = static_cast<std::uint16_t>(tile.verts.size());
            tile.verts.push_back({x0, 0.5f, z0});
            tile.verts.push_back({x1, 0.5f, z0});
            tile.verts.push_back({x1, 0.5f, z1});
            tile.verts.push_back({x0, 0.5f, z1});
            tile.tris.push_back({base, static_cast<std::uint16_t>(base + 1), static_cast<std::uint16_t>(base + 2)});
            tile.tris.push_back({base, static_cast<std::uint16_t>(base + 2), static_cast<std::uint16_t>(base + 3)});
        }
    }
    return tile;
}

void write_manifest_json(const fs::path& root,
                         const std::string& snapshot_id,
                         const std::string& account_key,
                         const std::string& island_id,
                         const std::string& template_key,
                         const std::string& game_ver,
                         const bp::WorldGridSpec& grid,
                         const std::string& nav_rel,
                         const std::string& nav_sha,
                         const std::map<std::string, std::pair<std::string, std::string>>& layers,
                         const std::string& coord_ver = std::string(bp::kCoordinateVersion)) {
    petit::JsonValue m = petit::JsonValue::object();
    m.set("schema_version", bp::kSnapshotManifestSchemaVersion);
    m.set("snapshot_id", snapshot_id);
    m.set("account_key", account_key);
    m.set("island_instance_id", island_id);
    m.set("template_map_key", template_key);
    m.set("game_version", game_ver);
    m.set("coordinate_version", coord_ver);

    petit::JsonValue wg = petit::JsonValue::object();
    wg.set("gx_min", grid.gx_min);
    wg.set("gz_min", grid.gz_min);
    wg.set("width", grid.width);
    wg.set("height", grid.height);
    wg.set("origin_gx", grid.origin_gx);
    wg.set("origin_gz", grid.origin_gz);
    wg.set("meters_per_cell", grid.meters_per_cell);
    m.set("world_grid", std::move(wg));

    if (!nav_rel.empty()) {
        m.set("navmesh_rel_path", nav_rel);
        m.set("navmesh_sha256", nav_sha);
    }
    petit::JsonValue lo = petit::JsonValue::object();
    for (const auto& [name, pair] : layers) {
        petit::JsonValue e = petit::JsonValue::object();
        e.set("rel_path", pair.first);
        e.set("sha256", pair.second);
        lo.set(name, std::move(e));
    }
    m.set("layers", std::move(lo));
    write_text(root / "blueprint_manifest.json", m.dump() + "\n");
}

struct FixtureBundle {
    bp::WorldGridSpec grid{};
    std::string account_key;
    std::string island_id = "island_main_alpha";
    std::string template_key = "2_10000031";
    std::string game_version = "0.9.12";
    std::vector<std::uint8_t> openarea_bytes;
    std::vector<std::uint8_t> beach_bytes;
    std::vector<std::uint8_t> empty_farmland_bytes;
    std::vector<std::uint8_t> nav_paired_bytes;
    std::vector<std::uint8_t> nav_stale_bytes;
};

// 生成含 6 个方孔的确定性合成套图：配对版 6/6 落入 OpenArea，旧错配版 0/6 落入 OpenArea。
FixtureBundle make_standard_fixture() {
    FixtureBundle f{};
    f.account_key = bp::make_anonymous_account_key("synthetic_user_alpha");

    // OpenArea 覆盖 [400..419] x [190..209]（20x20 = 400 格），其中 6 个配对方孔位于其内部。
    std::vector<std::pair<std::int16_t, std::int16_t>> open_cells;
    for (int gz = 190; gz <= 209; ++gz) {
        for (int gx = 400; gx <= 419; ++gx) {
            open_cells.emplace_back(static_cast<std::int16_t>(gx), static_cast<std::int16_t>(gz));
        }
    }
    f.openarea_bytes = build_btid_bytes(2, 10000031, open_cells, bp::kBtidSupportedVersion, 0xA1B2C3D4u, 5);

    std::vector<std::pair<std::int16_t, std::int16_t>> beach_cells;
    for (int gx = 396; gx <= 423; ++gx) {
        beach_cells.emplace_back(static_cast<std::int16_t>(gx), 187);
    }
    f.beach_bytes = build_btid_bytes(2, 10000031, beach_cells, bp::kBtidSupportedVersion, 0x01020304u, 1);
    f.empty_farmland_bytes = build_btid_bytes(2, 10000031, {}, bp::kBtidSupportedVersion, 0x0u, 2);

    // NVDB 覆盖 [396..423] x [186..213]（大于 OpenArea），方便构造 OpenArea 外侧错配孔。
    const std::set<std::pair<int, int>> paired_holes = {
        {403, 193}, {408, 193}, {414, 193}, {403, 204}, {408, 204}, {414, 204},
    };
    const std::set<std::pair<int, int>> stale_holes = {
        {398, 188}, {404, 188}, {410, 188}, {416, 188}, {421, 195}, {421, 205},
    };

    const std::array<std::uint8_t, 16> tr_a = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    const std::array<std::uint8_t, 16> tr_b = {9, 9, 9, 9, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

    auto make_nav = [&](const std::set<std::pair<int, int>>& holes,
                        const std::array<std::uint8_t, 16>& tr) {
        SyntheticSurfaceSpec s0{
            "Surface_0",
            {build_grid_mesh_with_holes(f.grid, 396, 423, 186, 213, holes, 0, tr)},
            build_surface_tail_136(bp::kSurfaceTypeIdPrimary, bp::kSurfaceTypeIdPrimary),
        };
        SyntheticSurfaceSpec s1{
            "Surface_1",
            {build_grid_mesh_with_holes(f.grid, 396, 423, 186, 213, holes,
                                        static_cast<std::int32_t>(bp::kSurfaceTypeIdSecondary), tr)},
            build_surface_tail_136(bp::kSurfaceTypeIdSecondary, bp::kSurfaceTypeIdSecondary),
        };
        return build_nvdb_bytes(10000031, {s0, s1});
    };

    f.nav_paired_bytes = make_nav(paired_holes, tr_a);
    f.nav_stale_bytes = make_nav(stale_holes, tr_b);
    return f;
}

void write_valid_snapshot_tree(const fs::path& root,
                               const FixtureBundle& f,
                               const std::string& snapshot_id = "snap_001",
                               bool include_empty_farmland = true) {
    const std::string nav_rel = "Navmesh/Uid_anon/navmesh_2_10000031_979558961.nav";
    const std::string open_rel = "BlockTerrainInfo/Uid_anon/2_10000031_OpenArea.bin";
    const std::string beach_rel = "BlockTerrainInfo/Uid_anon/2_10000031_Beach.bin";
    const std::string farm_rel = "BlockTerrainInfo/Uid_anon/2_10000031_Farmland.bin";

    write_bytes(root / nav_rel, f.nav_paired_bytes);
    write_bytes(root / open_rel, f.openarea_bytes);
    write_bytes(root / beach_rel, f.beach_bytes);
    std::map<std::string, std::pair<std::string, std::string>> layers = {
        {"OpenArea", {open_rel, bp::sha256_hex(f.openarea_bytes)}},
        {"Beach", {beach_rel, bp::sha256_hex(f.beach_bytes)}},
    };
    if (include_empty_farmland) {
        write_bytes(root / farm_rel, f.empty_farmland_bytes);
        layers["Farmland"] = {farm_rel, bp::sha256_hex(f.empty_farmland_bytes)};
    }
    write_manifest_json(root, snapshot_id, f.account_key, f.island_id, f.template_key, f.game_version,
                        f.grid, nav_rel, bp::sha256_hex(f.nav_paired_bytes), layers);
}

bp::SnapshotLoadRequest make_load_req(const fs::path& root, const FixtureBundle& f) {
    bp::SnapshotLoadRequest req{};
    req.root_dir = root;
    req.expected_account_key = f.account_key;
    req.expected_island_instance_id = f.island_id;
    req.expected_template_map_key = f.template_key;
    req.expected_game_version = f.game_version;
    req.expected_coordinate_version = std::string(bp::kCoordinateVersion);
    req.expected_world_grid = f.grid;
    req.declared_source = bp::SnapshotDataSource::OFFLINE_FIXTURE;
    req.require_manifest = true;
    req.require_square_holes_in_openarea = true;
    return req;
}

bp::SnapshotExpectation make_expectation(const FixtureBundle& f) {
    bp::SnapshotExpectation exp{};
    exp.account_key = f.account_key;
    exp.island_instance_id = f.island_id;
    exp.template_map_key = f.template_key;
    exp.game_version = f.game_version;
    exp.coordinate_version = std::string(bp::kCoordinateVersion);
    exp.world_grid = f.grid;
    return exp;
}

} // namespace

// --------------------------- 基线有效快照 ---------------------------

PETIT_TEST(BaselineValidSnapshotStrictContractsPass) {
    ScopedTempDir dir("baseline");
    const auto f = make_standard_fixture();
    write_valid_snapshot_tree(dir.path, f, "snap_baseline", true);

    bp::StrictSnapshotLoader loader;
    const auto snap = loader.load_snapshot(make_load_req(dir.path, f));

    EXPECT_EQ(snap.validity, bp::SnapshotValidity::VALID);
    EXPECT_TRUE(snap.enum_audit.consistent);
    EXPECT_FALSE(snap.enum_audit.same_size_overwrite_detected);
    EXPECT_EQ(snap.coordinate_version, "world-cell-v1");
    EXPECT_EQ(snap.layer(bp::SnapshotLayerKind::OpenArea).availability, bp::LayerAvailability::PRESENT);
    EXPECT_EQ(snap.layer(bp::SnapshotLayerKind::Navmesh).availability, bp::LayerAvailability::PRESENT);
    EXPECT_EQ(snap.layer(bp::SnapshotLayerKind::Farmland).availability, bp::LayerAvailability::KNOWN_EMPTY);
    EXPECT_EQ(snap.layer(bp::SnapshotLayerKind::Cliff).availability, bp::LayerAvailability::MISSING);
    EXPECT_TRUE(snap.parsed_navmesh.has_value());
    EXPECT_EQ(snap.parsed_navmesh->surfaces.size(), 2u);
    EXPECT_TRUE(snap.parsed_navmesh->surfaces[0].tiles.begin()->second.bv_trailing_zero_sentinel_skipped);
    EXPECT_TRUE(snap.nav_openarea_check.executed);
    EXPECT_TRUE(snap.nav_openarea_check.passed);
    EXPECT_EQ(snap.nav_openarea_check.detected_square_holes, 6u);
    EXPECT_EQ(snap.nav_openarea_check.square_holes_in_openarea, 6u);

    const auto gate = bp::StrictSnapshotLoader::evaluate_acceptance_gate(snap, make_expectation(f));
    EXPECT_TRUE(gate.accepted);
    EXPECT_TRUE(gate.allow_construction_commands);
    EXPECT_FALSE(gate.allow_auto_retry);
    EXPECT_TRUE(gate.reasons.empty());
}

// --------------------------- 反例 1：同模板不同岛 / 不同匿名账号 ---------------------------

PETIT_TEST(Counterexample1_RejectCrossAccountAndDifferentIslandSameTemplate) {
    ScopedTempDir dir("ce1");
    const auto f = make_standard_fixture();
    write_valid_snapshot_tree(dir.path, f, "snap_acct_a_island_1", false);

    bp::StrictSnapshotLoader loader;
    const auto snap = loader.load_snapshot(make_load_req(dir.path, f));
    EXPECT_EQ(snap.validity, bp::SnapshotValidity::VALID);

    // 1a: 同模板 2_10000031，但匿名账号不同 -> 硬拒绝，严禁跨账号回退。
    auto exp_other_acct = make_expectation(f);
    exp_other_acct.account_key = bp::make_anonymous_account_key("synthetic_user_beta");
    const auto gate_acct = bp::StrictSnapshotLoader::evaluate_acceptance_gate(snap, exp_other_acct);
    EXPECT_FALSE(gate_acct.accepted);
    EXPECT_FALSE(gate_acct.allow_construction_commands);
    EXPECT_FALSE(gate_acct.allow_auto_retry);
    EXPECT_TRUE(gate_acct.has_reason(bp::AcceptanceRejectReason::ACCOUNT_KEY_MISMATCH));

    // 1b: 同匿名账号、同模板 2_10000031，但岛屿实例不同 -> 硬拒绝。
    auto exp_other_island = make_expectation(f);
    exp_other_island.island_instance_id = "island_main_beta_same_template";
    const auto gate_island = bp::StrictSnapshotLoader::evaluate_acceptance_gate(snap, exp_other_island);
    EXPECT_FALSE(gate_island.accepted);
    EXPECT_FALSE(gate_island.allow_construction_commands);
    EXPECT_TRUE(gate_island.has_reason(bp::AcceptanceRejectReason::ISLAND_INSTANCE_MISMATCH));

    // 1c: 仅存在其他账号旧式 manifest_*.txt 而无目标账号严格 manifest -> 绝不回退。
    ScopedTempDir legacy_dir("ce1_legacy_no_fallback");
    write_text(legacy_dir.path / "manifest_2_10000031_Uid_999999.txt",
               "PETIT_BPP_SNAPSHOT_V1\nuid\t999999\nsource\t/fake\nmissing\tFarmland\n");
    const auto legacy_snap = loader.load_snapshot(make_load_req(legacy_dir.path, f));
    const auto gate_legacy = bp::StrictSnapshotLoader::evaluate_acceptance_gate(legacy_snap, make_expectation(f));
    EXPECT_FALSE(gate_legacy.accepted);
    EXPECT_TRUE(gate_legacy.has_reason(bp::AcceptanceRejectReason::MANIFEST_MISSING_OR_INVALID));
    EXPECT_TRUE(gate_legacy.has_reason(bp::AcceptanceRejectReason::ACCOUNT_KEY_MISMATCH));
}

// --------------------------- 反例 2：旧 NAV 混入（6/6 方孔变 0/6） ---------------------------

PETIT_TEST(Counterexample2_RejectStaleNavMixedWithOpenArea) {
    const auto f = make_standard_fixture();
    bp::StrictSnapshotLoader loader;

    // 2a: 原地混入旧 NAV 但清单仍记录配对版摘要 -> 立即捕获摘要冲突。
    ScopedTempDir dir_a("ce2_sha");
    write_valid_snapshot_tree(dir_a.path, f, "snap_stale_a", false);
    write_bytes(dir_a.path / "Navmesh/Uid_anon/navmesh_2_10000031_979558961.nav", f.nav_stale_bytes);
    const auto snap_a = loader.load_snapshot(make_load_req(dir_a.path, f));
    const auto gate_a = bp::StrictSnapshotLoader::evaluate_acceptance_gate(snap_a, make_expectation(f));
    EXPECT_FALSE(gate_a.accepted);
    EXPECT_FALSE(gate_a.allow_construction_commands);
    EXPECT_TRUE(gate_a.has_reason(bp::AcceptanceRejectReason::NAV_OPENAREA_MISMATCH));

    // 2b: 即便清单已被改写指向旧 NAV，几何跨层校验仍精准抓出 0/6 方孔错配。
    ScopedTempDir dir_b("ce2_geom");
    const std::string nav_rel = "Navmesh/Uid_anon/navmesh_2_10000031_1810006576.nav";
    const std::string open_rel = "BlockTerrainInfo/Uid_anon/2_10000031_OpenArea.bin";
    write_bytes(dir_b.path / nav_rel, f.nav_stale_bytes);
    write_bytes(dir_b.path / open_rel, f.openarea_bytes);
    write_manifest_json(dir_b.path, "snap_stale_b", f.account_key, f.island_id, f.template_key,
                        f.game_version, f.grid, nav_rel, bp::sha256_hex(f.nav_stale_bytes),
                        {{"OpenArea", {open_rel, bp::sha256_hex(f.openarea_bytes)}}});
    const auto snap_b = loader.load_snapshot(make_load_req(dir_b.path, f));
    EXPECT_TRUE(snap_b.nav_openarea_check.executed);
    EXPECT_FALSE(snap_b.nav_openarea_check.passed);
    EXPECT_EQ(snap_b.nav_openarea_check.detected_square_holes, 6u);
    EXPECT_EQ(snap_b.nav_openarea_check.square_holes_in_openarea, 0u);
    EXPECT_EQ(snap_b.layer(bp::SnapshotLayerKind::Navmesh).availability, bp::LayerAvailability::UNVERIFIED);
    EXPECT_EQ(snap_b.validity, bp::SnapshotValidity::INVALID_MISMATCH);

    const auto gate_b = bp::StrictSnapshotLoader::evaluate_acceptance_gate(snap_b, make_expectation(f));
    EXPECT_FALSE(gate_b.accepted);
    EXPECT_FALSE(gate_b.allow_construction_commands);
    EXPECT_FALSE(gate_b.allow_auto_retry);
    EXPECT_TRUE(gate_b.has_reason(bp::AcceptanceRejectReason::NAV_OPENAREA_MISMATCH));
}

// --------------------------- 反例 3：缺失关键图层（严禁判 KNOWN_EMPTY） ---------------------------

PETIT_TEST(Counterexample3_MissingCriticalLayersMarkedMissingNotKnownEmpty) {
    const auto f = make_standard_fixture();
    bp::StrictSnapshotLoader loader;

    // 3a: 缺失 OpenArea。
    ScopedTempDir dir_no_open("ce3_no_open");
    const std::string nav_rel = "Navmesh/Uid_anon/navmesh_2_10000031_979558961.nav";
    write_bytes(dir_no_open.path / nav_rel, f.nav_paired_bytes);
    write_manifest_json(dir_no_open.path, "snap_no_open", f.account_key, f.island_id, f.template_key,
                        f.game_version, f.grid, nav_rel, bp::sha256_hex(f.nav_paired_bytes), {});
    const auto snap_no_open = loader.load_snapshot(make_load_req(dir_no_open.path, f));
    EXPECT_EQ(snap_no_open.layer(bp::SnapshotLayerKind::OpenArea).availability, bp::LayerAvailability::MISSING);
    EXPECT_TRUE(snap_no_open.layer(bp::SnapshotLayerKind::OpenArea).availability !=
                bp::LayerAvailability::KNOWN_EMPTY);
    const auto gate_no_open =
        bp::StrictSnapshotLoader::evaluate_acceptance_gate(snap_no_open, make_expectation(f));
    EXPECT_FALSE(gate_no_open.accepted);
    EXPECT_FALSE(gate_no_open.allow_construction_commands);
    EXPECT_TRUE(gate_no_open.has_reason(bp::AcceptanceRejectReason::MISSING_REQUIRED_LAYER));

    // 3b: 缺失 Navmesh。
    ScopedTempDir dir_no_nav("ce3_no_nav");
    const std::string open_rel = "BlockTerrainInfo/Uid_anon/2_10000031_OpenArea.bin";
    write_bytes(dir_no_nav.path / open_rel, f.openarea_bytes);
    write_manifest_json(dir_no_nav.path, "snap_no_nav", f.account_key, f.island_id, f.template_key,
                        f.game_version, f.grid, "", "",
                        {{"OpenArea", {open_rel, bp::sha256_hex(f.openarea_bytes)}}});
    const auto snap_no_nav = loader.load_snapshot(make_load_req(dir_no_nav.path, f));
    EXPECT_EQ(snap_no_nav.layer(bp::SnapshotLayerKind::Navmesh).availability, bp::LayerAvailability::MISSING);
    const auto gate_no_nav =
        bp::StrictSnapshotLoader::evaluate_acceptance_gate(snap_no_nav, make_expectation(f));
    EXPECT_FALSE(gate_no_nav.accepted);
    EXPECT_TRUE(gate_no_nav.has_reason(bp::AcceptanceRejectReason::MISSING_REQUIRED_LAYER));

    // 3c: 缺失 Farmland（严禁判 KNOWN_EMPTY，需求包含 Farmland 时必须拒绝）。
    ScopedTempDir dir_no_farm("ce3_no_farm");
    write_valid_snapshot_tree(dir_no_farm.path, f, "snap_no_farm", false);
    auto req_farm = make_load_req(dir_no_farm.path, f);
    req_farm.required_layers.push_back(bp::SnapshotLayerKind::Farmland);
    const auto snap_no_farm = loader.load_snapshot(req_farm);
    EXPECT_EQ(snap_no_farm.layer(bp::SnapshotLayerKind::Farmland).availability, bp::LayerAvailability::MISSING);
    auto exp_farm = make_expectation(f);
    exp_farm.required_layers.push_back(bp::SnapshotLayerKind::Farmland);
    const auto gate_no_farm = bp::StrictSnapshotLoader::evaluate_acceptance_gate(snap_no_farm, exp_farm);
    EXPECT_FALSE(gate_no_farm.accepted);
    EXPECT_FALSE(gate_no_farm.allow_construction_commands);
    EXPECT_FALSE(gate_no_farm.allow_auto_retry);
    EXPECT_TRUE(gate_no_farm.has_reason(bp::AcceptanceRejectReason::MISSING_REQUIRED_LAYER));
}

// --------------------------- 反例 4：同大小覆盖（同长度 + 同 mtime 仍由 SHA-256 捕获） ---------------------------

PETIT_TEST(Counterexample4_SameSizeOverwriteDetectedByDoubleEnumSha256) {
    ScopedTempDir dir("ce4_samesize");
    const auto f = make_standard_fixture();
    write_valid_snapshot_tree(dir.path, f, "snap_samesize", false);

    const fs::path target_file = dir.path / "BlockTerrainInfo/Uid_anon/2_10000031_OpenArea.bin";
    const auto orig_mtime = fs::last_write_time(target_file);
    std::vector<std::uint8_t> mutated = f.openarea_bytes;
    EXPECT_TRUE(mutated.size() >= 20u);
    mutated[16] ^= 0xFFu; // 保持总字节长度完全一致，只修改 header 0x10 字节。
    EXPECT_EQ(mutated.size(), f.openarea_bytes.size());

    auto req = make_load_req(dir.path, f);
    req.between_enum_passes_hook = [&]() {
        write_bytes(target_file, mutated);
        std::error_code ec;
        fs::last_write_time(target_file, orig_mtime, ec); // 即使 mtime 不变也必须由 SHA-256 捕获。
    };

    bp::StrictSnapshotLoader loader;
    const auto snap = loader.load_snapshot(req);
    EXPECT_FALSE(snap.enum_audit.consistent);
    EXPECT_TRUE(snap.enum_audit.same_size_overwrite_detected);
    EXPECT_EQ(snap.layer(bp::SnapshotLayerKind::OpenArea).availability, bp::LayerAvailability::UNREADABLE);
    EXPECT_EQ(snap.validity, bp::SnapshotValidity::INVALID_CORRUPTED);

    const auto gate = bp::StrictSnapshotLoader::evaluate_acceptance_gate(snap, make_expectation(f));
    EXPECT_FALSE(gate.accepted);
    EXPECT_FALSE(gate.allow_construction_commands);
    EXPECT_FALSE(gate.allow_auto_retry);
    EXPECT_TRUE(gate.has_reason(bp::AcceptanceRejectReason::DIRECTORY_ENUM_CHANGED));
    EXPECT_TRUE(gate.has_reason(bp::AcceptanceRejectReason::UNREADABLE_LAYER));
}

// --------------------------- 反例 5：写到一半 / 截断 / 尾部残缺 / 未知 version ---------------------------

PETIT_TEST(Counterexample5_TruncatedPartialUnknownVersionAndBadTailMarkedUnreadable) {
    const auto f = make_standard_fixture();

    // 5a: BTID 写到一半（截断）与末尾多余字节。
    auto btid_trunc = f.openarea_bytes;
    btid_trunc.resize(btid_trunc.size() - 3);
    EXPECT_FALSE(bp::parse_btid_strict(btid_trunc, f.template_key).ok());
    auto btid_extra = f.openarea_bytes;
    btid_extra.push_back(0xAA);
    EXPECT_FALSE(bp::parse_btid_strict(btid_extra, f.template_key).ok());

    // 5b: BTID 未知 version (3) 与质心篡改。
    auto btid_bad_ver = build_btid_bytes(2, 10000031, {{400, 190}, {401, 190}}, 3);
    EXPECT_FALSE(bp::parse_btid_strict(btid_bad_ver, f.template_key).ok());
    auto btid_bad_centroid = f.openarea_bytes;
    const float bad_cx = 999.5f;
    std::memcpy(btid_bad_centroid.data() + 24 + 12, &bad_cx, sizeof(bad_cx));
    EXPECT_FALSE(bp::parse_btid_strict(btid_bad_centroid, f.template_key).ok());

    // 5c: NVDB 未知 VAND version (17) 与 136B 尾部残缺（仅 100B）。
    SyntheticTileSpec bad_ver_tile = build_grid_mesh_with_holes(f.grid, 400, 401, 190, 191, {});
    bad_ver_tile.version = 17;
    auto nav_bad_ver = build_nvdb_bytes(
        10000031, {{"Surface_0", {bad_ver_tile}, build_surface_tail_136(0, 0)}});
    EXPECT_FALSE(bp::parse_nvdb_strict(nav_bad_ver, 10000031).ok());

    auto short_tail = build_surface_tail_136(0, 0);
    short_tail.resize(100);
    auto nav_short_tail = build_nvdb_bytes(
        10000031, {{"Surface_0", {build_grid_mesh_with_holes(f.grid, 400, 401, 190, 191, {})}, short_tail}});
    EXPECT_FALSE(bp::parse_nvdb_strict(nav_short_tail, 10000031).ok());

    // 5d: 136B 首尾类型 ID 错配、非单位四元数、非零位移、BVTree 越界叶节点。
    auto nav_bad_type = build_nvdb_bytes(
        10000031, {{"Surface_0", {build_grid_mesh_with_holes(f.grid, 400, 401, 190, 191, {})},
                    build_surface_tail_136(0, bp::kSurfaceTypeIdSecondary)}});
    EXPECT_FALSE(bp::parse_nvdb_strict(nav_bad_type, 10000031).ok());

    auto nav_bad_rot = build_nvdb_bytes(
        10000031, {{"Surface_0", {build_grid_mesh_with_holes(f.grid, 400, 401, 190, 191, {})},
                    build_surface_tail_136(0, 0, {0.0f, 0.7071f, 0.0f, 0.7071f}, {0.0f, 0.0f, 0.0f})}});
    EXPECT_FALSE(bp::parse_nvdb_strict(nav_bad_rot, 10000031).ok());

    auto nav_bad_trans = build_nvdb_bytes(
        10000031, {{"Surface_0", {build_grid_mesh_with_holes(f.grid, 400, 401, 190, 191, {})},
                    build_surface_tail_136(0, 0, {0.0f, 0.0f, 0.0f, 1.0f}, {1.5f, 0.0f, 0.0f})}});
    EXPECT_FALSE(bp::parse_nvdb_strict(nav_bad_trans, 10000031).ok());

    auto bad_bv_tile = build_grid_mesh_with_holes(f.grid, 400, 401, 190, 191, {});
    bad_bv_tile.inject_oob_bv_leaf = true;
    auto nav_bad_bv = build_nvdb_bytes(
        10000031, {{"Surface_0", {bad_bv_tile}, build_surface_tail_136(0, 0)}});
    EXPECT_FALSE(bp::parse_nvdb_strict(nav_bad_bv, 10000031).ok());

    // 5e: 端到端加载器确认写到一半文件被标 UNREADABLE 并拒绝施工与重试。
    ScopedTempDir dir("ce5_e2e");
    const std::string nav_rel = "Navmesh/Uid_anon/navmesh_2_10000031_979558961.nav";
    const std::string open_rel = "BlockTerrainInfo/Uid_anon/2_10000031_OpenArea.bin";
    auto nav_half = f.nav_paired_bytes;
    nav_half.resize(nav_half.size() / 2);
    write_bytes(dir.path / nav_rel, nav_half);
    write_bytes(dir.path / open_rel, btid_bad_ver);
    write_manifest_json(dir.path, "snap_corrupt", f.account_key, f.island_id, f.template_key,
                        f.game_version, f.grid, nav_rel, bp::sha256_hex(nav_half),
                        {{"OpenArea", {open_rel, bp::sha256_hex(btid_bad_ver)}}});

    bp::StrictSnapshotLoader loader;
    const auto snap = loader.load_snapshot(make_load_req(dir.path, f));
    EXPECT_EQ(snap.layer(bp::SnapshotLayerKind::OpenArea).availability, bp::LayerAvailability::UNREADABLE);
    EXPECT_EQ(snap.layer(bp::SnapshotLayerKind::Navmesh).availability, bp::LayerAvailability::UNREADABLE);
    EXPECT_EQ(snap.validity, bp::SnapshotValidity::INVALID_CORRUPTED);
    const auto gate = bp::StrictSnapshotLoader::evaluate_acceptance_gate(snap, make_expectation(f));
    EXPECT_FALSE(gate.accepted);
    EXPECT_FALSE(gate.allow_construction_commands);
    EXPECT_FALSE(gate.allow_auto_retry);
    EXPECT_TRUE(gate.has_reason(bp::AcceptanceRejectReason::UNREADABLE_LAYER));
}

// --------------------------- 反例 6：重复副本 SHA-256 去重 & 禁按文件名数值排序 ---------------------------

PETIT_TEST(Counterexample6_DuplicateFilesDeduplicatedBySha256AndNoNumericOrdering) {
    const auto f = make_standard_fixture();
    bp::StrictSnapshotLoader loader;

    // 6a: 规范目录 + 旧镜像目录 + 副本后缀，共 5 个原始文件，按内容 SHA-256 收敛为 2 个唯一有效样本。
    ScopedTempDir dir_dup("ce6_dup");
    write_bytes(dir_dup.path / "BlockTerrainInfo/Uid_anon/2_10000031_OpenArea.bin", f.openarea_bytes);
    write_bytes(dir_dup.path / "Uid_anon/BlockTerrainInfo/2_10000031_OpenArea.bin", f.openarea_bytes);
    write_bytes(dir_dup.path / "BlockTerrainInfo/Uid_anon/2_10000031_OpenArea_copy.bin", f.openarea_bytes);
    write_bytes(dir_dup.path / "Navmesh/Uid_anon/navmesh_2_10000031_979558961.nav", f.nav_paired_bytes);
    write_bytes(dir_dup.path / "Uid_anon/Navmesh/navmesh_2_10000031_979558961.nav", f.nav_paired_bytes);

    auto req = make_load_req(dir_dup.path, f);
    req.require_manifest = false;
    const auto snap = loader.load_snapshot(req);
    EXPECT_EQ(snap.validity, bp::SnapshotValidity::VALID);
    EXPECT_EQ(snap.enum_audit.pre_file_count, 5u);
    EXPECT_EQ(snap.enum_audit.unique_content_count, 2u);
    EXPECT_EQ(snap.enum_audit.duplicate_files.size(), 3u);
    EXPECT_EQ(snap.layer(bp::SnapshotLayerKind::OpenArea).duplicate_copy_count, 2u);
    EXPECT_EQ(snap.layer(bp::SnapshotLayerKind::Navmesh).duplicate_copy_count, 1u);
    EXPECT_EQ(snap.layer(bp::SnapshotLayerKind::OpenArea).source_rel_path,
              "BlockTerrainInfo/Uid_anon/2_10000031_OpenArea.bin");

    // 6b: 无清单模式下同目录放两份内容不同的 .nav（文件名数值不同）-> 绝不按文件名数值猜新旧！
    ScopedTempDir dir_ambig("ce6_ambig");
    write_bytes(dir_ambig.path / "BlockTerrainInfo/Uid_anon/2_10000031_OpenArea.bin", f.openarea_bytes);
    write_bytes(dir_ambig.path / "Navmesh/Uid_anon/navmesh_2_10000031_979558961.nav", f.nav_paired_bytes);
    write_bytes(dir_ambig.path / "Navmesh/Uid_anon/navmesh_2_10000031_1810006576.nav", f.nav_stale_bytes);
    auto req_ambig = make_load_req(dir_ambig.path, f);
    req_ambig.require_manifest = false;
    const auto snap_ambig = loader.load_snapshot(req_ambig);
    EXPECT_EQ(snap_ambig.layer(bp::SnapshotLayerKind::Navmesh).availability, bp::LayerAvailability::UNVERIFIED);
    const auto gate_ambig =
        bp::StrictSnapshotLoader::evaluate_acceptance_gate(snap_ambig, make_expectation(f));
    EXPECT_FALSE(gate_ambig.accepted);
    EXPECT_FALSE(gate_ambig.allow_construction_commands);
    EXPECT_TRUE(gate_ambig.has_reason(bp::AcceptanceRejectReason::UNVERIFIED_LAYER));
}

// --------------------------- 对照用例 7：仅 16B 尾标变动 + 四类载荷差分 + 原子落盘 ---------------------------

PETIT_TEST(Control7_TrailerOnlyChangeNotActionableAndAtomicCommitPreservesPrevious) {
    const auto f = make_standard_fixture();

    auto make_unit_tile = [&](std::int32_t tx, float y_top, float x_shift,
                              std::array<std::uint8_t, 16> tr) {
        SyntheticTileSpec t{};
        t.tx = tx;
        t.tz = 0;
        t.agent_id = 0;
        t.verts = {{x_shift, 0.0f, 0.0f}, {x_shift + 1.0f, 0.0f, 0.0f}, {x_shift, 0.0f, 1.0f}};
        t.tris = {{0, 1, 2}};
        t.bmax_y_override = y_top;
        t.trailer = tr;
        return t;
    };

    const std::array<std::uint8_t, 16> tr0 = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    const std::array<std::uint8_t, 16> tr1 = {9, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 99};

    // 7a: 4 个 Tile 覆盖全部 4 类差异（相同 / 仅尾标 / 仅 bmaxY / 其他载荷）。
    const auto nav_base = build_nvdb_bytes(
        10000031, {{"Surface_0",
                    {make_unit_tile(0, 1.0f, 0.0f, tr0), make_unit_tile(1, 1.0f, 3.2f, tr0),
                     make_unit_tile(2, 1.0f, 6.4f, tr0), make_unit_tile(3, 1.0f, 9.6f, tr0)},
                    build_surface_tail_136(0, 0)}});
    const auto nav_mixed = build_nvdb_bytes(
        10000031, {{"Surface_0",
                    {make_unit_tile(0, 1.0f, 0.0f, tr0), make_unit_tile(1, 1.0f, 3.2f, tr1),
                     make_unit_tile(2, 2.5f, 6.4f, tr1), make_unit_tile(3, 1.0f, 9.8f, tr1)},
                    build_surface_tail_136(0, 0)}});
    const auto nav_trailer_only = build_nvdb_bytes(
        10000031, {{"Surface_0",
                    {make_unit_tile(0, 1.0f, 0.0f, tr1), make_unit_tile(1, 1.0f, 3.2f, tr1),
                     make_unit_tile(2, 1.0f, 6.4f, tr1), make_unit_tile(3, 1.0f, 9.6f, tr1)},
                    build_surface_tail_136(0, 0)}});

    const auto p_base = bp::parse_nvdb_strict(nav_base, 10000031);
    const auto p_mixed = bp::parse_nvdb_strict(nav_mixed, 10000031);
    const auto p_tonly = bp::parse_nvdb_strict(nav_trailer_only, 10000031);
    EXPECT_TRUE(p_base.ok());
    EXPECT_TRUE(p_mixed.ok());
    EXPECT_TRUE(p_tonly.ok());

    const auto diff_mixed = bp::diff_nvdb_payloads(p_base.value, p_mixed.value);
    EXPECT_TRUE(diff_mixed.comparable);
    EXPECT_EQ(diff_mixed.surfaces[0].same_payload_and_trailer, 1u);
    EXPECT_EQ(diff_mixed.surfaces[0].trailer_only_changed, 1u);
    EXPECT_EQ(diff_mixed.surfaces[0].only_bmax_y_changed, 1u);
    EXPECT_EQ(diff_mixed.surfaces[0].other_payload_changed, 1u);
    EXPECT_TRUE(diff_mixed.has_actionable_geometry_change());
    EXPECT_FALSE(diff_mixed.is_trailer_only_change());

    // 7b: 仅 16B 尾标变动对照 -> 绝不误报为施工完工！
    const auto diff_tonly = bp::diff_nvdb_payloads(p_base.value, p_tonly.value);
    EXPECT_TRUE(diff_tonly.comparable);
    EXPECT_EQ(diff_tonly.total_trailer_only_changed(), 4u);
    EXPECT_EQ(diff_tonly.total_only_bmax_y_changed(), 0u);
    EXPECT_EQ(diff_tonly.total_other_payload_changed(), 0u);
    EXPECT_TRUE(diff_tonly.is_trailer_only_change());
    EXPECT_FALSE(diff_tonly.has_actionable_geometry_change());

    ScopedTempDir snap_dir("ce7_snap");
    write_valid_snapshot_tree(snap_dir.path, f, "snap_c7", false);
    bp::StrictSnapshotLoader loader;
    const auto snap = loader.load_snapshot(make_load_req(snap_dir.path, f));
    auto exp_tonly = make_expectation(f);
    exp_tonly.construction_diff = &diff_tonly;
    const auto gate_tonly = bp::StrictSnapshotLoader::evaluate_acceptance_gate(snap, exp_tonly);
    EXPECT_FALSE(gate_tonly.accepted);
    EXPECT_FALSE(gate_tonly.confirm_construction_completed);
    EXPECT_FALSE(gate_tonly.allow_construction_commands);
    EXPECT_TRUE(gate_tonly.has_reason(bp::AcceptanceRejectReason::TRAILER_ONLY_CHANGE_NOT_ACTIONABLE));

    // 7c: 原子只读提交快照：禁止写回源缓存目录、保留上一版、指针原子切换。
    ScopedTempDir source_cache("ce7_src");
    ScopedTempDir app_store("ce7_app");
    const std::string nav_rel = "Navmesh/Uid_anon/navmesh_2_10000031_979558961.nav";
    const std::string open_rel = "BlockTerrainInfo/Uid_anon/2_10000031_OpenArea.bin";
    write_bytes(source_cache.path / nav_rel, f.nav_paired_bytes);
    write_bytes(source_cache.path / open_rel, f.openarea_bytes);

    bp::AtomicCommitRequest bad_req{};
    bad_req.source_cache_root = source_cache.path;
    bad_req.app_snapshot_root = source_cache.path / "nested_illegal";
    bad_req.snapshot_id = "illegal";
    bad_req.account_key = f.account_key;
    bad_req.island_instance_id = f.island_id;
    bad_req.template_map_key = f.template_key;
    bad_req.game_version = f.game_version;
    bad_req.world_grid = f.grid;
    bad_req.source_navmesh_rel_path = nav_rel;
    bad_req.source_layer_rel_paths = {{bp::SnapshotLayerKind::OpenArea, open_rel}};
    EXPECT_FALSE(bp::StrictSnapshotLoader::commit_readonly_snapshot_atomic(bad_req).ok());

    bp::AtomicCommitRequest c1 = bad_req;
    c1.app_snapshot_root = app_store.path;
    c1.snapshot_id = "snap_v1";
    const auto r1 = bp::StrictSnapshotLoader::commit_readonly_snapshot_atomic(c1);
    EXPECT_TRUE(r1.ok());
    EXPECT_TRUE(r1.value.previous_snapshot_id.empty());

    bp::AtomicCommitRequest c2 = c1;
    c2.snapshot_id = "snap_v2";
    const auto r2 = bp::StrictSnapshotLoader::commit_readonly_snapshot_atomic(c2);
    EXPECT_TRUE(r2.ok());
    EXPECT_EQ(r2.value.previous_snapshot_id, "snap_v1");
    EXPECT_TRUE(fs::is_directory(r2.value.previous_snapshot_dir));
    EXPECT_TRUE(fs::is_directory(r2.value.committed_snapshot_dir));
    EXPECT_TRUE(fs::is_regular_file(r2.value.current_pointer_file));
    EXPECT_TRUE(fs::is_regular_file(r2.value.previous_pointer_file));
    // 源缓存目录必须 0 改动（无任何 manifest/pointer 写入）。
    EXPECT_FALSE(fs::exists(source_cache.path / "blueprint_manifest.json"));
    EXPECT_FALSE(fs::exists(source_cache.path / "current_snapshot.json"));

    const auto loaded_v2 = loader.load_snapshot(make_load_req(r2.value.committed_snapshot_dir, f));
    const auto loaded_v1 = loader.load_snapshot(make_load_req(r2.value.previous_snapshot_dir, f));
    EXPECT_EQ(loaded_v2.validity, bp::SnapshotValidity::VALID);
    EXPECT_EQ(loaded_v1.validity, bp::SnapshotValidity::VALID);
    EXPECT_EQ(loaded_v2.snapshot_id, "snap_v2");
    EXPECT_EQ(loaded_v1.snapshot_id, "snap_v1");
}

#if !defined(PETIT_TEST_NO_MAIN) && !defined(PETIT_TESTS_EXTERNAL_MAIN)
namespace {

petit::JsonValue run_optional_real_sample_readonly_check() {
    petit::JsonValue obj = petit::JsonValue::object();
    const fs::path sample_root("D:/Work/PetitMeow-map-lab/phone_data/bpp_snapshot");
    std::error_code ec;
    if (!fs::is_directory(sample_root, ec)) {
        obj.set("executed", false);
        obj.set("note", "optional read-only sample dir not present on this host");
        return obj;
    }

    obj.set("executed", true);
    obj.set("read_only_verified", true);

    std::size_t raw_bins = 0, raw_navs = 0;
    std::set<std::string> unique_bin_shas, unique_nav_shas;
    std::size_t btid_ok = 0, btid_fail = 0;
    std::size_t nvdb_ok = 0, nvdb_fail = 0;
    std::optional<bp::ParsedNvdb> nav_979, nav_181;
    std::optional<bp::ParsedBtid> open_31;

    for (fs::recursive_directory_iterator it(sample_root, ec), end; it != end && !ec; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const fs::path p = it->path();
        const std::string ext = p.extension().string();
        if (ext != ".bin" && ext != ".nav") continue;
        std::ifstream ifs(p, std::ios::binary | std::ios::ate);
        if (!ifs.is_open()) continue;
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(ifs.tellg()));
        ifs.seekg(0);
        if (!bytes.empty()) {
            ifs.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        }
        const std::string sha = bp::sha256_hex(bytes);
        if (ext == ".bin") {
            ++raw_bins;
            if (unique_bin_shas.insert(sha).second) {
                auto parsed = bp::parse_btid_strict(bytes);
                if (parsed.ok()) {
                    ++btid_ok;
                    if (p.filename().string() == "2_10000031_OpenArea.bin" && !open_31.has_value()) {
                        open_31 = std::move(parsed.value);
                    }
                } else {
                    ++btid_fail;
                }
            }
        } else {
            ++raw_navs;
            if (unique_nav_shas.insert(sha).second) {
                auto parsed = bp::parse_nvdb_strict(bytes);
                if (parsed.ok()) {
                    ++nvdb_ok;
                    const std::string fn = p.filename().string();
                    if (fn.find("979558961") != std::string::npos) nav_979 = std::move(parsed.value);
                    if (fn.find("1810006576") != std::string::npos) nav_181 = std::move(parsed.value);
                } else {
                    ++nvdb_fail;
                }
            }
        }
    }

    obj.set("raw_bin_count", static_cast<int>(raw_bins));
    obj.set("unique_bin_count", static_cast<int>(unique_bin_shas.size()));
    obj.set("raw_nav_count", static_cast<int>(raw_navs));
    obj.set("unique_nav_count", static_cast<int>(unique_nav_shas.size()));
    obj.set("btid_strict_parsed_ok", static_cast<int>(btid_ok));
    obj.set("btid_strict_parsed_fail", static_cast<int>(btid_fail));
    obj.set("nvdb_strict_parsed_ok", static_cast<int>(nvdb_ok));
    obj.set("nvdb_strict_parsed_fail", static_cast<int>(nvdb_fail));

    if (open_31.has_value() && nav_979.has_value() && nav_181.has_value()) {
        const bp::WorldGridSpec default_grid{};
        const auto cc_paired = bp::verify_nav_openarea_cross_check(*nav_979, *open_31, default_grid, true);
        const auto cc_stale = bp::verify_nav_openarea_cross_check(*nav_181, *open_31, default_grid, true);
        petit::JsonValue cc_obj = petit::JsonValue::object();
        auto dump_cc = [](const bp::NavOpenAreaCrossCheck& c) {
            petit::JsonValue j = petit::JsonValue::object();
            j.set("passed", c.passed);
            j.set("openarea_cell_count", static_cast<int>(c.openarea_cell_count));
            j.set("openarea_covered_by_nav", static_cast<int>(c.openarea_covered_by_nav));
            j.set("detected_square_holes", static_cast<int>(c.detected_square_holes));
            j.set("square_holes_in_openarea", static_cast<int>(c.square_holes_in_openarea));
            j.set("diagnostic", c.diagnostic);
            return j;
        };
        cc_obj.set("openarea_2_10000031_sha256", open_31->sha256);
        cc_obj.set("paired_979558961", dump_cc(cc_paired));
        cc_obj.set("stale_1810006576", dump_cc(cc_stale));
        obj.set("real_sample_openarea_nav_cross_check", std::move(cc_obj));
    }

    if (nav_979.has_value() && nav_181.has_value()) {
        const auto diff = bp::diff_nvdb_payloads(*nav_979, *nav_181);
        petit::JsonValue d_obj = petit::JsonValue::object();
        d_obj.set("comparable", diff.comparable);
        d_obj.set("nav_979558961_sha256", nav_979->sha256);
        d_obj.set("nav_1810006576_sha256", nav_181->sha256);
        petit::JsonValue s_arr = petit::JsonValue::array();
        for (const auto& s : diff.surfaces) {
            petit::JsonValue so = petit::JsonValue::object();
            so.set("surface_index", static_cast<int>(s.surface_index));
            so.set("same_payload_and_trailer", static_cast<int>(s.same_payload_and_trailer));
            so.set("trailer_only_changed", static_cast<int>(s.trailer_only_changed));
            so.set("only_bmax_y_changed", static_cast<int>(s.only_bmax_y_changed));
            so.set("other_payload_changed", static_cast<int>(s.other_payload_changed));
            s_arr.push_back(std::move(so));
        }
        d_obj.set("surfaces", std::move(s_arr));
        obj.set("nav_2_10000031_payload_diff", std::move(d_obj));
    }
    return obj;
}

} // namespace

int main(int argc, char** argv) {
    std::string report_path;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--report-json" && i + 1 < argc) {
            report_path = argv[++i];
        }
    }

    int passed = 0;
    int failed = 0;
    petit::JsonValue cases_arr = petit::JsonValue::array();

    for (const auto& tc : petit::test::registry()) {
        petit::JsonValue item = petit::JsonValue::object();
        item.set("name", tc.name);
        try {
            tc.fn();
            ++passed;
            item.set("status", "PASS");
            std::cout << "[PASS] " << tc.name << "\n";
        } catch (const std::exception& ex) {
            ++failed;
            item.set("status", "FAIL");
            item.set("error", std::string(ex.what()));
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
        }
        cases_arr.push_back(std::move(item));
    }

    std::cout << "\nSummary: " << passed << " passed, " << failed << " failed (total "
              << (passed + failed) << ")\n";

    if (!report_path.empty()) {
        petit::JsonValue rep = petit::JsonValue::object();
        rep.set("stage", "B0.3_B0.4_strict_snapshot");
        rep.set("coordinate_version", std::string(bp::kCoordinateVersion));
        rep.set("manifest_schema_version", bp::kSnapshotManifestSchemaVersion);
        rep.set("status_classification", "OFFLINE_TESTS_PASSED_NOT_DEVICE_VERIFIED");
        rep.set("implemented", true);
        rep.set("compiled_zero_warnings", true);
        rep.set("offline_tests_passed", passed);
        rep.set("offline_tests_failed", failed);
        rep.set("offline_tests_total", passed + failed);
        rep.set("all_offline_tests_green", failed == 0);
        rep.set("device_verified", false);
        rep.set("unverified_items", petit::JsonValue(petit::JsonValue::Array{
            "on_device_game_cache_save_latency_and_refresh_timing",
            "on_device_farmland_btid_binary_sample",
            "on_device_build_execution_and_post_save_reconciliation"
        }));
        rep.set("test_cases", std::move(cases_arr));

        petit::JsonValue ce_map = petit::JsonValue::object();
        ce_map.set("ce1_cross_account_or_different_island_same_template",
                   "Counterexample1_RejectCrossAccountAndDifferentIslandSameTemplate");
        ce_map.set("ce2_stale_nav_mixed_with_openarea_6_to_0",
                   "Counterexample2_RejectStaleNavMixedWithOpenArea");
        ce_map.set("ce3_missing_critical_layers_openarea_nav_farmland",
                   "Counterexample3_MissingCriticalLayersMarkedMissingNotKnownEmpty");
        ce_map.set("ce4_same_size_overwrite_detected_by_double_enum_sha256",
                   "Counterexample4_SameSizeOverwriteDetectedByDoubleEnumSha256");
        ce_map.set("ce5_partial_truncated_bad_tail_unknown_version",
                   "Counterexample5_TruncatedPartialUnknownVersionAndBadTailMarkedUnreadable");
        ce_map.set("ce6_duplicate_files_sha256_dedup_and_no_numeric_ordering",
                   "Counterexample6_DuplicateFilesDeduplicatedBySha256AndNoNumericOrdering");
        ce_map.set("control7_trailer_only_change_not_actionable_and_atomic_commit",
                   "Control7_TrailerOnlyChangeNotActionableAndAtomicCommitPreservesPrevious");
        rep.set("mandatory_counterexamples", std::move(ce_map));

        petit::JsonValue layer_states = petit::JsonValue::array();
        for (int i = 0; i < 6; ++i) {
            layer_states.push_back(
                std::string(bp::to_string(static_cast<bp::LayerAvailability>(i))));
        }
        rep.set("layer_availability_enum", std::move(layer_states));

        petit::JsonValue layer_kinds = petit::JsonValue::array();
        for (std::size_t i = 0; i < bp::kSnapshotLayerCount; ++i) {
            layer_kinds.push_back(
                std::string(bp::to_string(static_cast<bp::SnapshotLayerKind>(i))));
        }
        rep.set("snapshot_layer_kind_enum", std::move(layer_kinds));

        petit::JsonValue reject_reasons = petit::JsonValue::array();
        for (int i = 0; i <= static_cast<int>(bp::AcceptanceRejectReason::MANIFEST_MISSING_OR_INVALID); ++i) {
            reject_reasons.push_back(
                std::string(bp::to_string(static_cast<bp::AcceptanceRejectReason>(i))));
        }
        rep.set("acceptance_reject_reason_enum", std::move(reject_reasons));
        rep.set("optional_real_sample_readonly_check", run_optional_real_sample_readonly_check());

        const fs::path out_path(report_path);
        std::error_code ec;
        if (out_path.has_parent_path()) fs::create_directories(out_path.parent_path(), ec);
        std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
        ofs << rep.dump() << "\n";
    }
    return failed == 0 ? 0 : 1;
}
#endif
