#pragma once

#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/math/angle.hpp"
#include "petit/image.hpp"
#include "petit/line_route.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/tasks.hpp"

namespace petit::nav {

// 对齐上游 #763 / #1038 / #1061：1280x720 俯视侧向平移几何与决策常量。
inline constexpr int kSideNormW = 1280;
inline constexpr int kSideNormH = 720;
inline constexpr double kSideOx = 640.0;
inline constexpr double kSideOy = 450.0;
inline constexpr int kSideCharX0 = 545;
inline constexpr int kSideCharY0 = 270;
inline constexpr int kSideCharX1 = 735;
inline constexpr int kSideCharY1 = 490;
inline constexpr int kSideRoadSearchY0 = 345;
inline constexpr int kSideRoadSearchY1 = 590;
inline constexpr int kSideRoadBin = 8;
inline constexpr double kSideTileDy = 67.0;
inline constexpr int kSideTileHalfH = 22;
inline constexpr double kSidePitchRoad = 100.0;
inline constexpr double kSidePitchTile = 93.5;

// 安全停机与策略阈值（PR #1038：已移除单段 60 格 LEG_MAX_PX 硬上限，仅保留三道安全兜底）。
inline constexpr double kSideNoTileStopPx = 3200.0; // 连续 32 格无砍树点 -> 按路线走完处理
inline constexpr int kSideLostStop = 4;             // 连续 4 步认不出脚下白线 -> line_lost
inline constexpr double kSideTurnAheadPx = 150.0;
inline constexpr int kSideTurnVerifyFrames = 3;
inline constexpr double kSideLatSpeedInit = 300.0;
inline constexpr double kSideLatSpeedMin = 120.0;
inline constexpr double kSideLatSpeedMax = 500.0;
inline constexpr double kSideVertSpeedInit = 250.0;
inline constexpr double kSideVertSpeedMin = 140.0;
inline constexpr double kSideVertSpeedMax = 400.0;
inline constexpr double kSidePassMarginPx = 80.0;
inline constexpr double kSidePassBehindPx = 40.0;
inline constexpr double kSideBackPx = 160.0;
inline constexpr double kSideCornerTolPx = 22.0;
inline constexpr double kSideAlignTolPx = 25.0;
inline constexpr double kSideAlignAcceptPx = 30.0;
inline constexpr double kSideEndNearPx = 160.0;
inline constexpr int kSideEndConfirm = 3;
inline constexpr int kSideEndWaitMax = 3;
inline constexpr int kSideUnsureLooks = 3;

struct SideRoadEnd {
    std::optional<double> x;
    std::string reason = "none"; // "edge" | "stop" | "hidden" | "none"
    std::string turn;            // "" | "up" | "down"
    std::optional<double> turn_x;
};

struct SideRoad {
    double y = 0.0; // Road center at x = kSideOx
    double k = 0.0; // Slope dy/dx
    std::vector<std::pair<double, double>> pts;
    SideRoadEnd left;
    SideRoadEnd right;
    std::vector<std::string> feet_turn; // ["up"] / ["down"]
    std::map<std::string, double> feet_x;

    double deg() const noexcept {
        return std::atan(k) * (180.0 / common::kPi);
    }
    double dy() const noexcept { return y - kSideOy; }
    double y_at(double x) const noexcept { return y + k * (x - kSideOx); }
    const SideRoadEnd& end(std::string_view side) const noexcept {
        return (side == "left") ? left : right;
    }
};

struct SideTile {
    double x = 0.0;
    double y = 0.0;
    int w = 0;
    std::string kind = "full"; // "full" | "part"
    int side = 1;              // +1: above road (tree side), -1: below
    double frac = 0.0;
};

struct SideSight {
    std::optional<SideRoad> road;
    std::vector<SideTile> tiles;
    double ms = 0.0;

    std::vector<SideTile> tiles_on(int side = 1) const;
};

struct SideTileRec {
    double u = 0.0;
    int n = 1;
    bool chopped = false;
    int first_step = 0;
    int last_step = 0;
    std::string kinds; // 'f' / 'p' / 'i'
    double first_fwd = 0.0;
};

struct SideEndRec {
    struct Obs {
        double u = 0.0;
        double dist = 0.0;
        int step = 0;
    };

    double u = 0.0;
    std::string kind; // "up" | "down" | "stop"
    int seen = 1;
    int passes = 0;
    std::vector<Obs> obs;
    int last_step = 0;
    int looks = 0;

    bool overruled() const noexcept { return passes >= std::max(2, seen); }
    bool ok() const noexcept { return seen >= 2 && !overruled(); }
    bool unsure() const noexcept { return seen < 2 && !overruled(); }
};

struct SideObserveInfo {
    double fix = 0.0;
    bool has_fix = false;
    std::string end_reason;
    std::string end_turn;
    double end_fwd = 0.0;
    std::string feet_turn;
};

class SideLegTrack {
public:
    explicit SideLegTrack(int ahead = 1) noexcept : ahead_(ahead >= 0 ? 1 : -1) {}

    int ahead() const noexcept { return ahead_; }
    double s() const noexcept { return s_; }
    double walked() const noexcept { return walked_; }
    std::vector<SideTileRec>& tiles() noexcept { return tiles_; }
    const std::vector<SideTileRec>& tiles() const noexcept { return tiles_; }
    std::vector<SideEndRec>& ends() noexcept { return ends_; }
    const std::vector<SideEndRec>& ends() const noexcept { return ends_; }
    const std::vector<double>& vetoed() const noexcept { return vetoed_; }

    void moved(double du) noexcept;
    double fwd(double u) const noexcept { return (u - s_) * static_cast<double>(ahead_); }

    SideObserveInfo observe(const SideSight& sight, int step);
    const SideEndRec* stop_at() const;
    SideEndRec* stop_at_mut();
    std::pair<std::string, std::optional<double>> ahead_end(const SideSight& sight) const;
    SideTileRec* target(const SideEndRec* limit, double back_px = kSideBackPx);
    void veto(const SideEndRec& rec);
    std::string summary() const;

private:
    double align_tiles(const std::vector<std::pair<double, SideTile>>& seen) const;
    SideTileRec* nearest_tile(double u);
    void end_seen(double u, const std::string& kind, int step);
    void record_passes(double u_road);

    int ahead_ = 1;
    double s_ = 0.0;
    double walked_ = 0.0;
    std::vector<SideTileRec> tiles_;
    std::vector<SideEndRec> ends_;
    std::vector<double> vetoed_;
};

struct SideGroundShift {
    double dx = 0.0;
    double dy = 0.0;
    double confidence = 0.0;
};

// 透视前缩补偿后的 4 折路网偏角（度），与镜头朝前路线极性一致。
double skew_from_side_slope(double slope) noexcept;

// 屏幕行 y 对应的单格像素步距。
double side_pitch_at(double y) noexcept;

// 不依赖日照时间的竖路剖面探测（起步判断镜头是否朝前）。
bool detect_side_forward_road(const ImageView& frame);

// 解析单帧侧向平移画面（自动归一化至 1280x720）：脚下横路（含 PR #1061 occ>=3 尽头边界防误判）+ 砍树点沙土砖。
SideSight see_side_frame(const ImageView& frame);

// 基于路旁整块沙土砖的帧间地面平移估计（屏幕弹窗/拾取提示遮挡全局 VO 时的回退）。
std::optional<double> side_tile_shift(const std::vector<std::pair<double, double>>& prev_tiles,
                                      const std::vector<std::pair<double, double>>& cur_tiles,
                                      int direction = 0);

// 基于非角色/非 HUD/非静止 UI 列的帧间地面平移估计（对齐到路行 100px/格尺度）。
SideGroundShift side_ground_shift(const ImageView& prev, const ImageView& cur);

// 侧向平移重连恢复与会话级状态（PR #1061：重连清空待验证转弯与旧段瞬态计数，同时保留会话级灵敏度标定）。
struct SidePendingTurn {
    SideLegTrack old_track;
    SideEndRec corner;
    int k = 0;
};

struct SideRouteState {
    int ahead = 1;
    SideLegTrack track{1};
    double walk_mark_base = 0.0;
    std::optional<SidePendingTurn> pending_turn;
    int turn_bad = 0;
    double turn_d = 0.0;
    int no_road = 0;
    std::optional<double> last_skew;
    int yaw_flips = 0;
    double last_rail = 0.0;
    int stuck = 0;
    int align_tries = 0;
    int corner_tries = 0;
    int end_waits = 0;
    double no_tile_px = 0.0;
    int steps = 0;
    int trees = 0;
    int chop_step = 0;
    int corners = 0;
    YawSensitivity yaw_cal;

    explicit SideRouteState(int ahead_dir = 1) noexcept : ahead(ahead_dir >= 0 ? 1 : -1), track(ahead) {}

    // PR #1061：断线重连后重建本段路线记录并清空全部瞬态/待验证转弯状态，保留 yaw_cal。
    void reset_on_network_recovered() noexcept;
};

// 执行白线路线 · 侧向平移自动砍树（#763 / #1038 / #1061）。
bool run_woodcut_side_route(TaskContext& ctx, const AutoWoodcuttingConfig& cfg);

} // namespace petit::nav
