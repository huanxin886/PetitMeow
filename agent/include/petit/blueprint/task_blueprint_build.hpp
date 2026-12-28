#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/blueprint/blueprint_plan_compiler.hpp"
#include "petit/blueprint/blueprint_snapshot.hpp"
#include "petit/blueprint/world_grid_transform.hpp"

namespace petit::blueprint {

inline constexpr int kBlueprintBuildDefaultBatchLimit = 3;
inline constexpr int kBlueprintBuildMinBatchLimit = 1;
inline constexpr int kBlueprintBuildMaxBatchLimit = 10;

inline constexpr std::string_view kCalibrationGateBlockedCode = "calibration_gate_blocked";
inline constexpr std::string_view kCalibrationGateBlockedMessageCn =
    "B1/B3 真机建设视觉标定门禁尚未就绪，已安全拦截自动落点；请先在预演模式核对差分或在完成实机标定后启用";

// 蓝图包来源筛选（与 resource/interface.json Blueprint_Source 选项对齐）。
enum class BlueprintSourceFilter : std::uint8_t {
    ActivePack = 0,
    UserUpload = 1,
    AiMcp = 2,
};

std::string_view to_string(BlueprintSourceFilter source) noexcept;
std::optional<BlueprintSourceFilter> blueprint_source_from_string(std::string_view text) noexcept;

// 蓝图任务执行模式（默认只读预演 dry_run，绝不盲目执行实机落点）。
enum class BlueprintExecutionMode : std::uint8_t {
    DryRun = 0,
    VerifiedBatch = 1,
};

std::string_view to_string(BlueprintExecutionMode mode) noexcept;
std::optional<BlueprintExecutionMode> blueprint_execution_mode_from_string(std::string_view text) noexcept;

// 冲突与未知格处理策略（兼容 interface.json 的 skip_unknown_safe_only 与简写 skip_unknown）。
enum class BlueprintConflictPolicy : std::uint8_t {
    PauseOnAny = 0,
    SkipUnknownSafeOnly = 1,
};

std::string_view to_string(BlueprintConflictPolicy policy) noexcept;
std::optional<BlueprintConflictPolicy> blueprint_conflict_policy_from_string(std::string_view text) noexcept;

// 施工进度 8 态（与 Kotlin BlueprintContracts.kt TargetProgressState 逐字对齐）。
enum class BlueprintCellState : std::uint8_t {
    AlreadyPresent = 0,
    Pending = 1,
    Unknown = 2,
    WaitingSync = 3,
    Blocked = 4,
    Misplaced = 5,
    Verified = 6,
    Conflict = 7,
};

std::string_view to_string(BlueprintCellState state) noexcept;

// PetitPlanetBlueprintBuild 动作配置（解析 blueprint.json / interface.json / MCP dispatch 参数）。
struct BlueprintBuildConfig {
    BlueprintSourceFilter blueprint_source = BlueprintSourceFilter::ActivePack;
    BlueprintExecutionMode execution_mode = BlueprintExecutionMode::DryRun;
    int batch_limit = kBlueprintBuildDefaultBatchLimit;
    BlueprintConflictPolicy conflict_policy = BlueprintConflictPolicy::PauseOnAny;
    bool verify_island_match = true;
    std::string pack_id;
    std::string target_package;
    std::string island_id;
    // 指定地图位置自动寻路控制：存在本地缓存岛屿地图时先走 NavSession 寻路至蓝图几何中心后再切入建设模式；
    // require_map_navigation=true 时无缓存地图直接零触控安全拦截，绝不在错误位置盲铺。
    bool navigate_to_target = true;
    bool require_map_navigation = false;
    double nav_timeout_s = 150.0;
    std::string map_checkpoint_density = "medium";
    bool auto_jump = true;
    // 单次会话最多铺设格数（0 表示沿用 batch_limit * 9 向后兼容；支持最大 2000 格大尺寸拼豆/钓鱼池连续施工，
    // 仍严格按 batch_limit 频率触发游戏内软盘保存与流水落盘）。
    int max_cells_per_session = 0;
    // 仅供离线单测或显式只读调用覆写目录，生产环境优先由 ActionSession 传入 resolver.overrides_root()。
    std::filesystem::path overrides_dir;
    std::filesystem::path snapshot_dir;
    std::string expected_account_key;
    std::string expected_island_instance_id;
    std::string expected_game_version;
    bool parse_ok = true;
    std::string parse_error;

    static BlueprintBuildConfig from_json(std::string_view json_text);
};

// 蓝图执行上下文：刻意不传入触控接口，在类型层面确保只读预演与未过标定门禁时零盲点落指。
struct BlueprintBuildContext {
    std::filesystem::path overrides_dir;
    std::filesystem::path snapshot_dir;
    std::function<bool()> is_stopping;
    std::function<void(std::string_view)> log;

    bool should_stop() const;
    void emit_log(std::string_view msg) const;
};

// 8 态进度与 KEEP 保护区汇总计数器（分母严格保留 UNKNOWN，严禁把未知判为已完成）。
struct BlueprintProgressSummary {
    std::size_t total_targets = 0;
    std::size_t already_present = 0;
    std::size_t verified = 0;
    std::size_t pending = 0;
    std::size_t unknown = 0;
    std::size_t waiting_sync = 0;
    std::size_t blocked = 0;
    std::size_t misplaced = 0;
    std::size_t conflict = 0;
    std::size_t keep_protected_cells = 0;
    std::size_t keep_violations = 0;

    std::size_t satisfied() const noexcept { return already_present + verified; }
    double satisfaction_rate() const noexcept {
        return total_targets == 0
                   ? 0.0
                   : static_cast<double>(satisfied()) / static_cast<double>(total_targets);
    }
};

struct BlueprintPlannedBatch {
    int batch_index = 0;
    std::vector<std::string> target_ids;
    std::vector<WorldCell> cells;

    std::size_t cell_count() const noexcept {
        return cells.size() >= target_ids.size() ? cells.size() : target_ids.size();
    }
};

struct BlueprintCalibrationGate {
    std::string status = "BLOCKED_CALIBRATION_REQUIRED";
    bool passed = false;
    bool dry_run_allowed = true;
    bool live_write_allowed = false;
    std::string message;
};

struct BlueprintBuildResult {
    bool ok = false;
    bool zero_touch_guaranteed = true;
    bool execution_paused = false;
    bool has_conflicts = false;
    bool calibration_gate_blocked = false;
    bool has_unconfirmed_journal = false;
    std::string stop_code;
    std::string message;

    std::string pack_id;
    std::string pack_name;
    std::string pack_source;
    std::string blueprint_id;
    int revision = 0;
    std::string island_type;
    std::string coordinate_version;
    std::string snapshot_status = "MISSING_WORLD_SNAPSHOT";

    std::size_t target_count = 0;
    std::size_t unique_target_cell_count = 0;
    std::size_t protected_zone_count = 0;
    std::size_t protected_cell_count = 0;

    BlueprintProgressSummary progress{};
    std::vector<std::string> topological_order;
    std::vector<BlueprintPlannedBatch> planned_batches;
    ElevationBuildPlan elevation_plan{};
    WaterBuildPlan water_plan{};
    RoadBuildPlan road_plan{};
    std::vector<std::string> skipped_unknown_target_ids;
    std::vector<std::string> pause_reasons;
    std::vector<std::string> warnings;
    BlueprintCalibrationGate calibration_gate{};

    std::string to_summary_json() const;
};

// 校验 pack_id 安全性（与 BlueprintPackStore.isSafePackId 同构：防路径穿越与裸 UID）。
bool is_safe_blueprint_pack_id(std::string_view pack_id) noexcept;

// B1/B3 真机建设视觉标定门禁评估（当前未获实机标定许可，仅放行只读 dry_run）。
BlueprintCalibrationGate evaluate_b1_b3_calibration_gate() noexcept;

// 执行星球蓝图只读加载、契约/KEEP/依赖无环校验、BPP 只读快照差分、拓扑分批预演与 B1/B3 门禁检查。
BlueprintBuildResult run_planet_blueprint_build(const BlueprintBuildContext& ctx,
                                                const BlueprintBuildConfig& cfg);

// 面向用户日志的结构化中文摘要（供 maa_agent_main.cpp 统一输出至「进度」页签）。
std::string format_blueprint_build_summary_cn(const BlueprintBuildResult& result);

} // namespace petit::blueprint
