#pragma once

#include <cstddef>
#include <vector>

namespace petit::coastal {

// 大码头自动脱困阈值与参数（单位与来源均标明，避免魔法数字）。
constexpr int kLargeDockEnterUnderFeetPx = 18000;  // 脚下木板像素达到该值判定已身处宽大木甲板内部
constexpr int kLargeDockEnterNearFeetPx = 25000;   // 近脚木板像素门槛（需配合总像素门槛）
constexpr int kLargeDockEnterTotalPx = 120000;     // 全屏木码头像素门槛（区分窄小木桥与好友家大码头）

constexpr int kLargeDockClearUnderFeetPx = 1500;   // 真离甲板验收：脚下木板像素上限
constexpr int kLargeDockClearNearFeetPx = 3000;    // 真离甲板验收：近脚木板像素上限

constexpr int kLargeDockScanStepsMin = 9;          // 360° 环扫最少采样数（8次*220=1760px≈378°@0.215°/px，精准单圈无双圈空转）
constexpr int kLargeDockScanStepsMax = 14;         // 360° 环扫最多采样数
constexpr double kLargeDockScanStepDxPx = 220.0;   // 单步水平转镜像素（与 scan_360_in_place 对齐，不触发分段停顿）
constexpr double kLargeDockPitchUpDyPx = -240.0;   // 环扫前抬至平视纵向拖拽像素（分 2 段×-120px，与 scan_360_in_place 步幅一致，彻底越过触控死区）
constexpr double kLargeDockPitchDownDyPx = 240.0;  // 环扫后恢复常规俯仰角纵向拖拽像素（分 2 段×+120px）
constexpr double kLargeDockCornerBackoffS = 0.55;  // 顶到护栏/死角时先纯后退脱离碰撞盒再侧滑的时长（秒）

constexpr double kLargeDockEscapeBudgetS = 36.0;        // 单次大码头脱困总时长上限（秒）
constexpr int kLargeDockMaxWalkSegments = 12;           // 阶段 B 最多推进段数
constexpr double kLargeDockWalkSegmentS = 1.45;         // 阶段 B 单段推进时长（秒）
constexpr double kLargeDockDodgeSegmentS = 2.10;        // 遇栏杆停滞时的持续横移滑墙步长（秒，单次至少跨过整段护栏/亭宽）
constexpr double kLargeDockSeaTurnAwayMinOcean = 0.20;  // 推进中正对海侧栏杆触发转离的海面占比门槛（杜绝 24%~26% 斜海角死顶）
constexpr double kLargeDockHeadingGuardMinOcean = 0.15; // 首段推进即面向海面时触发即时转离的门槛
constexpr double kLargeDockSeaQuarterTurnDxPx = 420.0;  // 遇海侧栏杆时按 90° 步进转离（2×210px≈90°@0.215°/px，彻底杜绝东西海侧 180° 乒乓）
constexpr double kLargeDockLandLockMinGrass = 0.12;     // 正前方已锁定陆地出口的最小草地占比
constexpr double kLargeDockLandLockMaxOcean = 0.08;     // 正前方已锁定陆地出口的最大海面占比
constexpr double kLargeDockDirectExitMinGrass = 0.25;   // 闭环回退锁定陆侧直出方向的最小草地占比下限
constexpr double kLargeDockDirectExitMaxOcean = 0.03;   // 闭环回退锁定陆侧直出方向的最大海面占比
constexpr double kLargeDockRewindLockMinGrass = 0.15;   // 低草地场景下闭环回退确认陆侧出口的最小草地占比
constexpr double kLargeDockRewindPeakRatio = 0.70;      // 闭环回退命中全周最高草地峰值的比例门槛（避免停在侧岸边缘）
constexpr double kLargeDockPostEscapeSlideS = 2.4;      // 离板后被码头建筑遮挡视野时的侧向挪步时长（秒）
constexpr double kLargeDockPostEscapeCooldownS = 10.0;  // 真离甲板后的绕码头冷却（秒）

// 8 向环扫或步进验收时的单帧场景摘要。
struct LargeDockScanSample {
    double ocean_ratio{0.0};
    double raw_deep_ocean_ratio{0.0};
    double inland_grass_ratio{0.0};
    double inland_snow_ratio{0.0};
    int under_feet_px{0};
    int near_feet_px{0};
    int ahead_px{0};
    int total_px{0};
    bool in_no_go_zone{false};
    bool valid{true};  // 抓帧失败时置 false，从圆周海面质心与候选方向中剔除，绝不伪造 100% 海面
};

// 8 向环扫选出的最佳背海朝陆出口航向。
struct LargeDockHeadingChoice {
    int best_index{0};
    double best_score{0.0};
    double min_ocean{1.0};
    double max_ocean{0.0};
    bool valid{false};
};

// 大码头脱困最终状态（绝不将超时或未离板误报为成功；局部预算到期返回 BudgetExhausted，绝不伪装成 Stopped 误杀巡海）。
enum class LargeDockEscapeStatus {
    Escaped,
    Failed,
    BudgetExhausted,
    Stopped,
};

// 判断当前是否已身处大面积木甲板内部（与岸边遇到窄小木码头分流）。
[[nodiscard]] bool is_trapped_on_large_dock(const LargeDockScanSample& sample) noexcept;

// 判断角色脚下是否已彻底离开木甲板（严格验收，防止虚假脱困）。
[[nodiscard]] bool is_clear_of_large_dock(const LargeDockScanSample& sample) noexcept;

// 判断单帧是否已正对清晰陆侧出口（高草地且几乎无海面），用于环扫与回退闭环早停。
[[nodiscard]] bool is_direct_large_dock_exit(
    const LargeDockScanSample& sample,
    double min_grass = kLargeDockDirectExitMinGrass) noexcept;

// 为大码头内部单个观察方向打分：强避海、强趋陆，不再因出口木栈道而扣死分数。
[[nodiscard]] double score_large_dock_exit_heading(const LargeDockScanSample& sample) noexcept;

// 从环扫采样序列中选出最佳陆侧出口方向；采样为空时返回 valid=false。
[[nodiscard]] LargeDockHeadingChoice select_large_dock_exit_heading(
    const std::vector<LargeDockScanSample>& samples) noexcept;

// 按当前设备每像素偏航灵敏度计算覆盖 360° 所需的环扫步数（钳制在 [8, 16]）。
[[nodiscard]] int compute_large_dock_scan_steps(double deg_per_px720) noexcept;

// 计算从当前环扫终点回转到 best_index 的最短步数（正数向右转，负数向左转）。
[[nodiscard]] int compute_shortest_scan_turn_steps(int best_index, int total_steps) noexcept;

// 按实际已向右拖拽步数精确反向回退到 best_index（始终 <= 0，杜绝 360° 标定误差导致冲海）。
[[nodiscard]] int compute_exact_scan_rewind_steps(int best_index, int steps_dragged) noexcept;

// 计算在甲板上顶到栏杆/货箱停滞时的自适应滑墙偏转角（弧度）。
[[nodiscard]] double compute_large_dock_stall_dodge_angle(
    double base_fwd_rad,
    int consecutive_stalls,
    int dodge_sign) noexcept;

// 判断大码头推进遇阻时是否应转镜头：出口草地已在正前方且为首次剐蹭时保持朝向仅侧移。
[[nodiscard]] bool should_rotate_camera_on_large_dock_stall(
    const LargeDockScanSample& sample,
    int consecutive_stalls) noexcept;

// 纯视觉大码头推进中心线纠偏（弧度）：根据视野左右半幅海面/栏杆迫近占比差，
// 返回背离贴边侧的温和连续摇杆偏转角（正值向右偏、负值向左偏，限幅 ±max_bias_rad），避免盲撞围栏。
[[nodiscard]] double compute_large_dock_centerline_bias_rad(
    double left_edge_exposure,
    double right_edge_exposure,
    double max_bias_rad = 0.32) noexcept;

// 将中心线纠偏量叠加至虚拟摇杆基准前推角，保持移动端连续向量特征。
[[nodiscard]] double compute_large_dock_centerline_walk_angle(
    double base_fwd_rad,
    double left_edge_exposure,
    double right_edge_exposure,
    double max_bias_rad = 0.32) noexcept;

}  // namespace petit::coastal
