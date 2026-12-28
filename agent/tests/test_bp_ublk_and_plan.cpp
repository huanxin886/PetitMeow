#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "petit/blueprint/blueprint_plan_compiler.hpp"
#include "petit/blueprint/task_blueprint_build.hpp"
#include "petit/blueprint/ublk_parser.hpp"
#include "petit/json_lite.hpp"

namespace {

using namespace petit::blueprint;

int g_failures = 0;

void check_impl(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(expr) check_impl(static_cast<bool>(expr), #expr, __LINE__)

void append_varint(std::vector<std::uint8_t>& out, std::uint64_t val) {
    while (val >= 0x80u) {
        out.push_back(static_cast<std::uint8_t>((val & 0x7Fu) | 0x80u));
        val >>= 7u;
    }
    out.push_back(static_cast<std::uint8_t>(val));
}

void append_len_field(std::vector<std::uint8_t>& out, std::uint32_t field_num, const std::vector<std::uint8_t>& body) {
    append_varint(out, (static_cast<std::uint64_t>(field_num) << 3u) | 2u);
    append_varint(out, body.size());
    out.insert(out.end(), body.begin(), body.end());
}

void append_u32_le(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 16u) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 24u) & 0xFFu));
}

std::vector<std::uint8_t> build_synthetic_ublk(int cx,
                                               int cz,
                                               const std::vector<std::uint8_t>& elev25,
                                               const std::vector<std::uint8_t>& water25,
                                               const std::vector<std::uint8_t>& road16,
                                               const std::vector<std::uint32_t>& stamp16 = {}) {
    std::vector<std::uint8_t> coord;
    append_varint(coord, (1u << 3u) | 0u);
    append_varint(coord, static_cast<std::uint32_t>(cx));
    append_varint(coord, (2u << 3u) | 0u);
    append_varint(coord, static_cast<std::uint32_t>(cz));

    std::vector<std::uint8_t> chunk;
    append_len_field(chunk, 1u, coord);
    if (!elev25.empty()) append_len_field(chunk, 6u, elev25);
    if (!water25.empty()) append_len_field(chunk, 7u, water25);
    if (!road16.empty()) append_len_field(chunk, 8u, road16);
    if (!stamp16.empty()) {
        std::vector<std::uint8_t> packed_f11;
        for (const std::uint32_t v : stamp16) {
            append_varint(packed_f11, v);
        }
        append_len_field(chunk, 11u, packed_f11);
    }

    std::vector<std::uint8_t> payload;
    append_len_field(payload, 1u, chunk);

    std::vector<std::uint8_t> raw;
    raw.insert(raw.end(), {'U', 'B', 'L', 'K'});
    append_u32_le(raw, 1001u);
    append_u32_le(raw, 2u);
    append_u32_le(raw, 42u);
    raw.resize(36u, 0u);
    append_u32_le(raw, static_cast<std::uint32_t>(payload.size()));
    raw.insert(raw.end(), payload.begin(), payload.end());
    return raw;
}

void test_ublk_dual_lattice_and_freshness() {
    WorldGridSpec grid{};
    // chunk (80, 32) => gx in [320..323], gz in [128..131]
    std::vector<std::uint8_t> elev(25u, 2u);
    elev[0] = 3u;
    std::vector<std::uint8_t> water(25u, kUblkWaterNone);
    water[6] = kUblkWaterInland; // dz=1, dx=1 => vx=321, vz=129
    std::vector<std::uint8_t> road(16u, 0u);
    road[0] = 10u; // gx=320, gz=128 (tile-11-park-stone)
    road[5] = 19u; // gx=321, gz=129 (tile-15-courtyard-gravel)

    const auto raw = build_synthetic_ublk(80, 32, elev, water, road);
    const auto parsed = parse_ublk_bytes(raw, grid);
    CHECK(parsed.ok);
    CHECK(parsed.data.chunk_count == 1);
    CHECK(parsed.data.road_cell_count == 2u);
    CHECK(parsed.data.water_vertex_count == 1u);

    const auto r0 = parsed.data.road_at_world_xy(320, 128);
    CHECK(r0.has_value() && *r0 == 10u);
    const auto r1 = parsed.data.road_at_world_xy(321, 129);
    CHECK(r1.has_value() && *r1 == 19u);
    const auto r_empty = parsed.data.road_at_world_xy(322, 130);
    CHECK(r_empty.has_value() && *r_empty == 0u);
    CHECK(!parsed.data.road_at_world_xy(400, 200).has_value());

    const auto w_hit = parsed.data.water_at_vertex(321, 129);
    CHECK(w_hit.has_value() && *w_hit == kUblkWaterInland);
    const auto e_hit = parsed.data.elevation_at_vertex(321, 129);
    CHECK(e_hit.has_value() && *e_hit == 2u);

    auto bad = raw;
    bad[0] = 'X';
    CHECK(!parse_ublk_bytes(bad, grid).ok);
    auto trunc = raw;
    trunc.resize(42u);
    CHECK(!parse_ublk_bytes(trunc, grid).ok);

    // 5 秒新鲜度门禁
    CHECK(should_use_ublk(1000.0, 1004.5, 999.0));
    CHECK(!should_use_ublk(1000.0, 1005.5, 999.0));
    CHECK(!should_use_ublk(0.0, 100.0, 100.0));

    // 已知 Field 8 映射（含实测核验的 5/13/23/27，未知绝不盲猜）
    CHECK(ublk_known_road_material_id(5u) == "tile-01-raw-sand");
    CHECK(ublk_known_road_material_id(10u) == "tile-11-park-stone");
    CHECK(ublk_known_road_material_id(13u) == "tile-02-farm-soil");
    CHECK(ublk_known_road_material_id(19u) == "tile-15-courtyard-gravel");
    CHECK(ublk_known_road_material_id(23u) == "tile-21-retro-street");
    CHECK(ublk_known_road_material_id(27u) == "tile-09-green-checker");
    CHECK(ublk_known_road_material_id(77u).empty());
    CHECK(ublk_known_field8_id_for_material("tile-01-raw-sand") == 5u);
    CHECK(ublk_known_field8_id_for_material("tile-02-farm-soil") == 13u);
    CHECK(ublk_known_field8_id_for_material("tile-11-park-stone") == 10u);
    CHECK(ublk_known_field8_id_for_material("tile-21-retro-street") == 23u);
    CHECK(ublk_known_field8_id_for_material("tile-09-green-checker") == 27u);
    CHECK(!ublk_known_field8_id_for_material("tile-00-wild-sand").has_value());

    // Field 11 打包 varint 有向白线印花解析（低 14 位基础 ID + 高位旋转 0..3）
    std::vector<std::uint32_t> stamps(16u, 0u);
    stamps[0] = 19u;                    // (320, 128) line_v
    stamps[1] = 19u | (1u << 14u);      // (321, 128) line_h
    stamps[4] = 22u | (0u << 14u);      // (320, 129) corner_se
    stamps[5] = 22u | (2u << 14u);      // (321, 129) corner_nw
    const auto raw_st = build_synthetic_ublk(80, 32, elev, water, road, stamps);
    const auto parsed_st = parse_ublk_bytes(raw_st, grid);
    CHECK(parsed_st.ok);
    CHECK(parsed_st.data.stamp_cell_count == 4u);
    CHECK(ublk_decode_white_line_stamp(*parsed_st.data.stamp_at_world_xy(320, 128)) == "line_v");
    CHECK(ublk_decode_white_line_stamp(*parsed_st.data.stamp_at_world_xy(321, 128)) == "line_h");
    CHECK(ublk_decode_white_line_stamp(*parsed_st.data.stamp_at_world_xy(320, 129)) == "corner_se");
    CHECK(ublk_decode_white_line_stamp(*parsed_st.data.stamp_at_world_xy(321, 129)) == "corner_nw");
    CHECK(ublk_decode_white_line_stamp(*parsed_st.data.stamp_at_world_xy(322, 130)).empty());
    std::cout << "[PASS] test_ublk_dual_lattice_and_freshness\n";
}

void test_plan_compiler_3x3_runs_protection_and_ublk_skip() {
    std::vector<RoadCellPlanItem> items;
    for (int gz = 140; gz <= 142; ++gz) {
        for (int gx = 350; gx <= 355; ++gx) {
            items.push_back(RoadCellPlanItem{WorldCell{gx, gz}, 1, "tile-11-park-stone", "", "", "t_park"});
        }
    }
    for (int gx = 360; gx <= 362; ++gx) {
        items.push_back(RoadCellPlanItem{WorldCell{gx, 145}, 1, "tile-01-raw-sand", "", "", "t_sand"});
    }

    RoadBuildCompileOptions opts{};
    opts.material_order = {"tile-01-raw-sand", "tile-11-park-stone"};
    const auto plan = compile_road_build_plan(items, opts);

    CHECK(plan.planned_cell_count == 21u);
    CHECK(plan.stamp_3x3_count == 2u);
    CHECK(plan.stamp_1x1_count == 3u);
    CHECK(plan.material_switch_count == 1u);
    CHECK(plan.runs.size() == 2u);
    CHECK(plan.runs[0].material_id == "tile-01-raw-sand");
    CHECK(plan.runs[0].brush_size == 1);
    CHECK(plan.runs[0].axis == RoadBuildRunAxis::Horizontal);
    CHECK(plan.runs[0].stamps.size() == 3u);
    CHECK(plan.runs[1].material_id == "tile-11-park-stone");
    CHECK(plan.runs[1].brush_size == 3);
    CHECK(plan.runs[1].axis == RoadBuildRunAxis::Horizontal);
    CHECK(plan.runs[1].stamps.size() == 2u);

    // 保护格 (351, 141) 严禁落笔且拆解受影响 3x3
    opts.protected_cells.insert(WorldCell{351, 141});
    const auto prot_plan = compile_road_build_plan(items, opts);
    CHECK(prot_plan.skipped_protected_count == 1u);
    CHECK(prot_plan.planned_cell_count == 20u);
    CHECK(prot_plan.stamp_3x3_count == 1u);
    bool touched_protected = false;
    for (const auto& st : prot_plan.stamps) {
        for (const auto& c : st.covered_cells) {
            if (c.gx == 351 && c.gz == 141) touched_protected = true;
        }
    }
    CHECK(!touched_protected);

    // 有印花 stamp_id 的 3x3 区域强制保持 1x1 不合并
    std::vector<RoadCellPlanItem> stamped_items;
    for (int gz = 150; gz <= 152; ++gz) {
        for (int gx = 370; gx <= 372; ++gx) {
            stamped_items.push_back(RoadCellPlanItem{WorldCell{gx, gz}, 1, "tile-26-urban-asphalt", "", "line_h", "t_st"});
        }
    }
    const auto stamped_plan = compile_road_build_plan(stamped_items);
    CHECK(stamped_plan.stamp_3x3_count == 0u);
    CHECK(stamped_plan.stamp_1x1_count == 9u);

    // 验证 UBLK 同材质精确跳过 vs 异材质绝不盲跳
    WorldGridSpec grid{};
    std::vector<std::uint8_t> road16(16u, 0u);
    road16[0] = 10u; // (320, 128) 同材质
    road16[1] = 19u; // (321, 128) 异材质
    const auto ublk_res = parse_ublk_bytes(build_synthetic_ublk(80, 32, {}, {}, road16), grid);
    CHECK(ublk_res.ok);

    std::vector<RoadCellPlanItem> ublk_items = {
        RoadCellPlanItem{WorldCell{320, 128}, 1, "tile-11-park-stone", "", "", "u1"},
        RoadCellPlanItem{WorldCell{321, 128}, 1, "tile-11-park-stone", "", "", "u2"},
        RoadCellPlanItem{WorldCell{322, 128}, 1, "tile-01-raw-sand", "", "", "u3"},
    };
    RoadBuildCompileOptions uopts{};
    uopts.fresh_ublk = &ublk_res.data;
    const auto uplan = compile_road_build_plan(ublk_items, uopts);
    CHECK(uplan.skipped_ublk_matched_count == 1u);
    CHECK(uplan.planned_cell_count == 2u);
    std::cout << "[PASS] test_plan_compiler_3x3_runs_protection_and_ublk_skip\n";
}

void test_road_materials_json_single_source() {
    const std::filesystem::path candidates[] = {
        std::filesystem::path("resource/resource/data/blueprint/road_materials.json"),
        std::filesystem::path("../resource/resource/data/blueprint/road_materials.json"),
        std::filesystem::path("../../resource/resource/data/blueprint/road_materials.json"),
    };
    std::filesystem::path found;
    for (const auto& p : candidates) {
        if (std::filesystem::is_regular_file(p)) {
            found = p;
            break;
        }
    }
    CHECK(!found.empty());
    if (found.empty()) return;

    std::ifstream ifs(found);
    std::string text((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    const auto parsed = petit::parse_json(text);
    CHECK(parsed.ok() && parsed.value.is_object());
    const auto* mats = parsed.value.find("materials");
    const auto* stamps = parsed.value.find("stamps");
    CHECK(mats != nullptr && mats->is_array() && mats->as_array().size() == 29u);
    CHECK(stamps != nullptr && stamps->is_array() && stamps->as_array().size() == 15u);
    std::set<std::string> ids;
    if (mats != nullptr && mats->is_array()) {
        for (const auto& m : mats->as_array()) {
            const auto* id = m.find("id");
            const auto* rgb = m.find("match_rgb");
            const auto* preview = m.find("preview_rgb");
            const auto* name_zh = m.find("name_zh");
            CHECK(id != nullptr && id->is_string() && !id->as_string().empty());
            CHECK(rgb != nullptr && rgb->is_array() && rgb->as_array().size() == 3u);
            CHECK(preview != nullptr && preview->is_array() && preview->as_array().size() == 3u);
            CHECK(name_zh != nullptr && name_zh->is_string() && !name_zh->as_string().empty());
            if (id != nullptr && id->is_string()) {
                CHECK(ids.insert(id->as_string()).second);
            }
        }
    }
    std::cout << "[PASS] test_road_materials_json_single_source (29 materials, 15 stamps)\n";
}

void test_elevation_and_water_plan_compilers() {
    // 1. 山体编译器：从基准 2 层同时包含降 1 层（3x3 凹坑）、升 1 层（3x3 凸台）、升 2 层（单格山峰）与 KEEP 保护格
    std::vector<TerrainCellPlanItem> elev_items;
    for (int gz = 200; gz <= 202; ++gz) {
        for (int gx = 450; gx <= 452; ++gx) {
            elev_items.push_back(TerrainCellPlanItem{WorldCell{gx, gz}, 1, std::nullopt, "pit"});
        }
    }
    for (int gz = 200; gz <= 202; ++gz) {
        for (int gx = 455; gx <= 457; ++gx) {
            elev_items.push_back(TerrainCellPlanItem{WorldCell{gx, gz}, 3, std::nullopt, "rim"});
        }
    }
    // 升 2 层 (2->3->4) 必须拆成两趟单步：2->3 与 3->4
    elev_items.push_back(TerrainCellPlanItem{WorldCell{460, 200}, 4, std::nullopt, "peak"});
    // 与基准同层 (2->2) 应自动跳过
    elev_items.push_back(TerrainCellPlanItem{WorldCell{461, 200}, 2, std::nullopt, "noop"});

    ElevationBuildCompileOptions eopts{};
    eopts.default_baseline_level = 2;
    eopts.protected_cells.insert(WorldCell{451, 201}); // 位于 3x3 凹坑正中，必须拆解 3x3 绝不误改
    const auto eplan = compile_elevation_build_plan(elev_items, eopts);
    CHECK(eplan.skipped_protected_count == 1u);
    CHECK(eplan.skipped_already_matched_count == 1u);
    // 3 趟：Pass 1 (2->1, 8格 1x1), Pass 2 (2->3, 9+1=10格: 1x 3x3 + 1x 1x1), Pass 3 (3->4, 1格 1x1)
    CHECK(eplan.passes.size() == 3u);
    CHECK(eplan.passes[0].step_delta == -1 && eplan.passes[0].from_level == 2 && eplan.passes[0].to_level == 1);
    CHECK(eplan.passes[0].cell_count() == 8u);
    CHECK(eplan.passes[1].step_delta == +1 && eplan.passes[1].from_level == 2 && eplan.passes[1].to_level == 3);
    CHECK(eplan.passes[1].cell_count() == 10u);
    CHECK(eplan.passes[2].step_delta == +1 && eplan.passes[2].from_level == 3 && eplan.passes[2].to_level == 4);
    CHECK(eplan.passes[2].cell_count() == 1u);
    CHECK(eplan.stamp_3x3_count == 1u);
    CHECK(eplan.planned_cell_steps == 19u);
    for (const auto& pass : eplan.passes) {
        for (const auto& st : pass.stamps) {
            for (const auto& wc : st.covered_cells) {
                CHECK(!(wc.gx == 451 && wc.gz == 201));
            }
        }
    }

    // 2. 河流编译器：同层 3x3 挖河 + 不同高程层分别成组 + 填平 + KEEP 保护
    std::vector<WaterCellPlanItem> water_items;
    for (int gz = 210; gz <= 212; ++gz) {
        for (int gx = 450; gx <= 452; ++gx) {
            water_items.push_back(WaterCellPlanItem{WorldCell{gx, gz}, 2, true, "moat_l2"});
        }
    }
    water_items.push_back(WaterCellPlanItem{WorldCell{455, 210}, 3, true, "moat_l3"});
    water_items.push_back(WaterCellPlanItem{WorldCell{456, 210}, 2, false, "fill_l2"});
    WaterBuildCompileOptions wopts{};
    wopts.protected_cells.insert(WorldCell{456, 210});
    const auto wplan = compile_water_build_plan(water_items, wopts);
    CHECK(wplan.skipped_protected_count == 1u);
    CHECK(wplan.dig_cell_count == 10u);
    CHECK(wplan.fill_cell_count == 0u);
    CHECK(wplan.stamp_3x3_count == 1u);
    CHECK(wplan.stamp_1x1_count == 1u);
    std::cout << "[PASS] test_elevation_and_water_plan_compilers\n";
}

} // namespace

int main() {
    test_ublk_dual_lattice_and_freshness();
    test_plan_compiler_3x3_runs_protection_and_ublk_skip();
    test_road_materials_json_single_source();
    test_elevation_and_water_plan_compilers();
    if (g_failures > 0) {
        std::cerr << "[FAIL] test_bp_ublk_and_plan failures=" << g_failures << "\n";
        return 1;
    }
    std::cout << "[ALL PASS] test_bp_ublk_and_plan\n";
    return 0;
}
