#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/tasks.hpp"

namespace petit {

namespace nav {

class WoodcutHooks;

// ---- PR #1803 / #1713 白线砍树回正、偏航复核与拐角守卫常量 ----

inline constexpr double kPostChopFocusSettleS = 0.20;
inline constexpr double kPostChopNoMoveRecheckS = 0.10;
inline constexpr double kRailOffRoadPx = 34.0;
inline constexpr double kLineYawRetrimDeg = 12.0;
inline constexpr double kLineYawFallbackDeg = 10.0;
inline constexpr int kLineYawRecoveryMinPx = 600;
inline constexpr int kLineSkewMinRows = 60;
inline constexpr double kPostChopMemoryReconcileCapPx = 260.0;

// PR #1713：树冠遮挡后侧转窥探新腿的最小可见延续像素（110.0 -> 150.0，须超过角色头顶高度 ~144px 防站立后消失）。
inline constexpr double kPeekLegMinPx = 150.0;
inline constexpr double kLegGoesOnPx = 150.0;
inline constexpr double kLegMaxGapRows = 30.0;

struct PostChopMemoryReconcileResult {
    bool applied = false;
    double dx_720 = 0.0;
};

// PR #1803：砍树主循环与回正/拾取链路共享的横向恢复状态与推进结果类型。
struct PostAdvanceRecoveryState {
    int return_side = 0;                  // -1 左, +1 右, 0 无遗留横向恢复方向
    int return_budget = 0;                // 遗留横向恢复步数预算
    std::optional<double> mem_rail_x_720; // 记忆对账白线横向锚点（720p）
};

enum class LineAdvanceKind : std::uint8_t {
    Forward = 0,
    Jog,
    JogReverted,
    Turned,
};

// PR #1803：nav.advance 结束后统一清空遗留横向恢复方向/预算与旧锚点；
// 仅在 jog_reverted 且导航器无 prev_rail_x 时，按 anchor_rail + lateral_shift_px 重新锚定 mem_rail_x。
void reconcile_recovery_after_advance(PostAdvanceRecoveryState& state,
                                      LineAdvanceKind adv_kind,
                                      bool nav_has_prev_rail_x,
                                      std::optional<double> view_rail_x_720,
                                      double lateral_shift_px_720 = 0.0) noexcept;

// PR #1803：砍树后已砍记忆/追踪器按重新看到的白线横向坐标对账，单次位移严格封顶 <= 260px；
// 若当前实时砍树砖在未平移坐标下的匹配分更优，则跳过平移以防误偏。
[[nodiscard]] PostChopMemoryReconcileResult compute_post_chop_memory_reconcile(
    std::optional<double> mem_rail_x_720,
    std::optional<double> current_rail_x_720,
    bool unshifted_tiles_match_better = false,
    double cap_px = kPostChopMemoryReconcileCapPx) noexcept;

enum class PostChopRecheckAction {
    AlreadyCentered,  // 初始无移动复测已见白线且 |lat| <= kRailOffRoadPx，不消耗横向找线预算
    RecenterDirectly, // 初始无移动复测已见白线且 |lat| > kRailOffRoadPx，直接回中且不消耗横向找线预算
    NeedsYawRealign,  // 偏角超限（|skew_deg| > 12°）或俯角恢复后仍缺失 rail_x，优先偏航重对准
    SpendLateralStep, // 无移动复测仍未见白线，进入有界横向找线步骤
};

struct PostChopRecheckDecision {
    PostChopRecheckAction action = PostChopRecheckAction::SpendLateralStep;
    bool consumes_lateral_budget = true;
    int move_side = 0; // -1 左，+1 右，0 无需横移
    double recheck_wait_s = kPostChopNoMoveRecheckS;
};

// PR #1803：失线有界横向找回前的初始无移动稳帧复测决策（0.10s 稳帧，可见白线即直接回中且不扣减横向步数）。
[[nodiscard]] PostChopRecheckDecision evaluate_post_chop_initial_recheck(
    std::optional<double> rail_x_720,
    double feet_x_720,
    int leg_rows_720,
    int line_px_720,
    std::optional<double> skew_deg,
    bool yaw_realign_allowed,
    double rail_off_road_px = kRailOffRoadPx,
    double yaw_retrim_deg = kLineYawRetrimDeg) noexcept;

// PR #1803：判断回正期间是否应执行偏航重对准重试（俯角恢复后 rail_x 缺失，或可见主腿偏角 |skew_deg| > 12°）。
[[nodiscard]] bool needs_post_chop_yaw_realign(bool has_rail_x,
                                               int leg_rows_720,
                                               int line_px_720,
                                               std::optional<double> skew_deg,
                                               bool after_pitch_restore) noexcept;

// PR #1713：校验树冠遮挡后侧转窥探到的延续腿长是否达标（>= 150px）。
[[nodiscard]] constexpr bool peek_leg_is_valid(double ahead_px_720,
                                               double min_px = kPeekLegMinPx) noexcept {
    return ahead_px_720 >= min_px;
}

// PR #1713：拐角到达守卫——仅当当前帧实见脚下分支时才将前方断口视作下一段平行路；
// 仅凭历史记忆残留的伪分支（如雪地路缘误读）不得在前方白线仍延续时触发误拐。
[[nodiscard]] constexpr bool should_turn_at_corner_here(bool has_branch_here,
                                                        bool seen_branch_in_current_frame,
                                                        double ahead_px_720,
                                                        double ahead_gap_px_720,
                                                        double leg_goes_on_px = kLegGoesOnPx,
                                                        double leg_max_gap_rows = kLegMaxGapRows) noexcept {
    return has_branch_here &&
           (ahead_px_720 < leg_goes_on_px ||
            (seen_branch_in_current_frame && ahead_gap_px_720 > leg_max_gap_rows));
}

namespace detail {

// 跨 task_woodcutting.cpp 与 woodcut_wl_hooks.cpp 传递砍树后内存 rail_x 锚点，零改动 woodcut_wl_hooks.hpp ABI。
void set_post_chop_mem_rail_x(const WoodcutHooks* owner, std::optional<double> rail_x_720);
[[nodiscard]] std::optional<double> take_post_chop_mem_rail_x(const WoodcutHooks* owner);
void clear_post_chop_mem_rail_x(const WoodcutHooks* owner);

} // namespace detail

} // namespace nav

// ---- PR #1713 独立「拾取砍树掉落物」配置、状态机与任务入口 ----

enum class WoodcutPickupWalkMode {
    Forward,
    Side,
    LowAngle,
};

[[nodiscard]] const char* woodcut_pickup_walk_mode_to_string(WoodcutPickupWalkMode mode) noexcept;
[[nodiscard]] bool parse_woodcut_pickup_walk_mode(std::string_view raw,
                                                  WoodcutPickupWalkMode& out) noexcept;

struct WoodcutPickupConfig {
    std::string walk_mode = "forward"; // "forward" | "side" | "low_angle"
    bool back = false;
    double max_duration_s = 1800.0;    // 最长运行时长（秒）
    double max_cells = 3000.0;         // 最长巡走格数上限（对应上游 LONGEST_CELLS）
    std::string line_detector = "ai";  // "ai" | "cv"
    std::string tree_side = "left";    // 仅 side 模式生效："left" | "right"
    double low_angle_pitch_u = 0.55;   // 仅 low_angle 模式生效：0.0 或 [0.15, 0.95]
    double walk_step_s = 0.35;         // 单格步进时长 [0.08, 1.0]
    int sunrise = 420;
    int sunset = 960;
    bool valid = true;

    [[nodiscard]] WoodcutPickupWalkMode parsed_walk_mode() const noexcept;
    [[nodiscard]] static WoodcutPickupConfig from_json(const JsonValue& p);
    [[nodiscard]] static WoodcutPickupConfig from_json(std::string_view json_text);
};

enum class DropPickupStopReason {
    None,
    RouteEnd,
    NoMoreDrops,
    TooLong,
    Blocked,
    StuckSpot,
    LineLost,
    NoStartLine,
    EmptyFrame,
    NetworkDisconnected,
    DetectorUnavailable,
    ModelUnavailable,
    InvalidConfig,
    Stopped,
    Timeout,
};

[[nodiscard]] const char* drop_pickup_stop_reason_to_string(DropPickupStopReason reason) noexcept;

struct TaskResult {
    bool ok = false;
    bool succeeded = false;
    DropPickupStopReason stop_reason = DropPickupStopReason::None;
    std::string stop_reason_code;
    int pickup_holds = 0;
    double cells_walked = 0.0;
    std::string message;
};

using WoodcutPickupResult = TaskResult;

enum class DropSide : int {
    Left = -1,
    Center = 0,
    Right = 1,
};

struct DropSideClassification {
    DropSide side = DropSide::Center;
    bool should_check_other_side = false;
    int other_side_dir = 0;      // -1 向左轻点，+1 向右轻点，0 无需补查
    double tap_duration_s = 0.0; // kOtherSideTapS (0.10s)
    double prompt_wait_s = 0.0;  // kPromptShowsS (0.45s)
};

// 根据掉落物名签尖端 X 与白线列 rail_x 分类掉落所在侧，决定是否轻点对侧 0.10s 并等待 0.45s 复查另一侧拾取提示。
[[nodiscard]] DropSideClassification classify_drop_side(
    std::optional<double> name_center_x,
    double rail_x = 640.0,
    double grid_step_x = 100.0) noexcept;

// 从掉落物名签 ROI 的 OCR 命中中提取名签尖端 720p X 坐标（x + w - kDropNameTipPx，score >= 0.6 且 16 <= h <= 34）。
[[nodiscard]] std::optional<double> extract_offered_drop_x_720(const std::vector<OcrHit>& hits,
                                                               double scale = 1.0) noexcept;

// PR #1713 return_from_detour 拐角/尽头回退判定：
// 拾取绕行后若脚下已无白线、身后路段被截断且身后有效腿长 (behind_px - gap_behind_px) >= 0.5 * grid_step_y，
// 说明已越过拐角或路线端头，须退回端头后再判断走向。
[[nodiscard]] bool should_back_to_corner_end(bool under_feet,
                                             bool behind_capped,
                                             double behind_px,
                                             std::optional<double> gap_behind_px,
                                             double grid_step_y = 85.0) noexcept;

// 纯 C++20 地面梯度块指纹（无 OpenCV）：在 640x360 半分辨率上分 8 块记录水平/垂直 Sobel 响应，
// 用于识别满包或被遮挡掉落物反复将角色吸回同一位置。
struct GroundSpotSignature {
    static constexpr int kBlockCount = 8;
    static constexpr int kBlockW = 77;
    static constexpr int kBlockH = 22;

    bool valid = false;
    std::array<std::vector<float>, kBlockCount> gx;
    std::array<std::vector<float>, kBlockCount> gy;
};

[[nodiscard]] GroundSpotSignature compute_ground_spot_signature(const ImageView& frame_bgr);
[[nodiscard]] bool is_same_ground_spot(const GroundSpotSignature& a,
                                       const GroundSpotSignature& b,
                                       int within_px = 16) noexcept;

// 纯逻辑可测的砍树掉落物拾取状态机（1:1 对齐上游 PR #1713 全部常量与停机守卫）。
class DropPickupTracker {
public:
    static constexpr double kHoldSettleS = 0.14;
    static constexpr double kKeysAgainS = 0.80;
    static constexpr double kOtherSideTapS = 0.10;
    static constexpr double kPromptShowsS = 0.45;
    static constexpr int kBlockedLooks = 30;
    static constexpr double kBlockedCells = 2.0;
    static constexpr double kJustStartedCells = 3.0;
    static constexpr double kSameLapCells = 10.0;
    static constexpr double kLongestCells = 3000.0;
    static constexpr Rect kDropNameRoi{440, 250, 390, 400};
    static constexpr int kDropNameTipPx = 18;

    static constexpr int kSpotHolds = 3;
    static constexpr int kStayHolds = 3;
    static constexpr int kEndsKept = 12;
    static constexpr int kPassLooks = 3;
    static constexpr int kPassSoonLooks = 20;
    static constexpr double kSpotAlikeMin = 0.22;
    static constexpr int kSpotNearPx = 16;
    static constexpr int kSpotStillPx = 4;
    static constexpr double kRoundCornerPx = 200.0;
    static constexpr double kLowAtEndCells = 0.3;
    static constexpr double kPlayerTileCenterX = 640.0;
    static constexpr double kGridStepX = 100.0;
    static constexpr double kGridStepY = 85.0;
    static constexpr int kMaxConsecutiveStuckSpots = 2;

    struct TurnRecord {
        int quarter_dir = 0; // +1 右转 90°, -1 左转 90°
        double cells_walked = 0.0;
    };

    struct OtherSidePlan {
        bool should_tap = false;
        int tap_dir = 0;            // -1 左，+1 右，0 无需转向
        double pre_wait_s = 0.0;    // 距上次长按结束不足 kKeysAgainS 时的补足等待时间
        double tap_duration_s = 0.0;
        double prompt_wait_s = 0.0;
    };

    struct StuckSpotCheckResult {
        bool suspected = false;
        bool confirmed_stuck = false;
        bool should_pass_by = false;
        DropPickupStopReason stop_reason = DropPickupStopReason::None;
    };

    explicit DropPickupTracker(double max_cells = kLongestCells,
                               bool trees_both_sides = true) noexcept;

    void reset(double max_cells = kLongestCells, bool trees_both_sides = true) noexcept;

    [[nodiscard]] bool just_started() const noexcept { return walked_cells_ < kJustStartedCells; }
    [[nodiscard]] bool should_skip_pickup_look() const noexcept { return looks_ <= pass_until_; }
    [[nodiscard]] int holds() const noexcept { return holds_; }
    [[nodiscard]] int looks() const noexcept { return looks_; }
    [[nodiscard]] double walked_cells() const noexcept { return walked_cells_; }
    [[nodiscard]] double max_cells() const noexcept { return max_cells_; }
    [[nodiscard]] int pass_looks() const noexcept { return pass_looks_; }
    [[nodiscard]] int pass_until() const noexcept { return pass_until_; }
    [[nodiscard]] int stuck_spot_confirmations() const noexcept {
        return stuck_spot_confirmations_;
    }
    [[nodiscard]] DropPickupStopReason stop_reason() const noexcept { return stop_reason_; }
    [[nodiscard]] const std::vector<TurnRecord>& corners() const noexcept { return corners_; }

    // 记录一次步进停看：更新格数、长按/跳过状态并执行 Blocked / TooLong 进度检查。
    DropPickupStopReason record_look(double gone_cells,
                                     bool motion_confirmed,
                                     bool held_this_look,
                                     double now_s = 0.0,
                                     std::optional<double> drop_name_x = std::nullopt,
                                     double rail_x = kPlayerTileCenterX);

    // 记录一次长按拾取动作（清空无掉落转角历史、递增 holds 并更新本步已查侧掩码）。
    void record_pickup_hold(double now_s = 0.0,
                            std::optional<double> drop_name_x = std::nullopt,
                            double rail_x = kPlayerTileCenterX);

    // 返回拾取回正后是否应轻点对侧键查验另一侧掉落物（并原子标记双侧已查防来回摆动）。
    [[nodiscard]] OtherSidePlan consume_other_side_plan(double now_s) noexcept;

    // 闭环绕圈检测：连续两圈零新掉落（abs(sum)==4、拐角序列一致且 |lap - prev_lap| <= 10 格）返回 NoMoreDrops。
    DropPickupStopReason record_turn(int quarter_dir, double cells_walked);
    DropPickupStopReason record_turn(int quarter_dir);

    // 满包/障碍卡点检测（离散 spot_id 版，供纯状态机单测与离线模拟使用）。
    StuckSpotCheckResult record_hold_spot_id(std::uint64_t spot_id,
                                             int stay_holds_unchanged = 0,
                                             bool prompt_still_offered = false);

    // 满包/障碍卡点检测（实机视觉签名版）：
    // 先记录终点签名并判断是否命中 >= kSpotHolds；若命中由调用方执行至多 kStayHolds 次验证长按后调用 confirm_stuck_spot。
    [[nodiscard]] bool push_spot_signature_and_check_suspect(const GroundSpotSignature& spot);
    [[nodiscard]] DropPickupStopReason confirm_stuck_spot();
    void note_clean_drop_cleared() noexcept { stuck_spot_confirmations_ = 0; }

private:
    DropPickupStopReason check_progress() noexcept;
    DropPickupStopReason activate_stuck_spot_pass_by() noexcept;

    double max_cells_ = kLongestCells;
    bool trees_both_sides_ = true;
    int holds_ = 0;
    int looks_ = 0;
    double walked_cells_ = 0.0;
    bool last_look_held_ = false;
    double last_hold_end_s_ = 0.0;
    int sides_mask_ = 0; // bit0=Left(-1), bit1=Right(+1)
    int pass_looks_ = 0;
    int pass_until_ = 0;
    int stuck_spot_confirmations_ = 0;
    DropPickupStopReason stop_reason_ = DropPickupStopReason::None;

    std::vector<TurnRecord> corners_;
    std::deque<double> recent_gone_;
    std::deque<std::uint64_t> recent_spot_ids_;
    std::deque<GroundSpotSignature> recent_spot_sigs_;
};

// 独立执行「拾取砍树掉落物」任务：复用砍树白线感知与拾取胶囊长按，全程绝不挥斧、绝不补食。
[[nodiscard]] TaskResult run_woodcut_pickup_task(TaskContext& ctx, const WoodcutPickupConfig& cfg);

} // namespace petit
