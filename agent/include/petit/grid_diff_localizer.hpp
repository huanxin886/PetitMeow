#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "petit/image.hpp"
#include "petit/types.hpp"

namespace petit::nav {

// ---------------------------------------------------------------------------
// PR #1827 Nav V2 标定常量（720p 16:9 基准，不含 21:9 超宽适配）
// ---------------------------------------------------------------------------

// 27° 斜视角高台视差基准系数（BPP 兼容常数，格/层）。
inline constexpr double kElevationParallaxCellsPerLayer = 0.765;
// 实机 16×16 绿线零全景相位锁回归标定视差系数（格/0.6m 层）。
inline constexpr double kPhaseLockParallaxCellsPerLayer = 0.883;
// 角色铭牌中心相对脚底的屏幕空间 2D Billboard 纵向偏置（归一化 720p 帧高，约 43.1 px）。
inline constexpr double kPhaseLockNameplateFootDyNorm = 43.1 / 720.0;
// 纯铭牌中心相对 16×16 绿色加载网格的固定行偏置（格）。
inline constexpr double kPhaseLockNameplateRowOffsetCells = 2.553;

// JUMP_RULES_VERSION = 2：高程台阶与显式跳边物理阈值（单位：米）。
inline constexpr double kLevelM = 0.60;
inline constexpr double kWalkStepTolM = 0.33;
inline constexpr double kStepDownFreeM = 0.33;    // v2：0.6m 单层下阶受空气墙阻挡，不再免跳
inline constexpr double kJumpUpMaxM = 0.93;       // kLevelM + kWalkStepTolM
inline constexpr double kJumpDownMaxM = 1.53;     // 2 * kLevelM + kWalkStepTolM
inline constexpr int kJumpRulesVersion = 2;

// CN-0.2 台阶 Root Motion 定时起跳与运动学常数。
inline constexpr double kStepRootMotionM = 1.228;
inline constexpr double kStepPostJumpHoldS = 0.20;
inline constexpr double kStepLandingSettleS = 0.80;
inline constexpr double kWalkMps = 2.9924;
inline constexpr double kSprintMps = 4.339;

// ---------------------------------------------------------------------------
// PR #1896 蛇形扫图换行独立重叠共识阈值常数
// ---------------------------------------------------------------------------

inline constexpr double kRowTurnMinPeak = 0.31;
inline constexpr double kRowTurnTolerancePx = 9.0;
inline constexpr double kRowTurnMinRisePx = 2.0;
inline constexpr double kRowTurnMaxDyHeightRatio = 0.57;

// ---------------------------------------------------------------------------
// 基础坐标与 27° 斜视角高台视差补偿
// ---------------------------------------------------------------------------

struct GridPoint {
    double col = 0.0;
    double row = 0.0;

    bool operator==(const GridPoint& other) const = default;
};

struct UvPoint {
    double u = 0.0;
    double v = 0.0;

    bool operator==(const UvPoint& other) const = default;
};

// 将 1-based 陆地高程档（海面=0, 平地=1, 一层高台=2+）映射为 0-based 视差层号。
[[nodiscard]] int elevation_tier_to_parallax_layer(int tier) noexcept;

// 将正交地面坐标投影至 27° 斜视角 M 图坐标：高台向北（row 减小）偏移 coeff * max(0, layer) 格。
[[nodiscard]] GridPoint apply_elevation_parallax(
    double col,
    double row,
    double layer,
    double coeff = kElevationParallaxCellsPerLayer) noexcept;

// 将 27° 斜视角 M 图配准结果还原为正交地面坐标：向南（row 增大）补偿 coeff * max(0, layer) 格。
[[nodiscard]] GridPoint remove_elevation_parallax(
    double col,
    double row,
    double layer,
    double coeff = kElevationParallaxCellsPerLayer) noexcept;

// ---------------------------------------------------------------------------
// 16×16 绿色加载网格开关帧差分透视拟合与零全景相位锁
// ---------------------------------------------------------------------------

struct PerspectiveGridFit {
    double col0 = 0.0;
    double col_span = 16.0;
    double x0_intercept_norm = 0.0;
    double x0_slope_per_y_norm = 0.0;
    double x1_intercept_norm = 0.0;
    double x1_slope_per_y_norm = 0.0;
    double row0 = 0.0;
    double row1 = 16.0;
    double y0_norm = 0.0;
    double y1_norm = 0.0;

    // 将归一化屏幕坐标投影至当前 16×16 区块内的局部连续坐标 (col, row)。
    [[nodiscard]] std::optional<GridPoint> project(UvPoint anchor_uv) const noexcept;
};

struct PhaseLockWorldGrid {
    int width = 0;
    int height = 0;
    double meters_per_cell = kLevelM;
    int chunk_cells = 16;
};

struct PhaseLockResult {
    GridPoint point{};
    double score = 0.0;
    double second_peak_margin = 0.0;
    double error_cells = 0.0;
    bool used_perspective_grid = true;
    PerspectiveGridFit fit{};
};

// 从同视点 (plain, grid) 开关帧差分提取 16×16 绿色区块线亚像素局部透视模型。
[[nodiscard]] std::optional<PerspectiveGridFit> extract_green_grid_perspective_fit(
    const ImageView& plain,
    const ImageView& grid,
    int chunk_cells = 16,
    std::optional<UvPoint> anchor_uv = std::nullopt);

// 将 16×16 绿线亚块相位 (col_phase_mod, row_phase_mod) 结合先验与高程视差解缠为连续世界网格坐标。
[[nodiscard]] GridPoint green_grid_phase_to_continuous(
    double col_phase_mod,
    double row_phase_mod,
    GridPoint prior_cell,
    double elevation_m = 0.0,
    double meters_per_cell = kLevelM,
    double parallax_cells_per_layer = kPhaseLockParallaxCellsPerLayer,
    double row_offset_cells = 1.0,
    int chunk_cells = 16) noexcept;

// 零全景底图 16×16 绿线相位锁：在先验误差 < ±chunk_cells/2 内反演连续世界网格坐标。
[[nodiscard]] std::optional<PhaseLockResult> resolve_phase_lock_without_atlas(
    const ImageView& plain,
    const ImageView& grid,
    UvPoint anchor_uv,
    GridPoint prior_cell,
    const PhaseLockWorldGrid& world_grid,
    double elevation_m = 0.0,
    double parallax_cells_per_layer = kPhaseLockParallaxCellsPerLayer,
    double row_offset_cells = 1.0);

// ---------------------------------------------------------------------------
// JUMP_RULES_VERSION = 2 台阶转移判定与地形跳边表重建
// ---------------------------------------------------------------------------

enum class StepTransitionKind : std::uint8_t {
    FreeWalk = 0, // |dh| <= 0.33m，可直接平走
    JumpUp = 1,   // +0.33m < dh <= +0.93m，需显式上跳边
    JumpDown = 2, // -1.53m <= dh < -0.33m，需显式下跳边（含单层 -0.60m 跌落）
    Blocked = 3,  // 超出单层上跳 / 双层下跳上限或非有限值
};

struct TerrainJumpEdge {
    int from_gx = 0;
    int from_gy = 0;
    int to_gx = 0;
    int to_gy = 0;
    StepTransitionKind kind = StepTransitionKind::Blocked;
    double delta_height_m = 0.0;
    double cost = 0.0;

    bool operator==(const TerrainJumpEdge& other) const = default;
};

struct TerrainJumpTable {
    int width = 0;
    int height = 0;
    double cell_meters = kLevelM;
    int rules_version = kJumpRulesVersion;
    std::vector<TerrainJumpEdge> edges;
    int up_count = 0;
    int down_count = 0;
};

[[nodiscard]] StepTransitionKind classify_step_transition(double delta_height_m) noexcept;

[[nodiscard]] inline bool needs_jump_edges_rebuild(int cached_rules_version) noexcept {
    return cached_rules_version != kJumpRulesVersion;
}

// 按 JUMP_RULES_VERSION = 2 基于高程场（row-major float）与可走掩码重建显式上下跳边表。
[[nodiscard]] TerrainJumpTable rebuild_terrain_jump_edges(
    int width,
    int height,
    const std::vector<float>& height_m,
    const std::vector<std::uint8_t>& walkable_mask,
    double cell_meters = kLevelM,
    bool include_diagonal = false);

// ---------------------------------------------------------------------------
// 弦段运动学记账、自适应重探预算与运动证据校验
// ---------------------------------------------------------------------------

// 计算国服 CN-0.2 标定转向等效时间损耗（秒）：
// - from_rest=true（静止起步）：0..45°=0.070s、90°=0.260s、180°=0.170s 线性插值；
// - from_rest=false（连续不停顿切弦）：<20°=0s、20..65°=0.035s、65..125°=0.065s、>125°=0.110s。
[[nodiscard]] double chord_turn_overhead_s(double angle_deg, bool from_rest) noexcept;

[[nodiscard]] double chord_hold_duration_s(
    double distance_m,
    double speed_mps = kWalkMps,
    double turn_angle_deg = 0.0,
    bool from_rest = true,
    double modulator_speed_factor = 1.0,
    double min_hold_s = 0.060) noexcept;

[[nodiscard]] double estimate_chord_distance_m(
    double elapsed_s,
    double speed_mps = kWalkMps,
    double turn_angle_deg = 0.0,
    bool from_rest = true,
    double modulator_speed_factor = 1.0) noexcept;

struct ReprobeBudget {
    double distance_budget_m = 14.0;
    double uncertainty_budget_cells = 2.2;

    bool operator==(const ReprobeBudget& other) const = default;
};

[[nodiscard]] ReprobeBudget adaptive_reprobe_budget(double clearance, bool trimmed) noexcept;

enum class ChordMotionVerdict : std::uint8_t {
    VerifiedMotion = 0, // 确认真实前向移动
    Blocked = 1,        // 实证静止顶墙或贴墙侧滑（必须截断/清零推算位移）
    Unverified = 2,     // 低纹理或过短弦段，证据不足但未实证受阻
};

struct ChordMotionEvidence {
    ChordMotionVerdict verdict = ChordMotionVerdict::Unverified;
    bool static_scene_detected = false;
    bool stalled = false;
    bool observed_free_motion = false;

    bool operator==(const ChordMotionEvidence& other) const = default;
};

// 终验弦段真实位移证据：end_motion < 1.0 且 distance_m >= 0.30 时强制判 Blocked（绝不因宽限期误放行）。
[[nodiscard]] ChordMotionEvidence evaluate_chord_motion_evidence(
    double end_motion,
    double distance_m,
    int inliers,
    double eta_fwd,
    bool air_wall_free,
    double eta_lat = 0.0) noexcept;

// ---------------------------------------------------------------------------
// PR #1896 蛇形扫图换行独立重叠共识与 dy > 0.57*h 越界早退
// ---------------------------------------------------------------------------

struct RowTurnOverlapSample {
    int below_tile_id = 0;
    int above_tile_id = 0;
    double dx_px = 0.0;
    double dy_px = 0.0;
    double peak_score = 0.0;
};

enum class RowTurnConsensusStatus : std::uint8_t {
    Accepted = 0,
    InsufficientSupport = 1,
    Conflict = 2,
    OvershootAborted = 3,
};

struct RowTurnConsensusResult {
    bool ok = false;
    RowTurnConsensusStatus status = RowTurnConsensusStatus::InsufficientSupport;
    double dy_px = 0.0;
    double median_peak = 0.0;
    int support_count = 0;
    int distinct_below_tiles = 0;
    int distinct_above_tiles = 0;
    bool exceeded_max_dy = false;
    std::string reason;
};

// PR #1896 换行独立重叠共识评估：
// - 过滤 peak < min_peak (0.31) 与 |dy| <= 2.0px 的弱/无位移样本；
// - 要求上下两行各有 >= 2 张独立瓦片在 tolerance_px (9.0px) 容差内支持同一 dy；
// - 存在同等规模且偏离 > 9.0px 的竞争共识簇或独立双端冲突时判 Conflict；
// - 达成共识后若 |dy| > max_dy_height_ratio * tile_height_px (0.57 * h) 立即判 OvershootAborted。
[[nodiscard]] RowTurnConsensusResult evaluate_row_turn_consensus(
    const std::vector<RowTurnOverlapSample>& samples,
    int tile_height_px,
    double min_peak = kRowTurnMinPeak,
    double tolerance_px = kRowTurnTolerancePx,
    double max_dy_height_ratio = kRowTurnMaxDyHeightRatio);

} // namespace petit::nav
