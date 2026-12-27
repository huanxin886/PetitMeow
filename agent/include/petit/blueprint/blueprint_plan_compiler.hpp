#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "petit/blueprint/ublk_parser.hpp"
#include "petit/blueprint/world_grid_transform.hpp"

namespace petit::blueprint {

// 单个待施工铺装单元（世界格坐标 + 目标材质/颜色/印花）。
struct RoadCellPlanItem {
    WorldCell cell{};
    int build_level = 1;
    std::string material_id;
    std::string color_id;
    std::string stamp_id;
    std::string target_id;
};

// 单次笔刷落点（1x1 单格或 3x3 居中块，覆盖 1 或 9 个同材质未受保护格）。
struct RoadBrushStamp {
    int step_index = 0;
    int build_level = 1;
    std::string material_id;
    std::string color_id;
    std::string stamp_id;
    int brush_size = 1; // 1 或 3
    WorldCell center{};
    std::vector<WorldCell> covered_cells;
    std::vector<std::string> source_target_ids;
};

enum class RoadBuildRunAxis : std::uint8_t {
    Single = 0,
    Horizontal = 1,
    Vertical = 2,
};

std::string_view to_string(RoadBuildRunAxis axis) noexcept;

// 同层、同材质、同笔刷尺寸的连续共线施工段（单步点铺或水平/垂直拖拽连铺）。
struct RoadBuildRun {
    int run_index = 0;
    int build_level = 1;
    std::string material_id;
    std::string color_id;
    std::string stamp_id;
    int brush_size = 1;
    RoadBuildRunAxis axis = RoadBuildRunAxis::Single;
    std::vector<RoadBrushStamp> stamps;

    std::size_t cell_count() const noexcept;
};

struct RoadMaterialUsage {
    std::string material_id;
    std::size_t total_cells = 0;
    std::size_t skipped_ublk_cells = 0;
    std::size_t skipped_protected_cells = 0;
    std::size_t planned_cells = 0;
    std::size_t brush_3x3_count = 0;
    std::size_t brush_1x1_count = 0;
    std::size_t run_count = 0;
};

struct RoadCellLess {
    bool operator()(const WorldCell& a, const WorldCell& b) const noexcept {
        return (a.gx != b.gx) ? (a.gx < b.gx) : (a.gz < b.gz);
    }
};

struct RoadBuildCompileOptions {
    // 是否允许同材质合并为 3x3 笔刷（有印花 stamp_id 的格强制保持 1x1 防止覆盖相邻朝向）。
    bool allow_3x3_packing = true;
    // 可选：按期望材质槽位顺序排列分组，最小化实机切换材质次数。
    std::vector<std::string> material_order;
    // 可选：仅当 UBLK 新鲜且提供有效路面数据时传入，做同材质 ID 精确跳过（fail-closed）。
    const UblkTerrainData* fresh_ublk = nullptr;
    // 可选：显式补充的 material_id -> UBLK Field 8 ID 映射（覆盖默认已知表）。
    std::map<std::string, std::uint8_t> material_to_ublk_id;
    // 严格保护格集合：任何保护格绝不落笔且绝不被 3x3 笔刷顺带覆盖。
    std::set<WorldCell, RoadCellLess> protected_cells;
};

struct RoadBuildPlan {
    std::size_t input_cell_count = 0;
    std::size_t skipped_protected_count = 0;
    std::size_t skipped_ublk_matched_count = 0;
    std::size_t planned_cell_count = 0;
    std::size_t stamp_3x3_count = 0;
    std::size_t stamp_1x1_count = 0;
    std::size_t material_switch_count = 0;
    std::vector<RoadBrushStamp> stamps;
    std::vector<RoadBuildRun> runs;
    std::vector<RoadMaterialUsage> material_summary;
};

// 将任意世界格铺装清单编译为最优化 3x3 打包 + 按材质分组 + 共线连续拖拽施工段：
// 1. 严格剔除 protected_cells（含 3x3 足迹不得跨越任何保护格或空洞/异材质格）；
// 2. 若提供 fresh_ublk 且目标材质有精确 Field 8 整数 ID，仅当 UBLK 格值完全相等时跳过；
// 3. 对同层同材质同颜色（无印花）区域尝试 8 种轴向扫描序 + 冲突最少优先序共 9 种 3x3 打包择优；
// 4. 其余按蛇形排序并将同尺寸相邻步长严格等于 brush_size 的共线步合并为 RoadBuildRun。
RoadBuildPlan compile_road_build_plan(const std::vector<RoadCellPlanItem>& items,
                                      const RoadBuildCompileOptions& options = {});

// --------------------------- Tab #3「山体」多层级升降计划编译器 ---------------------------

inline constexpr int kMinTerrainBuildLevel = 0;
inline constexpr int kMaxTerrainBuildLevel = 4;

// 单个待整平/升降山体格（build_level 语义对齐游戏 UI：1=1层、2=2层、3=3层、4=4层，0=最低底层）。
struct TerrainCellPlanItem {
    WorldCell cell{};
    int target_build_level = 2;
    std::optional<int> baseline_build_level;
    std::string target_id;
};

struct TerrainBrushStamp {
    int step_index = 0;
    int from_level = 2;
    int to_level = 2;
    int step_delta = 0; // +1（山体+）或 -1（山体-）
    int brush_size = 1; // 1 或 3
    WorldCell center{};
    std::vector<WorldCell> covered_cells;
    std::vector<std::string> source_target_ids;
};

// 单趟同向等高差地形改造（每趟严格仅作 +1 或 -1 一步，按“先降后升”排程避免高崖遮挡低坑）。
struct TerrainStepPass {
    int pass_index = 0;
    int from_level = 2;
    int to_level = 2;
    int step_delta = 0; // -1 降低 / +1 升高
    std::vector<TerrainBrushStamp> stamps;

    std::size_t cell_count() const noexcept;
};

struct ElevationBuildCompileOptions {
    bool allow_3x3_packing = true;
    int default_baseline_level = 2;
    const UblkTerrainData* fresh_ublk = nullptr;
    std::set<WorldCell, RoadCellLess> protected_cells;
};

struct ElevationBuildPlan {
    int default_baseline_level = 2;
    std::size_t input_cell_count = 0;
    std::size_t skipped_protected_count = 0;
    std::size_t skipped_already_matched_count = 0;
    std::size_t planned_cell_steps = 0;
    std::size_t stamp_3x3_count = 0;
    std::size_t stamp_1x1_count = 0;
    std::vector<TerrainStepPass> passes;
};

ElevationBuildPlan compile_elevation_build_plan(const std::vector<TerrainCellPlanItem>& items,
                                                const ElevationBuildCompileOptions& options = {});

// --------------------------- Tab #4「河流」水域挖填计划编译器 ---------------------------

struct WaterCellPlanItem {
    WorldCell cell{};
    int build_level = 2;
    bool water_present = true; // true=挖河(+)，false=填平(-)
    std::string target_id;
};

struct WaterBrushStamp {
    int step_index = 0;
    int build_level = 2;
    bool water_present = true;
    int brush_size = 1; // 1 或 3
    WorldCell center{};
    std::vector<WorldCell> covered_cells;
    std::vector<std::string> source_target_ids;
};

struct WaterBuildRun {
    int run_index = 0;
    int build_level = 2;
    bool water_present = true;
    int brush_size = 1;
    RoadBuildRunAxis axis = RoadBuildRunAxis::Single;
    std::vector<WaterBrushStamp> stamps;

    std::size_t cell_count() const noexcept;
};

struct WaterBuildCompileOptions {
    bool allow_3x3_packing = true;
    const UblkTerrainData* fresh_ublk = nullptr;
    std::set<WorldCell, RoadCellLess> protected_cells;
};

struct WaterBuildPlan {
    std::size_t input_cell_count = 0;
    std::size_t skipped_protected_count = 0;
    std::size_t skipped_ublk_matched_count = 0;
    std::size_t planned_cell_count = 0;
    std::size_t dig_cell_count = 0;
    std::size_t fill_cell_count = 0;
    std::size_t stamp_3x3_count = 0;
    std::size_t stamp_1x1_count = 0;
    std::vector<WaterBrushStamp> stamps;
    std::vector<WaterBuildRun> runs;
};

WaterBuildPlan compile_water_build_plan(const std::vector<WaterCellPlanItem>& items,
                                        const WaterBuildCompileOptions& options = {});

} // namespace petit::blueprint
