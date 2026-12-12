#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "petit/coastal/coastal_contour_tracker.hpp"
#include "petit/tasks.hpp"

namespace petit::coastal {

inline constexpr std::string_view kPetitConfigAckPrefix = "@@PETIT:CONFIG_ACK@@ ";
inline constexpr std::string_view kPetitRiskPrefix = "@@PETIT:RISK@@ ";
inline constexpr std::string_view kPetitStampJsonKey = "_petit_stamp";

// Parses optional `_petit_stamp` from custom_action_param JSON and builds a single-line
// `@@PETIT:CONFIG_ACK@@ {...}` payload matching Kotlin `PiConfigAck` schema.
std::optional<std::string> format_pi_config_ack_line(std::string_view action_name,
                                                     std::string_view custom_action_param_json);

bool emit_pi_config_ack_if_present(const TaskContext& ctx,
                                   std::string_view action_name,
                                   std::string_view custom_action_param_json);

// Emits a `@@PETIT:RISK@@ <category>: <detail>` line and immediately requests MaaTasker stop
// so the mobile Auto-Ops circuit breaker halts execution without blind screen tapping.
void emit_risk_circuit_breaker(const TaskContext& ctx,
                               std::string_view category,
                               std::string_view detail);

enum class CoastalMicroMode {
    FishingSlice,
    BeachcombingSlice,
};

struct CoastalMicroConfig {
    CoastalMicroMode mode = CoastalMicroMode::FishingSlice;
    double max_slice_s = 18.0; // Bounded [1.0, 30.0]s micro-cycle so MaaFw Pipeline interrupts stay responsive.
    int max_ticks = 0;         // Optional deterministic tick cap for offline host unit tests (0 = unlimited).
    double tick_interval_s = 0.12;
    double desired_offset_px_720 = 55.0;
    bool use_contour_2d = true;
    bool enable_tongs = true;
    bool patrol_only = false; // When true, skips fish shadow detection & casting for pure coastal patrol testing.
    bool use_onnx = false; // Mobile default: Tier-0 static multi-illuminant CV primary, on-demand ONNX optional.
    int thermal_infer_stride = 1; // [1, 6]: >1 throttles optional ONNX calls at >=42C while keeping 30FPS static CV.
    std::string target_quality = "all";
    int stall_trigger_ticks = 6;
    OceanSide initial_ocean_side = OceanSide::None;

    static CoastalMicroConfig from_json(std::string_view json_text);
};

enum class CoastalMicroOutcome {
    SlicePatrolled,
    TongsCaught,
    FishCastTriggered,
    FishCastCancelled,
    ObstacleCleared,
    TurnedAround,
    OceanLostNeedNav,
    Stopped,
    CaptureFailed,
};

const char* coastal_micro_outcome_to_string(CoastalMicroOutcome outcome) noexcept;

struct CoastalMicroResult {
    bool ok = true;
    CoastalMicroOutcome outcome = CoastalMicroOutcome::SlicePatrolled;
    OceanSide active_ocean_side = OceanSide::None;
    int ticks_executed = 0;
    int tongs_caught = 0;
    int fish_verified = 0;
    int casts_released = 0;
    int casts_cancelled = 0;
    int obstacle_bypasses = 0;
    int turnarounds = 0;
    double elapsed_s = 0.0;
    std::string message;
};

// Executes one bounded short-cycle coastal patrol / beachcombing / fish-cast micro-slice
// orchestrating all 5 modular C++20 coastal submodules and returning control to MaaFramework.
CoastalMicroResult run_coastal_micro_slice(TaskContext& ctx, const CoastalMicroConfig& cfg);

} // namespace petit::coastal
