#include "petit/task_woodcut_pickup.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../task_internal.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/common/json/json_extract.hpp"
#include "petit/common/math/angle.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/line_route.hpp"
#include "petit/nav/camera_control.hpp"
#include "petit/nav/white_line_navigator.hpp"
#include "petit/nav/woodcut_side.hpp"
#include "petit/network_recovery.hpp"
#include "petit/perception/onnx/chop_viewgen_ai.hpp"
#include "petit/pitch_control.hpp"
#include "petit/task_recovery.hpp"
#include "petit/virtual_joystick.hpp"
#include "woodcut_hold.hpp"

namespace petit {

namespace nav {

PostChopMemoryReconcileResult compute_post_chop_memory_reconcile(
    std::optional<double> mem_rail_x_720,
    std::optional<double> current_rail_x_720,
    bool unshifted_tiles_match_better,
    double cap_px) noexcept {
    PostChopMemoryReconcileResult out{};
    if (!mem_rail_x_720.has_value() || !current_rail_x_720.has_value() || unshifted_tiles_match_better) {
        return out;
    }
    if (!std::isfinite(*mem_rail_x_720) || !std::isfinite(*current_rail_x_720) ||
        !std::isfinite(cap_px) || cap_px <= 0.0) {
        return out;
    }
    const double dx = *current_rail_x_720 - *mem_rail_x_720;
    const double abs_dx = std::abs(dx);
    if (abs_dx > 0.0 && abs_dx <= cap_px) {
        out.applied = true;
        out.dx_720 = dx;
    }
    return out;
}

void reconcile_recovery_after_advance(PostAdvanceRecoveryState& state,
                                      LineAdvanceKind adv_kind,
                                      bool nav_has_prev_rail_x,
                                      std::optional<double> view_rail_x_720,
                                      double lateral_shift_px_720) noexcept {
    const std::optional<double> pre_advance_mem_rail_x = state.mem_rail_x_720;
    state.return_side = 0;
    state.return_budget = 0;
    state.mem_rail_x_720.reset();

    if (adv_kind == LineAdvanceKind::JogReverted && !nav_has_prev_rail_x) {
        std::optional<double> anchor_rail;
        if (view_rail_x_720.has_value() && std::isfinite(*view_rail_x_720)) {
            anchor_rail = *view_rail_x_720;
        } else if (pre_advance_mem_rail_x.has_value() && std::isfinite(*pre_advance_mem_rail_x)) {
            anchor_rail = *pre_advance_mem_rail_x;
        }
        if (anchor_rail.has_value() && std::isfinite(lateral_shift_px_720)) {
            state.mem_rail_x_720 = *anchor_rail + lateral_shift_px_720;
        }
    }
}

bool needs_post_chop_yaw_realign(bool has_rail_x,
                                 int leg_rows_720,
                                 int line_px_720,
                                 std::optional<double> skew_deg,
                                 bool after_pitch_restore) noexcept {
    if (skew_deg.has_value() && !std::isfinite(*skew_deg)) {
        return false;
    }
    if (!has_rail_x) {
        if (!after_pitch_restore && line_px_720 < kLineYawRecoveryMinPx) {
            return false;
        }
        return !skew_deg.has_value() || std::abs(*skew_deg) > kLineYawFallbackDeg;
    }
    return skew_deg.has_value() && leg_rows_720 >= kLineSkewMinRows &&
           std::abs(*skew_deg) > kLineYawRetrimDeg;
}

PostChopRecheckDecision evaluate_post_chop_initial_recheck(
    std::optional<double> rail_x_720,
    double feet_x_720,
    int leg_rows_720,
    int line_px_720,
    std::optional<double> skew_deg,
    bool yaw_realign_allowed,
    double rail_off_road_px,
    double yaw_retrim_deg) noexcept {
    PostChopRecheckDecision out{};
    out.recheck_wait_s = kPostChopNoMoveRecheckS;
    if (!std::isfinite(feet_x_720) || !std::isfinite(rail_off_road_px) || !std::isfinite(yaw_retrim_deg)) {
        return out;
    }
    const bool has_rail = rail_x_720.has_value() && std::isfinite(*rail_x_720) && leg_rows_720 >= 25;
    if (has_rail) {
        if (yaw_realign_allowed && skew_deg.has_value() && std::isfinite(*skew_deg) &&
            leg_rows_720 >= kLineSkewMinRows && std::abs(*skew_deg) > yaw_retrim_deg) {
            out.action = PostChopRecheckAction::NeedsYawRealign;
            out.consumes_lateral_budget = false;
            out.move_side = 0;
            return out;
        }
        const double lat = *rail_x_720 - feet_x_720;
        out.consumes_lateral_budget = false;
        if (std::abs(lat) <= rail_off_road_px) {
            out.action = PostChopRecheckAction::AlreadyCentered;
            out.move_side = 0;
        } else {
            out.action = PostChopRecheckAction::RecenterDirectly;
            out.move_side = (lat > 0.0) ? 1 : -1;
        }
        return out;
    }

    if (yaw_realign_allowed && line_px_720 >= kLineYawRecoveryMinPx &&
        (!skew_deg.has_value() || (std::isfinite(*skew_deg) && std::abs(*skew_deg) > kLineYawFallbackDeg))) {
        out.action = PostChopRecheckAction::NeedsYawRealign;
        out.consumes_lateral_budget = false;
        out.move_side = 0;
        return out;
    }

    out.action = PostChopRecheckAction::SpendLateralStep;
    out.consumes_lateral_budget = true;
    out.move_side = 0;
    return out;
}

} // namespace nav

const char* woodcut_pickup_walk_mode_to_string(WoodcutPickupWalkMode mode) noexcept {
    switch (mode) {
    case WoodcutPickupWalkMode::Forward:
        return "forward";
    case WoodcutPickupWalkMode::Side:
        return "side";
    case WoodcutPickupWalkMode::LowAngle:
        return "low_angle";
    }
    return "forward";
}

bool parse_woodcut_pickup_walk_mode(std::string_view raw, WoodcutPickupWalkMode& out) noexcept {
    const std::string lower = common::to_lower_ascii(common::compact_ascii_ws(raw));
    if (lower.empty() || lower == "forward" || lower == "white_line" || lower == "line") {
        out = WoodcutPickupWalkMode::Forward;
        return true;
    }
    if (lower == "side" || lower == "side_left" || lower == "side_right") {
        out = WoodcutPickupWalkMode::Side;
        return true;
    }
    if (lower == "low_angle" || lower == "low_angle_backward") {
        out = WoodcutPickupWalkMode::LowAngle;
        return true;
    }
    return false;
}

WoodcutPickupWalkMode WoodcutPickupConfig::parsed_walk_mode() const noexcept {
    WoodcutPickupWalkMode mode = WoodcutPickupWalkMode::Forward;
    (void)parse_woodcut_pickup_walk_mode(walk_mode, mode);
    return mode;
}

WoodcutPickupConfig WoodcutPickupConfig::from_json(const JsonValue& p) {
    WoodcutPickupConfig cfg{};
    if (p.is_null()) {
        return cfg;
    }
    if (!p.is_object()) {
        cfg.valid = false;
        return cfg;
    }

    if (const JsonValue* wm = p.find("walk_mode"); wm != nullptr) {
        if (!wm->is_string()) {
            cfg.valid = false;
        } else {
            const std::string raw_wm = common::to_lower_ascii(common::compact_ascii_ws(wm->as_string()));
            WoodcutPickupWalkMode parsed = WoodcutPickupWalkMode::Forward;
            if (!parse_woodcut_pickup_walk_mode(raw_wm, parsed)) {
                cfg.valid = false;
            } else {
                cfg.walk_mode = woodcut_pickup_walk_mode_to_string(parsed);
                if (raw_wm == "side_left") {
                    cfg.tree_side = "left";
                } else if (raw_wm == "side_right") {
                    cfg.tree_side = "right";
                }
            }
        }
    } else {
        const std::string route_style =
            common::to_lower_ascii(common::compact_ascii_ws(common::json_string(p, "route_style", "")));
        const std::string line_walk =
            common::to_lower_ascii(common::compact_ascii_ws(common::json_string(p, "line_walk", "")));
        if (route_style == "low_angle_backward" || route_style == "low_angle") {
            cfg.walk_mode = "low_angle";
        } else if (line_walk == "side" || line_walk == "side_left" || line_walk == "side_right") {
            cfg.walk_mode = "side";
            if (line_walk == "side_right") {
                cfg.tree_side = "right";
            } else if (line_walk == "side_left") {
                cfg.tree_side = "left";
            }
        }
    }

    cfg.back = common::json_bool(p, "back", false);

    // 优先读取分钟级选项（兼容 UI 选项覆写默认 pipeline 中的 max_duration_s）。
    if (p.contains("max_duration_minutes") || p.contains("max_minutes")) {
        const char* key = p.contains("max_duration_minutes") ? "max_duration_minutes" : "max_minutes";
        const double mins = common::json_double(p, key, -1.0);
        if (!std::isfinite(mins) || mins <= 0.0) {
            cfg.valid = false;
        } else {
            cfg.max_duration_s = std::clamp(mins * 60.0, 1.0, 86400.0);
        }
    } else if (p.contains("max_duration_s")) {
        const double dur = common::json_double(p, "max_duration_s", -1.0);
        if (!std::isfinite(dur) || dur <= 0.0) {
            cfg.valid = false;
        } else {
            cfg.max_duration_s = std::clamp(dur, 1.0, 86400.0);
        }
    }

    if (p.contains("max_cells")) {
        const double cells = common::json_double(p, "max_cells", -1.0);
        if (!std::isfinite(cells) || cells <= 0.0) {
            cfg.valid = false;
        } else {
            cfg.max_cells = std::clamp(cells, 1.0, 50000.0);
        }
    }

    if (p.contains("line_detector")) {
        const std::string det =
            common::to_lower_ascii(common::compact_ascii_ws(common::json_string(p, "line_detector", "")));
        if (det == "ai" || det == "cv") {
            cfg.line_detector = det;
        } else {
            cfg.valid = false;
        }
    }

    if (p.contains("tree_side")) {
        const std::string side =
            common::to_lower_ascii(common::compact_ascii_ws(common::json_string(p, "tree_side", "")));
        if (side == "left" || side == "right") {
            cfg.tree_side = side;
        } else if (!side.empty()) {
            cfg.valid = false;
        }
    }

    if (const JsonValue* pv = p.find("low_angle_pitch_u"); pv != nullptr) {
        std::optional<double> parsed_u;
        if (pv->is_string()) {
            parsed_u = parse_low_angle_pitch_u(pv->as_string());
        } else if (pv->is_number()) {
            parsed_u = normalize_low_angle_pitch_u(pv->as_double(-1.0));
        }
        if (parsed_u.has_value() && is_valid_low_angle_pitch_u(*parsed_u)) {
            cfg.low_angle_pitch_u = *parsed_u;
        } else {
            cfg.valid = false;
        }
    } else if (const JsonValue* pu = p.find("pitch_u"); pu != nullptr) {
        std::optional<double> parsed_u;
        if (pu->is_string()) {
            parsed_u = parse_low_angle_pitch_u(pu->as_string());
        } else if (pu->is_number()) {
            parsed_u = normalize_low_angle_pitch_u(pu->as_double(-1.0));
        }
        if (parsed_u.has_value() && is_valid_low_angle_pitch_u(*parsed_u)) {
            cfg.low_angle_pitch_u = *parsed_u;
        } else {
            cfg.valid = false;
        }
    }

    if (p.contains("walk_step_s")) {
        const double step_s = common::json_double(p, "walk_step_s", -1.0);
        if (!std::isfinite(step_s) || step_s <= 0.0) {
            cfg.valid = false;
        } else {
            cfg.walk_step_s = std::clamp(step_s, 0.08, 1.0);
        }
    }

    cfg.sunrise = std::clamp(common::json_int(p, "sunrise", 420), 0, 1440);
    cfg.sunset = std::clamp(common::json_int(p, "sunset", 960), 0, 1440);
    return cfg;
}

WoodcutPickupConfig WoodcutPickupConfig::from_json(std::string_view json_text) {
    if (common::compact_ascii_ws(json_text).empty()) {
        return WoodcutPickupConfig{};
    }
    const auto parsed = parse_json(json_text);
    if (!parsed.ok()) {
        WoodcutPickupConfig invalid{};
        invalid.valid = false;
        return invalid;
    }
    return from_json(parsed.value);
}

const char* drop_pickup_stop_reason_to_string(DropPickupStopReason reason) noexcept {
    switch (reason) {
    case DropPickupStopReason::None:
        return "none";
    case DropPickupStopReason::RouteEnd:
        return "route_end";
    case DropPickupStopReason::NoMoreDrops:
        return "no_more_drops";
    case DropPickupStopReason::TooLong:
        return "too_long";
    case DropPickupStopReason::Blocked:
        return "blocked";
    case DropPickupStopReason::StuckSpot:
        return "stuck_spot";
    case DropPickupStopReason::LineLost:
        return "line_lost";
    case DropPickupStopReason::NoStartLine:
        return "no_start_line";
    case DropPickupStopReason::EmptyFrame:
        return "empty_frame";
    case DropPickupStopReason::NetworkDisconnected:
        return "network_disconnected";
    case DropPickupStopReason::DetectorUnavailable:
        return "detector_unavailable";
    case DropPickupStopReason::ModelUnavailable:
        return "model_unavailable";
    case DropPickupStopReason::InvalidConfig:
        return "invalid_config";
    case DropPickupStopReason::Stopped:
        return "stopped";
    case DropPickupStopReason::Timeout:
        return "timeout";
    }
    return "unknown";
}

DropSideClassification classify_drop_side(std::optional<double> name_center_x,
                                          double rail_x,
                                          double grid_step_x) noexcept {
    DropSideClassification out{};
    if (!name_center_x.has_value() || !std::isfinite(*name_center_x) ||
        !std::isfinite(rail_x) || !std::isfinite(grid_step_x) || grid_step_x <= 0.0) {
        return out;
    }
    const double dx = *name_center_x - rail_x;
    if (std::abs(dx) < 0.5 * grid_step_x) {
        out.side = DropSide::Center;
        out.should_check_other_side = false;
        out.other_side_dir = 0;
        return out;
    }
    if (dx < 0.0) {
        out.side = DropSide::Left;
        out.should_check_other_side = true;
        out.other_side_dir = 1; // 掉落物在左侧，拾取后转向右侧查验另一侧
    } else {
        out.side = DropSide::Right;
        out.should_check_other_side = true;
        out.other_side_dir = -1; // 掉落物在右侧，拾取后转向左侧查验另一侧
    }
    out.tap_duration_s = DropPickupTracker::kOtherSideTapS;
    out.prompt_wait_s = DropPickupTracker::kPromptShowsS;
    return out;
}

std::optional<double> extract_offered_drop_x_720(const std::vector<OcrHit>& hits,
                                                 double scale) noexcept {
    const double inv_s = (std::isfinite(scale) && scale > 0.1) ? (1.0 / scale) : 1.0;
    for (const auto& hit : hits) {
        const double h_720 = static_cast<double>(hit.box.h) * inv_s;
        if (hit.score >= 0.6 && h_720 >= 16.0 && h_720 <= 34.0) {
            const double right_720 = static_cast<double>(hit.box.x + hit.box.w) * inv_s;
            return right_720 - static_cast<double>(DropPickupTracker::kDropNameTipPx);
        }
    }
    return std::nullopt;
}

bool should_back_to_corner_end(bool under_feet,
                               bool behind_capped,
                               double behind_px,
                               std::optional<double> gap_behind_px,
                               double grid_step_y) noexcept {
    if (under_feet || !behind_capped || !gap_behind_px.has_value()) {
        return false;
    }
    if (!std::isfinite(behind_px) || !std::isfinite(*gap_behind_px) ||
        !std::isfinite(grid_step_y) || grid_step_y <= 0.0) {
        return false;
    }
    return (behind_px - *gap_behind_px) >= 0.5 * grid_step_y;
}

GroundSpotSignature compute_ground_spot_signature(const ImageView& frame_bgr) {
    GroundSpotSignature sig{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || frame_bgr.width() < 64 || frame_bgr.height() < 36) {
        return sig;
    }
    // 降采样到 320x180 灰度（对应 640x360 的 1/2 步长），保证纯 C++ 块匹配 < 1ms 且与 640x360 区域 1:1 对齐。
    constexpr int kW = 320;
    constexpr int kH = 180;
    std::vector<float> gray(static_cast<std::size_t>(kW * kH), 0.0f);
    const int src_w = frame_bgr.width();
    const int src_h = frame_bgr.height();
    const int ch = frame_bgr.channels();

    for (int y = 0; y < kH; ++y) {
        const int sy0 = (y * src_h) / kH;
        const int sy1 = std::max(sy0 + 1, ((y + 1) * src_h) / kH);
        const int sy_mid = std::min(src_h - 1, (sy0 + sy1) / 2);
        const std::uint8_t* row = frame_bgr.row(sy_mid);
        for (int x = 0; x < kW; ++x) {
            const int sx0 = (x * src_w) / kW;
            const int sx1 = std::max(sx0 + 1, ((x + 1) * src_w) / kW);
            const int sx_mid = std::min(src_w - 1, (sx0 + sx1) / 2);
            const std::uint8_t* px = row + static_cast<std::size_t>(sx_mid) * static_cast<std::size_t>(ch);
            const float luma = 0.114f * static_cast<float>(px[0]) +
                               0.587f * static_cast<float>(px[1]) +
                               0.299f * static_cast<float>(px[2]);
            gray[static_cast<std::size_t>(y * kW + x)] = luma;
        }
    }

    std::vector<float> dx_map(static_cast<std::size_t>(kW * kH), 0.0f);
    std::vector<float> dy_map(static_cast<std::size_t>(kW * kH), 0.0f);
    for (int y = 1; y + 1 < kH; ++y) {
        for (int x = 1; x + 1 < kW; ++x) {
            const auto at = [&](int yy, int xx) -> float {
                return gray[static_cast<std::size_t>(yy * kW + xx)];
            };
            const float gx = -at(y - 1, x - 1) + at(y - 1, x + 1)
                             - 2.0f * at(y, x - 1) + 2.0f * at(y, x + 1)
                             - at(y + 1, x - 1) + at(y + 1, x + 1);
            const float gy = -at(y - 1, x - 1) - 2.0f * at(y - 1, x) - at(y - 1, x + 1)
                             + at(y + 1, x - 1) + 2.0f * at(y + 1, x) + at(y + 1, x + 1);
            const std::size_t idx = static_cast<std::size_t>(y * kW + x);
            dx_map[idx] = gx;
            dy_map[idx] = gy;
        }
    }

    // 遮蔽右侧拾取提示区（640x360: y∈[165,265), x>=410 -> 320x180: y∈[82,133), x>=205）。
    for (int y = 82; y < 133; ++y) {
        for (int x = 205; x < kW; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y * kW + x);
            dx_map[idx] = 0.0f;
            dy_map[idx] = 0.0f;
        }
    }

    // 8 块地面网格（对齐 640x360: y={100,145,190,235}, h=45, x={115,370}, w=155 -> 320x180: w=77, h=22）。
    constexpr std::array<int, 4> kBlockYs = {50, 72, 95, 117};
    constexpr std::array<int, 2> kBlockXs = {57, 185};
    constexpr int kBW = GroundSpotSignature::kBlockW;
    constexpr int kBH = GroundSpotSignature::kBlockH;

    int bi = 0;
    for (int by : kBlockYs) {
        for (int bx : kBlockXs) {
            auto& bgx = sig.gx[static_cast<std::size_t>(bi)];
            auto& bgy = sig.gy[static_cast<std::size_t>(bi)];
            bgx.resize(static_cast<std::size_t>(kBW * kBH), 0.0f);
            bgy.resize(static_cast<std::size_t>(kBW * kBH), 0.0f);
            for (int r = 0; r < kBH; ++r) {
                for (int c = 0; c < kBW; ++c) {
                    const std::size_t src_idx = static_cast<std::size_t>((by + r) * kW + (bx + c));
                    const std::size_t dst_idx = static_cast<std::size_t>(r * kBW + c);
                    bgx[dst_idx] = dx_map[src_idx];
                    bgy[dst_idx] = dy_map[src_idx];
                }
            }
            ++bi;
        }
    }
    sig.valid = true;
    return sig;
}

namespace {

double block_zncc_at_shift(const std::vector<float>& a,
                           const std::vector<float>& b,
                           int w,
                           int h,
                           int margin,
                           int sx,
                           int sy) noexcept {
    const int x0 = margin;
    const int y0 = margin;
    const int x1 = w - margin;
    const int y1 = h - margin;
    if (x1 <= x0 || y1 <= y0) {
        return 0.0;
    }
    const int count = (x1 - x0) * (y1 - y0);
    double sum_a = 0.0;
    double sum_b = 0.0;
    for (int y = y0; y < y1; ++y) {
        const int by = y + sy;
        for (int x = x0; x < x1; ++x) {
            sum_a += static_cast<double>(a[static_cast<std::size_t>(y * w + x)]);
            sum_b += static_cast<double>(b[static_cast<std::size_t>(by * w + (x + sx))]);
        }
    }
    const double mean_a = sum_a / static_cast<double>(count);
    const double mean_b = sum_b / static_cast<double>(count);

    double num = 0.0;
    double da2 = 0.0;
    double db2 = 0.0;
    for (int y = y0; y < y1; ++y) {
        const int by = y + sy;
        for (int x = x0; x < x1; ++x) {
            const double va = static_cast<double>(a[static_cast<std::size_t>(y * w + x)]) - mean_a;
            const double vb = static_cast<double>(b[static_cast<std::size_t>(by * w + (x + sx))]) - mean_b;
            num += va * vb;
            da2 += va * va;
            db2 += vb * vb;
        }
    }
    const double denom = std::sqrt(da2 * db2);
    if (denom < 1e-6) {
        return 0.0;
    }
    return num / denom;
}

} // namespace

bool is_same_ground_spot(const GroundSpotSignature& a,
                         const GroundSpotSignature& b,
                         int within_px) noexcept {
    if (!a.valid || !b.valid) {
        return false;
    }
    constexpr int kBW = GroundSpotSignature::kBlockW;
    constexpr int kBH = GroundSpotSignature::kBlockH;
    // 320x180 相对 1280x720 为 1/4 尺度，因此 within_px 对应偏移半径 max(1, within_px / 4)。
    const int margin = std::clamp(within_px / 4, 1, 5);
    double best_median = -1.0;

    for (int sy = -margin; sy <= margin; ++sy) {
        for (int sx = -margin; sx <= margin; ++sx) {
            std::array<double, GroundSpotSignature::kBlockCount> scores{};
            for (int bi = 0; bi < GroundSpotSignature::kBlockCount; ++bi) {
                const auto idx = static_cast<std::size_t>(bi);
                const double ncc_x = block_zncc_at_shift(a.gx[idx], b.gx[idx], kBW, kBH, margin, sx, sy);
                const double ncc_y = block_zncc_at_shift(a.gy[idx], b.gy[idx], kBW, kBH, margin, sx, sy);
                scores[idx] = std::min(ncc_x, ncc_y);
            }
            std::sort(scores.begin(), scores.end());
            const double med = 0.5 * (scores[3] + scores[4]);
            if (med > best_median) {
                best_median = med;
            }
        }
    }
    return best_median >= DropPickupTracker::kSpotAlikeMin;
}

// ---- DropPickupTracker 实现 ----

DropPickupTracker::DropPickupTracker(double max_cells, bool trees_both_sides) noexcept {
    reset(max_cells, trees_both_sides);
}

void DropPickupTracker::reset(double max_cells, bool trees_both_sides) noexcept {
    max_cells_ = (std::isfinite(max_cells) && max_cells > 0.0) ? max_cells : kLongestCells;
    trees_both_sides_ = trees_both_sides;
    holds_ = 0;
    looks_ = 0;
    walked_cells_ = 0.0;
    last_look_held_ = false;
    last_hold_end_s_ = 0.0;
    sides_mask_ = 0;
    pass_looks_ = 0;
    pass_until_ = 0;
    stuck_spot_confirmations_ = 0;
    stop_reason_ = DropPickupStopReason::None;
    corners_.clear();
    recent_gone_.clear();
    recent_spot_ids_.clear();
    recent_spot_sigs_.clear();
}

void DropPickupTracker::record_pickup_hold(double now_s,
                                           std::optional<double> drop_name_x,
                                           double rail_x) {
    last_hold_end_s_ = now_s;
    ++holds_;
    corners_.clear();
    if (!trees_both_sides_) {
        sides_mask_ = 3;
        return;
    }
    const DropSideClassification cls = classify_drop_side(drop_name_x, rail_x, kGridStepX);
    if (cls.side == DropSide::Left) {
        sides_mask_ |= 1;
    } else if (cls.side == DropSide::Right) {
        sides_mask_ |= 2;
    } else {
        sides_mask_ = 3;
    }
}

DropPickupStopReason DropPickupTracker::record_look(double gone_cells,
                                                    bool motion_confirmed,
                                                    bool held_this_look,
                                                    double now_s,
                                                    std::optional<double> drop_name_x,
                                                    double rail_x) {
    ++looks_;
    const double eff_gone =
        (motion_confirmed && std::isfinite(gone_cells)) ? gone_cells : 0.0;
    walked_cells_ += eff_gone;
    const bool from_drop = last_look_held_;
    const bool allow_hold = (looks_ > pass_until_) && held_this_look;
    last_look_held_ = allow_hold;

    if (allow_hold) {
        record_pickup_hold(now_s, drop_name_x, rail_x);
        return stop_reason_;
    }

    sides_mask_ = 0;
    if (!from_drop) {
        if (static_cast<int>(recent_gone_.size()) >= kBlockedLooks) {
            recent_gone_.pop_front();
        }
        recent_gone_.push_back(eff_gone);
    }
    return check_progress();
}

DropPickupStopReason DropPickupTracker::check_progress() noexcept {
    if (static_cast<int>(recent_gone_.size()) == kBlockedLooks) {
        double sum = 0.0;
        for (double v : recent_gone_) {
            sum += v;
        }
        if (sum < kBlockedCells) {
            stop_reason_ = DropPickupStopReason::Blocked;
            return stop_reason_;
        }
    }
    if (walked_cells_ >= max_cells_) {
        stop_reason_ = DropPickupStopReason::TooLong;
        return stop_reason_;
    }
    return stop_reason_;
}

DropPickupTracker::OtherSidePlan DropPickupTracker::consume_other_side_plan(double now_s) noexcept {
    OtherSidePlan plan{};
    if (looks_ < pass_until_) {
        return plan;
    }
    // 仅当本步只拾取了单侧（bit0 或 bit1 之一）时才转向对侧补查。
    if (sides_mask_ != 1 && sides_mask_ != 2) {
        return plan;
    }
    plan.should_tap = true;
    plan.tap_dir = (sides_mask_ == 2) ? -1 : 1; // 仅拾取了右侧(2) -> 向左(-1)；仅拾取了左侧(1) -> 向右(+1)
    sides_mask_ = 3; // 标记双侧已查，避免同一停步来回摆动
    const double elapsed = now_s - last_hold_end_s_;
    plan.pre_wait_s = (elapsed < kKeysAgainS) ? std::max(0.0, kKeysAgainS - elapsed) : 0.0;
    plan.tap_duration_s = kOtherSideTapS;
    plan.prompt_wait_s = kPromptShowsS;
    return plan;
}

DropPickupStopReason DropPickupTracker::record_turn(int quarter_dir, double cells_walked) {
    if (quarter_dir == 0 || !std::isfinite(cells_walked)) {
        return stop_reason_;
    }
    walked_cells_ = std::max(walked_cells_, cells_walked);
    corners_.push_back(TurnRecord{quarter_dir, cells_walked});
    const std::size_t m = corners_.size();
    // 至少 2*n + 1 个拐角（1 个起算锚点 + 连续 2 圈各 n 个拐角）才能比对连续两圈周长。
    for (std::size_t n = 4; 2 * n + 1 <= m; ++n) {
        int sum_last = 0;
        bool seq_match = true;
        for (std::size_t i = 0; i < n; ++i) {
            const int cur = corners_[m - n + i].quarter_dir;
            const int prev = corners_[m - 2 * n + i].quarter_dir;
            sum_last += cur;
            if (cur != prev) {
                seq_match = false;
                break;
            }
        }
        if (seq_match && std::abs(sum_last) == 4) {
            const double lap = corners_[m - 1].cells_walked - corners_[m - 1 - n].cells_walked;
            const double prev_lap =
                corners_[m - 1 - n].cells_walked - corners_[m - 1 - 2 * n].cells_walked;
            if (std::abs(lap - prev_lap) <= kSameLapCells) {
                stop_reason_ = DropPickupStopReason::NoMoreDrops;
                return stop_reason_;
            }
        }
    }
    return stop_reason_;
}

DropPickupStopReason DropPickupTracker::record_turn(int quarter_dir) {
    return record_turn(quarter_dir, walked_cells_);
}

DropPickupStopReason DropPickupTracker::activate_stuck_spot_pass_by() noexcept {
    const bool soon = (pass_until_ > 0) && ((looks_ - pass_until_) <= kPassSoonLooks);
    pass_looks_ = std::max(kPassLooks, soon ? (2 * pass_looks_) : 0);
    pass_until_ = looks_ + pass_looks_;
    ++stuck_spot_confirmations_;
    if (stuck_spot_confirmations_ >= kMaxConsecutiveStuckSpots) {
        stop_reason_ = DropPickupStopReason::StuckSpot;
    }
    return stop_reason_;
}

DropPickupTracker::StuckSpotCheckResult DropPickupTracker::record_hold_spot_id(
    std::uint64_t spot_id,
    int stay_holds_unchanged,
    bool prompt_still_offered) {
    StuckSpotCheckResult res{};
    recent_spot_ids_.push_back(spot_id);
    while (static_cast<int>(recent_spot_ids_.size()) > kEndsKept) {
        recent_spot_ids_.pop_front();
    }
    int matches = 0;
    for (std::uint64_t id : recent_spot_ids_) {
        if (id == spot_id) {
            ++matches;
        }
    }
    if (matches < kSpotHolds) {
        return res;
    }
    res.suspected = true;
    if (stay_holds_unchanged >= kStayHolds && prompt_still_offered) {
        res.confirmed_stuck = true;
        res.should_pass_by = true;
        res.stop_reason = activate_stuck_spot_pass_by();
    } else {
        stuck_spot_confirmations_ = 0;
    }
    return res;
}

bool DropPickupTracker::push_spot_signature_and_check_suspect(const GroundSpotSignature& spot) {
    if (!spot.valid) {
        return false;
    }
    recent_spot_sigs_.push_back(spot);
    while (static_cast<int>(recent_spot_sigs_.size()) > kEndsKept) {
        recent_spot_sigs_.pop_front();
    }
    int matches = 0;
    for (const auto& prev : recent_spot_sigs_) {
        if (is_same_ground_spot(prev, spot, kSpotNearPx)) {
            ++matches;
        }
    }
    return matches >= kSpotHolds;
}

DropPickupStopReason DropPickupTracker::confirm_stuck_spot() {
    return activate_stuck_spot_pass_by();
}

// ---- 运行时独立「拾取砍树掉落物」实现 ----

namespace {

std::string stop_reason_message_zh(DropPickupStopReason reason,
                                   WoodcutPickupWalkMode mode,
                                   int holds,
                                   double max_cells) {
    const std::string count_suffix = "（长按拾取 " + std::to_string(holds) + " 次）";
    auto face_hint = [&]() -> std::string {
        switch (mode) {
        case WoodcutPickupWalkMode::Forward:
            return "把镜头转到还没捡的那段白线朝屏幕上方";
        case WoodcutPickupWalkMode::Side:
            return "把镜头转到树在屏幕上方";
        case WoodcutPickupWalkMode::LowAngle:
            return "把镜头转到还没捡的那段白线从脚下伸向屏幕下方";
        }
        return "把镜头转到白线朝屏幕上方";
    };
    switch (reason) {
    case DropPickupStopReason::RouteEnd:
        return "已走到白线尽头，拾取完成" + count_suffix + "。";
    case DropPickupStopReason::NoMoreDrops:
        return "路首尾相连，连着绕了两圈都没有掉落物，拾取完成" + count_suffix + "。";
    case DropPickupStopReason::StuckSpot:
        return "连续多处掉落物长按均无法拾取（背包可能已满或被障碍挡住），已安全停止" + count_suffix + "。";
    case DropPickupStopReason::TooLong:
        return "走了 " + std::to_string(static_cast<int>(std::lround(max_cells))) +
               " 格还没走完（多半是闭环且有捡不起来的掉落物，背包可能满了），拾取停止" + count_suffix + "。";
    case DropPickupStopReason::Blocked:
        return "连着 " + std::to_string(DropPickupTracker::kBlockedLooks) +
               " 步几乎没往前走（多半被挡住了，或认不准白线往哪走），拾取停止" + count_suffix +
               "。要接着捡：站回白线上，" + face_hint() + "，再单独运行「拾取砍树掉落物」。";
    case DropPickupStopReason::LineLost:
        return "看不到脚下的白线了，拾取停止" + count_suffix + "。要接着捡：站回白线上，" + face_hint() + "。";
    case DropPickupStopReason::NoStartLine:
        return "脚下没认出白线，拾取停止" + count_suffix + "。请站在白线上，" + face_hint() + "后再启动。";
    case DropPickupStopReason::EmptyFrame:
        return "没有拿到游戏画面，拾取停止" + count_suffix + "。";
    case DropPickupStopReason::NetworkDisconnected:
        return "网络断开且未能恢复，拾取停止" + count_suffix + "。";
    case DropPickupStopReason::DetectorUnavailable:
        return "拾取检测器不可用（OCR 未就绪），无法识别「拾取」提示。";
    case DropPickupStopReason::ModelUnavailable:
        return "未加载低俯角识别模型（chop_viewgen_seg.onnx），无法按低俯角模式沿线拾取。";
    case DropPickupStopReason::InvalidConfig:
        return "拾取砍树掉落物参数无效，请检查行走模式与时长/格数配置。";
    case DropPickupStopReason::Timeout:
        return "已到达设定的最长运行时长，拾取停止" + count_suffix + "。";
    case DropPickupStopReason::Stopped:
    case DropPickupStopReason::None:
        return "拾取已停止" + count_suffix + "。";
    }
    return "拾取已停止" + count_suffix + "。";
}

bool is_stop_reason_success(DropPickupStopReason reason) noexcept {
    return reason == DropPickupStopReason::RouteEnd || reason == DropPickupStopReason::NoMoreDrops;
}

TaskResult make_pickup_result(DropPickupStopReason reason,
                              WoodcutPickupWalkMode mode,
                              int holds,
                              double cells,
                              double max_cells,
                              std::string custom_msg = {}) {
    TaskResult r{};
    r.stop_reason = reason;
    r.stop_reason_code = drop_pickup_stop_reason_to_string(reason);
    r.succeeded = is_stop_reason_success(reason);
    r.ok = r.succeeded;
    r.pickup_holds = holds;
    r.cells_walked = cells;
    r.message = custom_msg.empty() ? stop_reason_message_zh(reason, mode, holds, max_cells)
                                   : std::move(custom_msg);
    return r;
}

// 共享的沿线拾取交互会话：严格只识别并长按允许的「拾取」胶囊，绝不挥斧、绝不补食。
class DropPickupSession {
public:
    DropPickupSession(TaskContext& ctx,
                      double max_cells,
                      VirtualJoystick& joy,
                      double deadline_s,
                      bool trees_both_sides)
        : ctx_(ctx),
          joy_(joy),
          deadline_s_(deadline_s),
          safe_(ctx.mapper->safe_rect()),
          width_(ctx.mapper->frame_width()),
          height_(ctx.mapper->frame_height()),
          scale_(std::max(0.25, safe_.h / 720.0)),
          tracker_(max_cells, trees_both_sides) {}

    [[nodiscard]] double now() const { return ctx_.clock->now_s(); }
    [[nodiscard]] double scale() const noexcept { return scale_; }
    [[nodiscard]] bool timed_out() const { return now() >= deadline_s_; }
    [[nodiscard]] bool stopped() const {
        return ctx_.should_stop() || timed_out() ||
               ctx_.mapper->safe_rect() != safe_ ||
               ctx_.mapper->frame_width() != width_ ||
               ctx_.mapper->frame_height() != height_;
    }

    void wait(double s) {
        (void)common::sleep_interruptible(
            ctx_.clock, s, [this]() { return stopped(); }, 0.05);
    }

    [[nodiscard]] Image capture() {
        if (stopped()) return {};
        auto f = ctx_.frames->capture();
        if (!f.ok() || f.value.empty() || f.value.width() != width_ || f.value.height() != height_ ||
            f.value.channels() < 3) {
            return {};
        }
        return std::move(f.value);
    }

    [[nodiscard]] bool has_allowed_pickup_pill(const ImageView& frame, Point* out_click = nullptr) {
        if (!ctx_.ocr || !ctx_.mapper || frame.empty() || stopped()) {
            return false;
        }
        for (const Rect& box : PickupDetector::detect_dark_interact_pills(frame, *ctx_.mapper)) {
            if (stopped()) return false;
            const auto hits = petit::detail::ocr_roi(ctx_, frame, box);
            if (nav::is_woodcut_interact_pill_allowed(hits, /*shake=*/false)) {
                if (out_click != nullptr) {
                    *out_click = box.center();
                }
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::optional<double> read_drop_name_x_720(const ImageView& frame) {
        if (!ctx_.ocr || !ctx_.mapper || frame.empty() || stopped()) {
            return std::nullopt;
        }
        const Rect roi = ctx_.mapper->map_720(
            static_cast<double>(DropPickupTracker::kDropNameRoi.x),
            static_cast<double>(DropPickupTracker::kDropNameRoi.y),
            static_cast<double>(DropPickupTracker::kDropNameRoi.w),
            static_cast<double>(DropPickupTracker::kDropNameRoi.h));
        const auto hits = petit::detail::ocr_roi(ctx_, frame, roi);
        return extract_offered_drop_x_720(hits, scale_);
    }

    // 执行单次长按拾取，成功长按返回 true 并按 kHoldSettleS(0.14s) 稳帧。
    bool execute_single_hold(const ImageView& frame, std::optional<double>* out_drop_x = nullptr) {
        Point click_pt{};
        if (!has_allowed_pickup_pill(frame, &click_pt)) {
            return false;
        }
        if (out_drop_x != nullptr) {
            *out_drop_x = read_drop_name_x_720(frame);
        }
        joy_.release_all(TouchReleaseReason::Interact);
        const bool ok = common::hold_click_action(
            ctx_.touch,
            ctx_.clock,
            click_pt.x,
            click_pt.y,
            nav::kWoodcutPickupHoldSeconds,
            [this]() { return stopped(); });
        if (!ok || stopped()) {
            return false;
        }
        wait(DropPickupTracker::kHoldSettleS);
        return !stopped();
    }

    // 每步调用一次：检查并拾取当前画面掉落物，执行满包卡点复核与进度守卫。
    // 返回 true 表示本步执行了长按拾取（调用方应回线并在需要时转向对侧）；false 表示继续前行。
    bool pick_on_frame(Image& frame, double gone_cells, double rail_x_720 = DropPickupTracker::kPlayerTileCenterX) {
        const bool motion_ok =
            last_look_frame_.empty() ? true : route_frame_changed(last_look_frame_.view(), frame.view());
        last_look_frame_ = frame.clone();

        const bool skip_now = tracker_.looks() + 1 <= tracker_.pass_until();
        std::optional<double> drop_x;
        bool held = false;
        if (!skip_now) {
            held = execute_single_hold(frame.view(), &drop_x);
        }
        const DropPickupStopReason reason =
            tracker_.record_look(gone_cells, motion_ok, held, now(), drop_x, rail_x_720);
        if (reason != DropPickupStopReason::None) {
            return false;
        }
        if (!held) {
            return false;
        }

        // 满包/障碍卡点复核（kEndsKept=12, kSpotHolds=3, kStayHolds=3）。
        Image after = capture();
        if (after.empty()) {
            return true;
        }
        frame = after.clone();
        const GroundSpotSignature spot = compute_ground_spot_signature(after.view());
        if (tracker_.push_spot_signature_and_check_suspect(spot)) {
            bool stayed_all = true;
            Image cur = std::move(after);
            for (int k = 0; k < DropPickupTracker::kStayHolds && !stopped(); ++k) {
                std::optional<double> verify_x;
                if (!execute_single_hold(cur.view(), &verify_x)) {
                    stayed_all = false;
                    break;
                }
                tracker_.record_pickup_hold(now(), verify_x, rail_x_720);
                Image nxt = capture();
                if (nxt.empty()) {
                    stayed_all = false;
                    break;
                }
                const GroundSpotSignature nxt_sig = compute_ground_spot_signature(nxt.view());
                if (!is_same_ground_spot(spot, nxt_sig, DropPickupTracker::kSpotStillPx)) {
                    stayed_all = false;
                    frame = std::move(nxt);
                    break;
                }
                cur = std::move(nxt);
                frame = cur.clone();
            }
            if (stayed_all && !stopped() && has_allowed_pickup_pill(frame.view())) {
                const DropPickupStopReason stuck_r = tracker_.confirm_stuck_spot();
                petit::detail::emit_info(
                    ctx_, "拾取砍树掉落物：这里的掉落物长按几次都捡不起来（背包可能满了或被挡住），先跳过往前走。");
                (void)stuck_r;
            } else {
                tracker_.note_clean_drop_cleared();
            }
        }
        return true;
    }

    // 拾取回正后如只捡了单侧，补足 kKeysAgainS(0.80s) 轻点对侧 0.10s 并等待 0.45s 复查另一侧掉落物。
    void face_other_side_if_needed() {
        const DropPickupTracker::OtherSidePlan plan = tracker_.consume_other_side_plan(now());
        if (!plan.should_tap || stopped()) {
            return;
        }
        if (plan.pre_wait_s > 0.0) {
            wait(plan.pre_wait_s);
        }
        if (stopped()) {
            return;
        }
        const double ang = (plan.tap_dir > 0) ? 0.0 : common::kPi;
        (void)joy_.step_move(ang, 0.78, plan.tap_duration_s, /*release_after=*/true);
        joy_.release_all(TouchReleaseReason::Interact);
        const double tapped_at = now();
        bool offered = false;
        while (!offered && (now() - tapped_at) < plan.prompt_wait_s && !stopped()) {
            wait(0.05);
            Image f = capture();
            if (!f.empty() && has_allowed_pickup_pill(f.view())) {
                offered = true;
            }
        }
        PETIT_DBG_LOG(ctx_, "[WOODCUT_PICKUP] face_other_side dir=" + std::to_string(plan.tap_dir) +
                                " offered=" + std::to_string(offered ? 1 : 0));
    }

    DropPickupTracker& tracker() noexcept { return tracker_; }
    const DropPickupTracker& tracker() const noexcept { return tracker_; }

private:
    TaskContext& ctx_;
    VirtualJoystick& joy_;
    double deadline_s_ = 0.0;
    Rect safe_{};
    int width_ = 0;
    int height_ = 0;
    double scale_ = 1.0;
    DropPickupTracker tracker_;
    Image last_look_frame_;
};

// 前向模式白线导航钩子：复用 WhiteLineNavigator 沿白线逐格前进，绝不检测砍树砖、绝不挥斧、绝不补食。
class WoodcutPickupForwardHooks final : public nav::IWhiteLineTaskHooks {
public:
    WoodcutPickupForwardHooks(TaskContext& ctx,
                              const WoodcutPickupConfig& cfg,
                              DropPickupSession& session)
        : ctx_(ctx), cfg_(cfg), session_(session) {}

    nav::WhiteLineHookResult on_start_ready(Image& /*frame*/,
                                            const nav::WhiteLineSnapshot& /*snap*/,
                                            VirtualJoystick& joy) override {
        if (cfg_.back && !initial_back_flipped_ && !session_.stopped()) {
            initial_back_flipped_ = true;
            petit::detail::emit_info(ctx_, "拾取砍树掉落物：紧接砍树运行，先掉头 180° 沿白线往回捡。");
            nav::drag_camera_yaw_calibrated(
                joy, 180.0, 110.0, 1.05,
                [this]() { return session_.stopped(); },
                [this](double s) { session_.wait(s); });
            session_.wait(0.18);
            return {nav::HookDecision::SkipStep, ""};
        }
        return {};
    }

    nav::WhiteLineHookResult on_tick_begin() override {
        if (session_.tracker().stop_reason() != DropPickupStopReason::None) {
            return make_hook_stop(session_.tracker().stop_reason());
        }
        if (session_.timed_out()) {
            return {nav::HookDecision::Abort, "timeout"};
        }
        return {};
    }

    nav::WhiteLineHookResult on_frame_observed(Image& frame,
                                               int /*forward_steps*/,
                                               const nav::WhiteLineSnapshot& snap,
                                               VirtualJoystick& joy) override {
        if (snap.rail_x_720.has_value() && std::isfinite(*snap.rail_x_720)) {
            last_rail_x_720_ = *snap.rail_x_720;
            if (std::abs(snap.lateral_offset_720) <= nav::kRailOffRoadPx) {
                recovery_state_.return_side = 0;
                recovery_state_.return_budget = 0;
            }
        }
        const double rail_x = snap.rail_x_720.value_or(
            recovery_state_.mem_rail_x_720.value_or(DropPickupTracker::kPlayerTileCenterX));
        const double gone_cells = pending_step_cells_;
        pending_step_cells_ = 0.0;

        if (session_.pick_on_frame(frame, gone_cells, rail_x)) {
            const DropPickupStopReason r = session_.tracker().stop_reason();
            if (r != DropPickupStopReason::None) {
                return make_hook_stop(r);
            }
            // 拾取后回正到白线上，并检查是否被掉落物拉过拐角/端头（should_back_to_corner_end）。
            bool straight_ahead = recenter_after_detour(frame, joy);
            if (straight_ahead && !session_.stopped()) {
                session_.face_other_side_if_needed();
            }
            return {nav::HookDecision::SkipStep, ""};
        }
        if (session_.tracker().stop_reason() != DropPickupStopReason::None) {
            return make_hook_stop(session_.tracker().stop_reason());
        }
        return {};
    }

    nav::WhiteLineHookResult on_step_progress(int /*forward_steps*/,
                                              const nav::WhiteLineSnapshot& snap) override {
        pending_step_cells_ += snap.route.bend ? 0.75 : 1.0;
        // PR #1803：nav.advance 正常推进后统一清空遗留横向恢复方向/预算与旧锚点。
        nav::reconcile_recovery_after_advance(
            recovery_state_,
            nav::LineAdvanceKind::Forward,
            snap.rail_x_720.has_value(),
            snap.rail_x_720,
            0.0);
        if (snap.rail_x_720.has_value() && std::isfinite(*snap.rail_x_720)) {
            last_rail_x_720_ = *snap.rail_x_720;
        }
        return {};
    }

    nav::WhiteLineHookResult on_recovery_step(int side_sign) override {
        if (side_sign == 0) {
            // PR #1803：overshoot-back / jog_reverted 无线分支清空遗留恢复方向与预算，并锚定 mem_rail_x。
            nav::reconcile_recovery_after_advance(
                recovery_state_,
                nav::LineAdvanceKind::JogReverted,
                /*nav_has_prev_rail_x=*/false,
                last_rail_x_720_,
                0.0);
        }
        return {};
    }

    void clear_missing_line_recovery_hint() override {
        recovery_state_.return_side = 0;
        recovery_state_.return_budget = 0;
    }

    void on_corner_turned(int quarter_turns) override {
        nav::reconcile_recovery_after_advance(
            recovery_state_, nav::LineAdvanceKind::Turned, false, std::nullopt, 0.0);
        last_rail_x_720_.reset();
        if (std::abs(quarter_turns) == 1) {
            (void)session_.tracker().record_turn(quarter_turns);
        }
    }

    nav::WhiteLineHookResult on_dead_end(int /*uturn_count*/,
                                         Image& /*frame*/,
                                         double /*heading*/,
                                         VirtualJoystick& joy) override {
        if (session_.tracker().just_started() && !start_dead_end_flipped_ && !session_.stopped()) {
            start_dead_end_flipped_ = true;
            petit::detail::emit_info(ctx_, "拾取砍树掉落物：这一头就是白线尽头，掉头往另一头捡。");
            nav::drag_camera_yaw_calibrated(
                joy, 180.0, 110.0, 1.05,
                [this]() { return session_.stopped(); },
                [this](double s) { session_.wait(s); });
            session_.wait(0.18);
            return {nav::HookDecision::SkipStep, ""};
        }
        end_reason_ = DropPickupStopReason::RouteEnd;
        return {nav::HookDecision::Complete, "已走到白线尽头"};
    }

    [[nodiscard]] DropPickupStopReason end_reason() const noexcept {
        if (session_.tracker().stop_reason() != DropPickupStopReason::None) {
            return session_.tracker().stop_reason();
        }
        return end_reason_;
    }

private:
    nav::WhiteLineHookResult make_hook_stop(DropPickupStopReason reason) const {
        if (is_stop_reason_success(reason)) {
            return {nav::HookDecision::Complete, drop_pickup_stop_reason_to_string(reason)};
        }
        return {nav::HookDecision::Abort, drop_pickup_stop_reason_to_string(reason)};
    }

    bool recenter_after_detour(Image& frame, VirtualJoystick& joy) {
        if (session_.stopped() || ctx_.mapper == nullptr) {
            return false;
        }
        const Point feet = route_feet(*ctx_.mapper);
        const double scale = session_.scale();
        bool straight = false;
        for (int pulse = 0; pulse < 2 && !session_.stopped(); ++pulse) {
            Image cur = session_.capture();
            if (cur.empty()) {
                return false;
            }
            frame = std::move(cur);
            const Image mask = nav::extract_adaptive_white_line_ridge(frame.view(), {}, ctx_.mapper);
            const nav::WhiteLineGeometryMetrics geom = nav::analyze_white_line_geometry(mask.view(), feet, scale);
            if (!geom.rail_x_720.has_value() || geom.leg_rows_720 < 20) {
                break;
            }
            straight = geom.ahead_px_720 >= nav::kLegGoesOnPx;
            const double lat = geom.lateral_offset_720;
            if (std::abs(lat) <= nav::kRailOffRoadPx) {
                // 若脚下已无连续前向线而身后存在截断腿，按 should_back_to_corner_end 轻退回拐角端头。
                const bool under_feet = geom.ahead_px_720 >= 12.0;
                const bool behind_capped = geom.behind_px_720 >= 0.5 * DropPickupTracker::kGridStepY;
                const std::optional<double> gap_behind =
                    under_feet ? std::nullopt : std::optional<double>(0.0);
                if (should_back_to_corner_end(under_feet, behind_capped, geom.behind_px_720, gap_behind)) {
                    (void)joy.step_move(common::kPi * 0.5, 0.72, 0.22, /*release_after=*/true);
                    joy.release_all(TouchReleaseReason::Interact);
                    session_.wait(0.08);
                    // 回退至拐角端头后按 jog_reverted 清空遗留横向恢复并锚定 mem_rail_x。
                    nav::reconcile_recovery_after_advance(
                        recovery_state_,
                        nav::LineAdvanceKind::JogReverted,
                        /*nav_has_prev_rail_x=*/false,
                        geom.rail_x_720,
                        0.0);
                    return false;
                }
                return straight;
            }
            if (std::abs(lat) > 185.0) {
                break;
            }
            const double move_ang = (lat > 0.0) ? 0.0 : common::kPi;
            const double dur = std::clamp(0.14 + std::max(0.0, std::abs(lat) - 8.0) / 480.0, 0.16, 0.34);
            if (!joy.step_move(move_ang, 0.78, dur, /*release_after=*/true)) {
                break;
            }
            joy.release_all(TouchReleaseReason::Interact);
            session_.wait(0.10);
        }
        return straight;
    }

    TaskContext& ctx_;
    const WoodcutPickupConfig& cfg_;
    DropPickupSession& session_;
    nav::PostAdvanceRecoveryState recovery_state_{};
    std::optional<double> last_rail_x_720_;
    double pending_step_cells_ = 0.0;
    bool initial_back_flipped_ = false;
    bool start_dead_end_flipped_ = false;
    DropPickupStopReason end_reason_ = DropPickupStopReason::None;
};

TaskResult run_pickup_forward(TaskContext& ctx,
                              const WoodcutPickupConfig& cfg,
                              double deadline_s) {
    VirtualJoystick joy(*ctx.touch, *ctx.mapper, *ctx.clock);
    MoveReleaseGuard guard(&joy, /*all=*/true);
    DropPickupSession session(ctx, cfg.max_cells, joy, deadline_s, /*trees_both_sides=*/true);
    WoodcutPickupForwardHooks hooks(ctx, cfg, session);

    const bool live_runtime = (ctx.resolver != nullptr || ctx.coastal_ai != nullptr);
    nav::WhiteLineNavConfig nav_cfg{};
    nav_cfg.task_label = "拾取砍树掉落物";
    nav_cfg.line_detector = cfg.line_detector;
    nav_cfg.dead_end_mode = "stop";
    nav_cfg.auto_lock_pitch = true;
    nav_cfg.auto_jump = false;
    nav_cfg.wood_stations = false;
    nav_cfg.continuous_cruise = false;
    nav_cfg.complete_on_timeout = false;
    nav_cfg.use_stall_guard = false;
    nav_cfg.use_route_step_primitive = true;
    nav_cfg.allow_corner_turns = live_runtime;
    nav_cfg.max_unchanged_frames = 3;
    nav_cfg.post_step_wait_s = 0.10;
    nav_cfg.sunrise = cfg.sunrise;
    nav_cfg.sunset = cfg.sunset;
    nav_cfg.max_total_minutes = cfg.max_duration_s / 60.0;
    nav_cfg.max_steps = 0;
    nav_cfg.straight_steer_clamp_deg = 0.0;
    nav_cfg.hot_reload_path.clear();
    nav_cfg.profile_rel_path.clear();
    nav_cfg.profile_section.clear();
    nav_cfg.strict_vertical_align = live_runtime;
    nav_cfg.align_trigger_deg = 7.0;
    nav_cfg.align_tol_deg = 3.5;

    nav::WhiteLineNavigator navigator(ctx, nav_cfg, &hooks);
    const nav::WhiteLineRunStats stats = navigator.run();
    joy.release_all(TouchReleaseReason::Interact);

    DropPickupStopReason reason = hooks.end_reason();
    if (reason == DropPickupStopReason::None) {
        if (ctx.should_stop()) {
            reason = DropPickupStopReason::Stopped;
        } else if (session.timed_out()) {
            reason = DropPickupStopReason::Timeout;
        } else if (stats.completed) {
            reason = DropPickupStopReason::RouteEnd;
        } else if (stats.forward_steps == 0) {
            reason = DropPickupStopReason::NoStartLine;
        } else {
            reason = DropPickupStopReason::LineLost;
        }
    }
    return make_pickup_result(
        reason, WoodcutPickupWalkMode::Forward, session.tracker().holds(),
        session.tracker().walked_cells(), cfg.max_cells);
}

TaskResult run_pickup_side(TaskContext& ctx,
                           const WoodcutPickupConfig& cfg,
                           double deadline_s) {
    VirtualJoystick joy(*ctx.touch, *ctx.mapper, *ctx.clock);
    MoveReleaseGuard guard(&joy, /*all=*/true);
    DropPickupSession session(ctx, cfg.max_cells, joy, deadline_s, /*trees_both_sides=*/false);
    NetworkReconnectGuard net_guard{};
    YawSensitivity yaw_cal{};

    // 侧向拾取默认与砍树行走方向相反（树在右侧则向左走 -1，树在左侧则向右走 +1）；back 取反向。
    int ahead = (cfg.tree_side == "right") ? -1 : 1;
    if (cfg.back) {
        ahead = -ahead;
    }
    nav::SideLegTrack track(ahead);
    int lost_frames = 0;
    int step_idx = 0;
    bool flipped_at_start = false;
    double last_s = track.s();
    Image prev_frame;

    auto return_to_side_road = [&]() {
        for (int tries = 0; tries < 8 && !session.stopped(); ++tries) {
            Image f = session.capture();
            if (f.empty()) return;
            const nav::SideSight sg = nav::see_side_frame(f.view());
            if (!sg.road.has_value()) {
                const double ang = (tries <= 2) ? (-common::kPi * 0.5) : (common::kPi * 0.5);
                (void)joy.step_move(ang, 0.72, 0.18, /*release_after=*/true);
                joy.release_all(TouchReleaseReason::Interact);
                session.wait(0.10);
                continue;
            }
            const double dy = sg.road->dy();
            if (std::abs(dy) <= 22.0) {
                return;
            }
            const double ang = (dy > 0.0) ? (common::kPi * 0.5) : (-common::kPi * 0.5);
            const double dur = std::clamp(std::abs(dy) / 250.0, 0.10, 0.45);
            (void)joy.step_move(ang, 0.72, dur, /*release_after=*/true);
            joy.release_all(TouchReleaseReason::Interact);
            session.wait(0.10);
        }
    };

    while (!session.stopped()) {
        Image frame = session.capture();
        if (frame.empty()) {
            const DropPickupStopReason r =
                ctx.should_stop() ? DropPickupStopReason::Stopped
                                  : (session.timed_out() ? DropPickupStopReason::Timeout
                                                         : DropPickupStopReason::EmptyFrame);
            return make_pickup_result(r, WoodcutPickupWalkMode::Side,
                                      session.tracker().holds(), session.tracker().walked_cells(), cfg.max_cells);
        }
        if (const auto nr = net_guard.check_throttled(ctx, frame.view(), &joy, 2.0, true, 8.0);
            !nr.ok_to_continue()) {
            return make_pickup_result(DropPickupStopReason::NetworkDisconnected, WoodcutPickupWalkMode::Side,
                                      session.tracker().holds(), session.tracker().walked_cells(), cfg.max_cells);
        } else if (nr.recovered()) {
            prev_frame = {};
            lost_frames = 0;
            continue;
        }

        if (!prev_frame.empty()) {
            const nav::SideGroundShift gs = nav::side_ground_shift(prev_frame.view(), frame.view());
            if (gs.confidence > 0.0) {
                track.moved(-gs.dx);
            }
        }
        prev_frame = frame.clone();

        const double gone_cells = ((track.s() - last_s) * static_cast<double>(ahead)) / nav::kSidePitchRoad;
        last_s = track.s();
        if (session.pick_on_frame(frame, gone_cells)) {
            if (session.tracker().stop_reason() != DropPickupStopReason::None) {
                return make_pickup_result(session.tracker().stop_reason(), WoodcutPickupWalkMode::Side,
                                          session.tracker().holds(), session.tracker().walked_cells(), cfg.max_cells);
            }
            return_to_side_road();
            prev_frame = {};
            continue;
        }
        if (session.tracker().stop_reason() != DropPickupStopReason::None) {
            return make_pickup_result(session.tracker().stop_reason(), WoodcutPickupWalkMode::Side,
                                      session.tracker().holds(), session.tracker().walked_cells(), cfg.max_cells);
        }

        const nav::SideSight sg = nav::see_side_frame(frame.view());
        if (!sg.road.has_value()) {
            if (++lost_frames >= nav::kSideLostStop) {
                const DropPickupStopReason r =
                    (step_idx == 0) ? DropPickupStopReason::NoStartLine : DropPickupStopReason::LineLost;
                return make_pickup_result(r, WoodcutPickupWalkMode::Side,
                                          session.tracker().holds(), session.tracker().walked_cells(), cfg.max_cells);
            }
            session.wait(0.12);
            continue;
        }
        lost_frames = 0;
        ++step_idx;
        (void)track.observe(sg, step_idx);

        // 垂直回正到白线中心行。
        if (std::abs(sg.road->dy()) > nav::kSideAlignTolPx) {
            const double ang = (sg.road->dy() > 0.0) ? (common::kPi * 0.5) : (-common::kPi * 0.5);
            const double dur = std::clamp(std::abs(sg.road->dy()) / 250.0, 0.10, 0.35);
            (void)joy.step_move(ang, 0.72, dur, /*release_after=*/true);
            joy.release_all(TouchReleaseReason::Interact);
            session.wait(0.08);
            continue;
        }

        const nav::SideEndRec* stop = track.stop_at();
        if (stop != nullptr && track.fwd(stop->u) <= nav::kSideCornerTolPx) {
            if (stop->kind == "up" || stop->kind == "down") {
                const int k = ((stop->kind == "up") ? -1 : 1) * ahead;
                auto skew_fn = [&](const ImageView& fv) -> std::optional<double> {
                    const nav::SideSight s = nav::see_side_frame(fv);
                    if (s.road.has_value()) {
                        return nav::skew_from_side_slope(s.road->k);
                    }
                    return estimate_route_yaw_deg(fv, ctx.mapper, /*clock_free=*/true);
                };
                joy.release_all(TouchReleaseReason::SharpTurn);
                (void)turn_quarter_closed_loop(ctx, joy, k, yaw_cal, skew_fn, {}, /*pitch_restore=*/false);
                session.wait(0.18);
                if (session.tracker().record_turn(k) != DropPickupStopReason::None) {
                    return make_pickup_result(session.tracker().stop_reason(), WoodcutPickupWalkMode::Side,
                                              session.tracker().holds(), session.tracker().walked_cells(), cfg.max_cells);
                }
                track = nav::SideLegTrack(ahead);
                last_s = track.s();
                prev_frame = {};
                continue;
            }
            if (session.tracker().just_started() && !flipped_at_start) {
                flipped_at_start = true;
                ahead = -ahead;
                track = nav::SideLegTrack(ahead);
                last_s = track.s();
                petit::detail::emit_info(ctx, "拾取砍树掉落物：这一头就是白线尽头，掉头往另一头捡。");
                continue;
            }
            return make_pickup_result(DropPickupStopReason::RouteEnd, WoodcutPickupWalkMode::Side,
                                      session.tracker().holds(), session.tracker().walked_cells(), cfg.max_cells);
        }

        const double step_ang = (ahead > 0) ? 0.0 : common::kPi;
        (void)joy.step_move(step_ang, 0.78, std::clamp(cfg.walk_step_s, 0.12, 0.40), /*release_after=*/true);
        joy.release_all(TouchReleaseReason::Interact);
        session.wait(0.08);
    }

    const DropPickupStopReason r =
        ctx.should_stop() ? DropPickupStopReason::Stopped : DropPickupStopReason::Timeout;
    return make_pickup_result(r, WoodcutPickupWalkMode::Side,
                              session.tracker().holds(), session.tracker().walked_cells(), cfg.max_cells);
}

TaskResult run_pickup_low_angle(TaskContext& ctx,
                                const WoodcutPickupConfig& cfg,
                                double deadline_s) {
    VirtualJoystick joy(*ctx.touch, *ctx.mapper, *ctx.clock);
    MoveReleaseGuard guard(&joy, /*all=*/true);
    DropPickupSession session(ctx, cfg.max_cells, joy, deadline_s, /*trees_both_sides=*/true);
    NetworkReconnectGuard net_guard{};
    std::optional<PitchController> pitch_ctrl;

    const ChopViewGenSegmenterAI* shared_vg = nullptr;
    std::unique_ptr<ChopViewgenAI> fallback_vg;
    std::vector<std::string> warnings;
    std::string vg_file;
    if (ctx.coastal_ai != nullptr) {
        shared_vg = ctx.coastal_ai->resolve_chop_viewgen_segmenter(ctx.resolver, &warnings, &vg_file);
    } else if (ctx.resolver != nullptr) {
        fallback_vg = std::make_unique<ChopViewgenAI>();
        if (!fallback_vg->load_from_resolver(*ctx.resolver, "auto", 1, &warnings, &vg_file)) {
            fallback_vg.reset();
        }
    }
    if (shared_vg == nullptr && (fallback_vg == nullptr || !fallback_vg->ready())) {
        return make_pickup_result(DropPickupStopReason::ModelUnavailable, WoodcutPickupWalkMode::LowAngle,
                                  0, 0.0, cfg.max_cells);
    }

    auto lock_pitch = [&](double target_pitch_u) {
        if (target_pitch_u <= 0.0 || session.stopped()) {
            return;
        }
        if (!pitch_ctrl.has_value()) {
            PitchControlConfig pcfg{};
            pcfg.step_dy = 120.0;
            pcfg.max_step_dy = VirtualJoystick::kMaxCameraSegDy720;
            pcfg.step_settle_s = 0.06;
            pcfg.down_drag_sign = 1;
            pcfg.auto_detect_polarity = false;
            PitchControlIO pio{};
            pio.send_dy = [&](double dy_720) -> bool {
                if (session.stopped()) return false;
                const double clamped = std::clamp(
                    dy_720, -VirtualJoystick::kMaxCameraSegDy720, VirtualJoystick::kMaxCameraSegDy720);
                return joy.drag_camera(0.0, clamped, 6, 0.020, /*resume_move=*/false);
            };
            pio.capture = [&]() -> std::optional<Image> {
                Image f = session.capture();
                if (f.empty()) return std::nullopt;
                return f;
            };
            pio.sleep_s = [&](double s) { session.wait(s); };
            pio.now_s = [&]() { return session.now(); };
            pio.is_stopped = [&]() { return session.stopped(); };
            pitch_ctrl.emplace(std::move(pio), pcfg);
        }
        (void)pitch_ctrl->set_pitch(target_pitch_u, /*reanchor=*/true);
        session.wait(0.15);
    };

    lock_pitch(cfg.low_angle_pitch_u);

    auto drag_yaw_deg = [&](double yaw_deg) {
        nav::SegmentedYawConfig ycfg{};
        ycfg.max_seg_px = 130.0;
        ycfg.min_rem_px = 1e-3;
        ycfg.steps = 6;
        ycfg.step_dt_s = 0.020;
        ycfg.inter_seg_wait_s = 0.04;
        ycfg.wait_after_last = true;
        ycfg.stop_on_drag_fail = false;
        ycfg.even_split = true;
        ycfg.min_segments = 1;
        ycfg.max_segments = 6;
        (void)nav::drag_yaw_degrees(
            joy, yaw_deg, 0.0, ycfg, [&]() { return session.stopped(); }, [&](double s) { session.wait(s); });
    };

    if (cfg.back && !session.stopped()) {
        drag_yaw_deg(180.0);
        session.wait(0.18);
    } else if (!session.stopped()) {
        (void)joy.step_move(common::kPi * 0.5, 0.72, 0.12, /*release_after=*/true);
        joy.release_all(TouchReleaseReason::Interact);
        session.wait(0.12);
    }

    double gone_cells = 0.0;
    int lost = 0;
    int end_looks = 0;
    bool flipped_at_start = false;
    bool saw_any_line = false;

    while (!session.stopped()) {
        Image frame = session.capture();
        if (frame.empty()) {
            const DropPickupStopReason r =
                ctx.should_stop() ? DropPickupStopReason::Stopped
                                  : (session.timed_out() ? DropPickupStopReason::Timeout
                                                         : DropPickupStopReason::EmptyFrame);
            return make_pickup_result(r, WoodcutPickupWalkMode::LowAngle,
                                      session.tracker().holds(), session.tracker().walked_cells(), cfg.max_cells);
        }
        if (const auto nr = net_guard.check_throttled(ctx, frame.view(), &joy, 2.0, true, 8.0);
            !nr.ok_to_continue()) {
            return make_pickup_result(DropPickupStopReason::NetworkDisconnected, WoodcutPickupWalkMode::LowAngle,
                                      session.tracker().holds(), session.tracker().walked_cells(), cfg.max_cells);
        } else if (nr.recovered()) {
            lock_pitch(cfg.low_angle_pitch_u);
            gone_cells = 0.0;
            lost = 0;
            continue;
        }

        const double cur_gone = gone_cells;
        gone_cells = 0.0;
        if (session.pick_on_frame(frame, cur_gone)) {
            if (session.tracker().stop_reason() != DropPickupStopReason::None) {
                return make_pickup_result(session.tracker().stop_reason(), WoodcutPickupWalkMode::LowAngle,
                                          session.tracker().holds(), session.tracker().walked_cells(), cfg.max_cells);
            }
            session.face_other_side_if_needed();
            continue;
        }
        if (session.tracker().stop_reason() != DropPickupStopReason::None) {
            return make_pickup_result(session.tracker().stop_reason(), WoodcutPickupWalkMode::LowAngle,
                                      session.tracker().holds(), session.tracker().walked_cells(), cfg.max_cells);
        }

        std::optional<ChopViewGenSegResult> seg;
        if (shared_vg != nullptr) {
            seg = shared_vg->segment(
                frame.view(),
                ChopViewGenSegmenterAI::kInputW,
                ChopViewGenSegmenterAI::kInputH,
                ChopViewGenSegmenterAI::kDefaultWhiteLineThr,
                ChopViewGenSegmenterAI::kDefaultWaterThr,
                ChopViewGenSegmenterAI::kDefaultSoilThr,
                ChopViewGenSegmenterAI::kDefaultTileThr,
                /*apply_roi_and_hud=*/true,
                nullptr);
        } else if (fallback_vg != nullptr) {
            seg = fallback_vg->segment(
                frame.view(),
                ChopViewGenSegmenterAI::kInputW,
                ChopViewGenSegmenterAI::kInputH,
                ChopViewGenSegmenterAI::kDefaultWhiteLineThr,
                ChopViewGenSegmenterAI::kDefaultWaterThr,
                ChopViewGenSegmenterAI::kDefaultSoilThr,
                ChopViewGenSegmenterAI::kDefaultTileThr,
                /*apply_roi_and_hud=*/true,
                nullptr,
                session.now());
        }
        if (!seg.has_value()) {
            return make_pickup_result(DropPickupStopReason::ModelUnavailable, WoodcutPickupWalkMode::LowAngle,
                                      session.tracker().holds(), session.tracker().walked_cells(), cfg.max_cells);
        }

        const LowAngleObs obs = analyze_low_angle_masks(
            seg->white_line_mask.view(), seg->soil_mask.view(), seg->chop_tile_mask.view(), nullptr);
        if (obs.valid_rail || obs.has_stub) {
            saw_any_line = true;
            lost = 0;
        } else {
            if (++lost >= 4) {
                const DropPickupStopReason r =
                    saw_any_line ? DropPickupStopReason::LineLost : DropPickupStopReason::NoStartLine;
                return make_pickup_result(r, WoodcutPickupWalkMode::LowAngle,
                                          session.tracker().holds(), session.tracker().walked_cells(), cfg.max_cells);
            }
            if (lost <= 2) {
                (void)joy.step_move(common::kPi * 0.5, 0.85, std::max(0.12, cfg.walk_step_s), /*release_after=*/true);
                joy.release_all(TouchReleaseReason::Interact);
                gone_cells = 1.0;
            }
            session.wait(0.12);
            continue;
        }

        if (obs.branch_side != 0 && !obs.bottom_continues) {
            joy.release_all(TouchReleaseReason::SharpTurn);
            drag_yaw_deg(90.0 * static_cast<double>(obs.turn_sign));
            session.wait(0.15);
            if (session.tracker().record_turn(obs.turn_sign) != DropPickupStopReason::None) {
                return make_pickup_result(session.tracker().stop_reason(), WoodcutPickupWalkMode::LowAngle,
                                          session.tracker().holds(), session.tracker().walked_cells(), cfg.max_cells);
            }
            end_looks = 0;
            continue;
        }

        if (obs.dead_end) {
            if (++end_looks < 2) {
                session.wait(0.14);
                continue;
            }
            if (session.tracker().just_started() && !flipped_at_start) {
                flipped_at_start = true;
                end_looks = 0;
                petit::detail::emit_info(ctx, "拾取砍树掉落物：这一头就是白线尽头，掉头往另一头捡。");
                drag_yaw_deg(180.0);
                session.wait(0.18);
                continue;
            }
            return make_pickup_result(DropPickupStopReason::RouteEnd, WoodcutPickupWalkMode::LowAngle,
                                      session.tracker().holds(), session.tracker().walked_cells(), cfg.max_cells);
        }
        end_looks = 0;

        const double lat_err = obs.rail_x_at_feet - 640.0;
        if (std::abs(lat_err) > 52.0) {
            const double ang = (lat_err > 0.0) ? 0.0 : common::kPi;
            (void)joy.step_move(ang, 0.72, 0.14, /*release_after=*/true);
            joy.release_all(TouchReleaseReason::Interact);
            session.wait(0.08);
            continue;
        }
        if (obs.valid_rail && std::abs(obs.rail_angle_deg) > 5.5) {
            const double raw_dx = std::clamp(std::abs(obs.rail_angle_deg) * 3.5, 12.0, 90.0);
            const double signed_dx = (obs.rail_angle_deg > 0.0) ? -raw_dx : raw_dx;
            nav::SegmentedYawConfig tcfg{};
            tcfg.max_seg_px = 130.0;
            tcfg.steps = 6;
            tcfg.step_dt_s = 0.020;
            tcfg.stop_on_drag_fail = false;
            (void)nav::drag_yaw_segmented(joy, signed_dx, tcfg, [&]() { return session.stopped(); });
            session.wait(0.08);
            continue;
        }

        (void)joy.step_move(common::kPi * 0.5, 0.85, std::max(0.12, cfg.walk_step_s), /*release_after=*/true);
        joy.release_all(TouchReleaseReason::Interact);
        gone_cells = 1.0;
        session.wait(0.08);
    }

    const DropPickupStopReason r =
        ctx.should_stop() ? DropPickupStopReason::Stopped : DropPickupStopReason::Timeout;
    return make_pickup_result(r, WoodcutPickupWalkMode::LowAngle,
                              session.tracker().holds(), session.tracker().walked_cells(), cfg.max_cells);
}

} // namespace

TaskResult run_woodcut_pickup_task(TaskContext& ctx, const WoodcutPickupConfig& cfg) {
    const WoodcutPickupWalkMode mode = cfg.parsed_walk_mode();
    if (!cfg.valid || !std::isfinite(cfg.max_duration_s) || cfg.max_duration_s <= 0.0 ||
        !std::isfinite(cfg.max_cells) || cfg.max_cells <= 0.0) {
        detail::emit_err(ctx, "拾取砍树掉落物：参数无效，请检查行走模式与时长/格数设置。");
        return make_pickup_result(DropPickupStopReason::InvalidConfig, mode, 0, 0.0, cfg.max_cells);
    }
    if (!ctx.frames || !ctx.touch || !ctx.mapper || !ctx.clock) {
        return make_pickup_result(DropPickupStopReason::EmptyFrame, mode, 0, 0.0, cfg.max_cells);
    }
    if (ctx.should_stop()) {
        return make_pickup_result(DropPickupStopReason::Stopped, mode, 0, 0.0, cfg.max_cells);
    }
    if (ctx.ocr == nullptr) {
        detail::emit_warn(ctx, "拾取砍树掉落物：拾取检测器不可用（OCR 未初始化），无法识别「拾取」提示。");
        return make_pickup_result(DropPickupStopReason::DetectorUnavailable, mode, 0, 0.0, cfg.max_cells);
    }

    const double deadline_s = ctx.clock->now_s() + cfg.max_duration_s;
    detail::emit_info(
        ctx,
        "拾取砍树掉落物已启动（模式=" + std::string(woodcut_pickup_walk_mode_to_string(mode)) +
            "，方向=" + std::string(cfg.back ? "往回捡" : "从脚下开始") +
            "，仅沿线拾取不挥斧、不补食）。");

    TaskResult res{};
    switch (mode) {
    case WoodcutPickupWalkMode::Forward:
        res = run_pickup_forward(ctx, cfg, deadline_s);
        break;
    case WoodcutPickupWalkMode::Side:
        res = run_pickup_side(ctx, cfg, deadline_s);
        break;
    case WoodcutPickupWalkMode::LowAngle:
        res = run_pickup_low_angle(ctx, cfg, deadline_s);
        break;
    }

    if (res.succeeded) {
        detail::emit_ok(ctx, "拾取砍树掉落物：" + res.message);
    } else if (res.stop_reason == DropPickupStopReason::Stopped ||
               res.stop_reason == DropPickupStopReason::StuckSpot ||
               res.stop_reason == DropPickupStopReason::TooLong ||
               res.stop_reason == DropPickupStopReason::Timeout) {
        detail::emit_warn(ctx, "拾取砍树掉落物：" + res.message);
    } else {
        detail::emit_err(ctx, "拾取砍树掉落物：" + res.message);
    }
    return res;
}

} // namespace petit
