#pragma once

#include <cmath>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/line_route.hpp"
#include "petit/water_vision.hpp"

namespace petit {

// 上游 #885 / #1006 分段环形鱼塘内岸巡逻与靠岸钓位常数（1280x720 基准，导航计算使用 320x180 1/4 分辨率）。
inline constexpr int kInnerBankScale = 4;
inline constexpr int kInnerBankGridW = 320;
inline constexpr int kInnerBankGridH = 180;
inline constexpr int kInnerBankCenterX = 160;
inline constexpr int kInnerBankCenterY = 105;
inline constexpr int kInnerBankFeetY = 112;
inline constexpr int kInnerBankOffsetCells = 13;     // 52px @ 720p
inline constexpr int kInnerBankMaxDividerGap = 88;   // 1/4 分辨率下相邻水塘窄路最大跨度
inline constexpr int kInnerBankMaxRejoinAttempts = 4;
inline constexpr int kInnerBankMaxRealignments = 10;
inline constexpr double kInnerBankCastOffsetPx720 = 38.0;
inline constexpr double kInnerBankFishMaxDistPx720 = 360.0;
inline constexpr double kInnerBankTrackDistPx720 = 420.0;
inline constexpr double kInnerBankReadyMaxDistPx720 = 315.0;
inline constexpr double kInnerBankLowerReadyMaxDistPx720 = 345.0;
inline constexpr double kInnerBankWalkPxPerSec = 270.0;

// 2D 凸包（Andrew 单调链，输入/输出为整数格点，逆时针有序且无重复端点）。
std::vector<Point> convex_hull_2d(std::vector<Point> pts);

// 仅修复角色模型在近岸水缘造成的局部鼓包（不改动用于识鱼与抛竿的原始水面掩膜）。
Image repair_pond_walking_mask_small(const ImageView& water_small, int inward_sign);

// 塘间窄路分隔桥接结果（1/4 分辨率镜像后坐标，水始终位于左侧）。
struct InnerBankDivider {
    int top = 0;
    int bottom = 0;
    int upper_lip = 0;
    int lower_lip = 0;

    int edge(int row) const noexcept;
    void bridge(Image& steering_mask) const;
};

// 对局部凹陷岸线使用凸包弦填平，绕开窄草刺同时保留真实 90° 大拐角。
void apply_inner_bank_envelope(Image& steering_mask);

// 规范化后的有向内岸几何（320x180，已按 inward 镜像使水恒在左侧）。
struct InnerBankGeometry {
    int inward = 0;     // +1: 水在左（顺时针）, -1: 水在右（逆时针）
    Image raw_water;    // 320x180 原始水面（镜像后，用于防跨水附着校验）
    Image steering;     // 320x180 导航副本（已做凸包凹岸修整与塘间岔路桥接）
    std::optional<InnerBankDivider> divider;

    // 从任意尺寸水掩膜构建有向内岸几何；preferred_inward==0 时自动探测水体所在侧。
    static std::optional<InnerBankGeometry> build(const ImageView& water_mask, int preferred_inward = 0);

    // 沿原巡逻方向追踪最近可达干燥等距轮廓（返回 320x180 镜像坐标点序列）。
    std::vector<Point> trace(double origin_y_small, double clearance_px_720) const;

    // 裁剪至屏幕安全可见区 [3, 317) x [3, 177)。
    static std::vector<Point> visible_arc(const std::vector<Point>& pts);

    // 将 320x180 镜像坐标还原为 1280x720 屏幕坐标。
    Point screen_xy_720(Point small_pt) const noexcept;
};

// 鱼影短期记忆：仅用于指导下一帧回头复核，绝不直接向陈旧屏幕坐标抛竿。
struct BankSightings {
    std::optional<std::pair<FishShadow, FishShadow>> pair;
    std::optional<FishShadow> previous;
    double previous_at = -std::numeric_limits<double>::infinity();
    std::optional<FishShadow> pending;
    double seen_at = -std::numeric_limits<double>::infinity();
    bool lost_lock = false;

    void clear() noexcept;
    void observe(const std::vector<FishShadow>& fishes,
                 const FishShadow& active,
                 double now_s,
                 std::string_view quality,
                 double scale = 1.0);
    std::optional<FishShadow> take(double now_s) noexcept;
    static bool can_recheck(const FishShadow& fish, bool moving = false, double scale = 1.0) noexcept;
    bool remember_passed(const FishShadow& fish, double now_s, bool moving = false, double scale = 1.0) noexcept;
};

struct InnerBankPlan {
    LineObservation observation{};
    Point near_xy_720{};
    Point far_xy_720{};
    double bearing_deg = 0.0;
    double preview_bearing_deg = 0.0;
    double reach_px_720 = 0.0;
    double dist_to_line_px_720 = 0.0;
    int rejoin_dx_720 = 0;         // 非 0 表示误入岔路且验证内侧干地，需向内横移回归
    bool realigning = false;       // 抛竿后背对岸线，沿切线原地回正
    std::string fallback_reason;
};

// 分段环塘内岸巡逻状态机：方向仅在产出有效方案后锁存，单次任务内保持不变。
class InnerBankRoute {
public:
    int inward = 0;  // +1: 水在左(顺时针), -1: 水在右(逆时针), 0: 未锁
    int rejoin_dx_720 = 0;
    int attempts = 0;
    int realignments = 0;
    bool advance_once = false;
    double careful_until_s = 0.0;
    double last_reverse_s = -std::numeric_limits<double>::infinity();
    BankSightings sightings;

    std::string side_name() const {
        if (inward > 0) return "left";
        if (inward < 0) return "right";
        return {};
    }

    bool anticipate(const std::vector<FishShadow>& fishes, double now_s, double scale = 1.0) noexcept;
    double backstep_seconds(const FishShadow& fish, double now_s, double scale = 1.0) noexcept;

    InnerBankPlan plan(const ImageView& water_mask,
                       const CoordMapper& mapper,
                       double current_heading);
};

// 沿岸靠岸走位结果（用于垂直岸线抛竿对位及身后回扫）。
struct BankPosition {
    std::vector<Point> path_720;
    double move_angle = 0.0;
    int dx_720 = 0;
    int dy_720 = 0;
    bool needs_move = false;
    bool is_backward = false;

    double length_720() const noexcept {
        return std::hypot(static_cast<double>(dx_720), static_cast<double>(dy_720));
    }
};

// 沿固定顺/逆时针巡逻方向排序候选鱼影（优先处理即将经过的钓位，减少折返）。
std::vector<FishShadow> order_fish_along_inner_bank(const std::vector<FishShadow>& candidates,
                                                    const ImageView& water_mask,
                                                    Size frame_size,
                                                    int inward_sign,
                                                    std::string_view quality,
                                                    double scale = 1.0);

// 区分鱼影追踪范围与抛竿范围，过滤陆地隔断并沿岸排序。
std::vector<FishShadow> select_inner_bank_targets(const std::vector<FishShadow>& eligible,
                                                  const ImageView& water_mask,
                                                  Size frame_size,
                                                  int inward_sign,
                                                  std::string_view quality,
                                                  bool tracking = false,
                                                  double scale = 1.0);

// 判断鱼影是否已处于当前站位的可抛竿范围（含近前方放宽与无陆地隔断）。
bool inner_bank_cast_in_range(const FishShadow& fish,
                              const ImageView& water_mask,
                              Size frame_size,
                              double scale = 1.0);

// 根据岸线局部切线计算尽量垂直于岸线的最佳钓位及安全步进方案（支持鱼影速度补偿）。
std::optional<BankPosition> compute_inner_bank_position(const FishShadow& fish,
                                                        const ImageView& water_mask,
                                                        Size frame_size,
                                                        int inward_sign,
                                                        double vx_720 = 0.0,
                                                        double vy_720 = 0.0,
                                                        double scale = 1.0);

// 沿内岸向后短步暴露尾侧水域（不跨越塘间岔路）。
std::optional<BankPosition> plan_inner_bank_scan_behind(const ImageView& water_mask,
                                                        int inward_sign);

// 移动补偿匹配：沿巡逻行进方向关联新帧可达鱼影，拒绝跨水或逆行误跳。
std::optional<FishShadow> match_fish_on_inner_bank(const std::vector<FishShadow>& previous,
                                                   const std::vector<FishShadow>& visible,
                                                   int direction,
                                                   double scale = 1.0);

// 双鱼相对矢量匹配：抬竿镜头平移时利用相邻鱼影相对位移保持原选中目标不切换。
std::optional<FishShadow> select_paired_inner_bank_fish(const std::vector<FishShadow>& hits,
                                                        const FishShadow& current,
                                                        const FishShadow& partner);

}  // namespace petit
