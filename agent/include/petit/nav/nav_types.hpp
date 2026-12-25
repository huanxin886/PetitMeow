#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/math/angle.hpp"
#include "petit/types.hpp"

namespace petit::nav {

inline constexpr double kNavPi = common::kPi;
inline constexpr double kDegToRad = kNavPi / 180.0;
inline constexpr double kRadToDeg = 180.0 / kNavPi;
inline constexpr double kInfCost = std::numeric_limits<double>::infinity();

struct Vec2d {
    double x = 0.0;
    double y = 0.0;

    bool operator==(const Vec2d& other) const = default;
};

// 行优先 3x3 矩阵（用于单帧梯形透视拉正单应矩阵 H_rect 及其逆矩阵）。
struct Mat3 {
    std::array<double, 9> m{1.0, 0.0, 0.0,
                            0.0, 1.0, 0.0,
                            0.0, 0.0, 1.0};

    static Mat3 identity() { return Mat3{}; }

    double at(int r, int c) const { return m[static_cast<std::size_t>(r * 3 + c)]; }
    double& at(int r, int c) { return m[static_cast<std::size_t>(r * 3 + c)]; }

    Mat3 operator*(const Mat3& rhs) const {
        Mat3 out{};
        out.m.fill(0.0);
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                double sum = 0.0;
                for (int k = 0; k < 3; ++k) {
                    sum += at(r, k) * rhs.at(k, c);
                }
                out.at(r, c) = sum;
            }
        }
        return out;
    }

    bool apply(double x, double y, Vec2d& out) const {
        const double w = m[6] * x + m[7] * y + m[8];
        if (!std::isfinite(w) || std::abs(w) < 1e-12) {
            return false;
        }
        const double inv_w = 1.0 / w;
        out.x = (m[0] * x + m[1] * y + m[2]) * inv_w;
        out.y = (m[3] * x + m[4] * y + m[5]) * inv_w;
        return std::isfinite(out.x) && std::isfinite(out.y);
    }
};

// 规范化角度到 [-180, 180)（正北 0°，顺时针为正，委托 L0 common::normalize_deg_180）。
inline double normalize_angle_deg(double deg) {
    return ::petit::common::normalize_deg_180(deg);
}

inline double angle_diff_deg(double target_deg, double source_deg) {
    return ::petit::common::angle_diff_deg(target_deg, source_deg);
}

// 加权可通行栅格枚举（与 grid.bin 逐字节存储一一对应）。
enum class GridCellKind : std::uint8_t {
    Walkable = 0,    // 平地 / 道路 / 广场 (cost = 1.0)
    Bridge = 1,      // 木桥 (cost = 1.0)
    Cliff1 = 2,      // 1 层矮悬崖边 (cost = 4.0, jump = true；短绕行优先于盲跳)
    NarrowRiver = 3, // 可跳跃窄河 (cost = 3.5, jump = true)
    WaterDeep = 4,   // 深海 / 宽河 (INF)
    Building = 5,    // 建筑 / 绿顶屋 (INF)
    CliffHigh = 6,   // 多层陡崖 / 瀑布 (INF)
    Trunk = 7,       // 树干中心格 (INF)
    Blocked = 8,     // 手动/通用封堵格 (INF)
};

inline double cell_base_cost(GridCellKind kind) {
    switch (kind) {
    case GridCellKind::Walkable:
    case GridCellKind::Bridge:
        return 1.0;
    case GridCellKind::Cliff1:
        return 4.0;
    case GridCellKind::NarrowRiver:
        return 3.5;
    case GridCellKind::WaterDeep:
    case GridCellKind::Building:
    case GridCellKind::CliffHigh:
    case GridCellKind::Trunk:
    case GridCellKind::Blocked:
    default:
        return kInfCost;
    }
}

// 按相邻两格高程档差 (dst_elev - src_elev) 评估附加转移代价与起跳需求：
// - 0 <-> 1 对应沙滩与 1 层草地缓坡过渡（无需起跳，仅施加 0.2 微幅上坡偏置）；
// - >=1 层的台地间 1 层上爬（1->2, 2->3）需起跳并附加 3.0 爬坡代价，使 <=3 格平路短绕行优先于起跳；
// - 1 层下跳（2->1, 3->2）同样需起跳（实测无跳下崖会被安全空气墙拦死，仅移 0.012m）并附加 2.0 代价；
// - 跨 >=2 层（|dz| >= 2）视为陡崖不可直越（+INF）。
inline double elevation_step_extra_cost(std::uint8_t src_elev,
                                        std::uint8_t dst_elev,
                                        bool* out_requires_jump = nullptr) {
    if (out_requires_jump != nullptr) {
        *out_requires_jump = false;
    }
    if (src_elev == dst_elev) {
        return 0.0;
    }
    const int dz = static_cast<int>(dst_elev) - static_cast<int>(src_elev);
    const int abs_dz = (dz >= 0) ? dz : -dz;
    if (abs_dz >= 2) {
        return kInfCost;
    }
    if (src_elev == 0u || dst_elev == 0u) {
        return (dz > 0) ? 0.2 : 0.0;
    }
    if (out_requires_jump != nullptr) {
        *out_requires_jump = true;
    }
    return (dz > 0) ? 3.0 : 2.0;
}

inline bool cell_requires_jump(GridCellKind kind) {
    return kind == GridCellKind::Cliff1 || kind == GridCellKind::NarrowRiver;
}

inline bool cell_is_walkable(GridCellKind kind) {
    return std::isfinite(cell_base_cost(kind));
}

struct GridData {
    int width = 0;
    int height = 0;
    double tile_size_px = 32.0;
    std::vector<std::uint8_t> cells;
    // 运行期软绕行附加代价（0 表示无额外代价，不写入 grid.bin 以保持 100% 磁盘兼容）。
    std::vector<float> soft_cost;
    // BPP 逐格地形高程档位（0=水/沙滩, 1=低草地, 2=中台地, 3=高台地, 4=山顶台地；空向量表示无高程数据，
    // 持久化走独立 elevation.bin 以保持 grid.bin 与 Kotlin 侧 100% 兼容）。
    std::vector<std::uint8_t> elevation;

    bool empty() const {
        return width <= 0 || height <= 0 ||
               cells.size() != static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    }

    bool in_bounds(int gx, int gy) const {
        return gx >= 0 && gy >= 0 && gx < width && gy < height;
    }

    GridCellKind get(int gx, int gy) const {
        if (!in_bounds(gx, gy) || empty()) {
            return GridCellKind::Blocked;
        }
        return static_cast<GridCellKind>(
            cells[static_cast<std::size_t>(gy) * static_cast<std::size_t>(width) +
                  static_cast<std::size_t>(gx)]);
    }

    void set(int gx, int gy, GridCellKind kind) {
        if (!in_bounds(gx, gy) || empty()) {
            return;
        }
        cells[static_cast<std::size_t>(gy) * static_cast<std::size_t>(width) +
              static_cast<std::size_t>(gx)] = static_cast<std::uint8_t>(kind);
    }

    bool has_elevation() const {
        return !empty() &&
               elevation.size() == static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    }

    std::uint8_t elevation_at(int gx, int gy) const {
        if (!in_bounds(gx, gy) || !has_elevation()) {
            return 0u;
        }
        return elevation[static_cast<std::size_t>(gy) * static_cast<std::size_t>(width) +
                         static_cast<std::size_t>(gx)];
    }

    void set_elevation(int gx, int gy, std::uint8_t level) {
        if (!in_bounds(gx, gy) || empty()) {
            return;
        }
        const std::size_t n = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
        if (elevation.size() != n) {
            elevation.assign(n, 0u);
        }
        elevation[static_cast<std::size_t>(gy) * static_cast<std::size_t>(width) +
                  static_cast<std::size_t>(gx)] = level;
    }

    bool has_soft_cost() const {
        return !empty() &&
               soft_cost.size() == static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    }

    double soft_cost_at(int gx, int gy) const {
        if (!in_bounds(gx, gy) ||
            soft_cost.size() != static_cast<std::size_t>(width) * static_cast<std::size_t>(height)) {
            return 0.0;
        }
        const float v = soft_cost[static_cast<std::size_t>(gy) * static_cast<std::size_t>(width) +
                                  static_cast<std::size_t>(gx)];
        return (std::isfinite(v) && v > 0.0f) ? static_cast<double>(v) : 0.0;
    }
};

// Max-zoom camera fit in source crop coordinates. The two pitches belong
// to the pre-rectification canvas, not to the square output texture.
struct MapGridProjection {
    int crop_w = 0;
    int crop_h = 0;
    double cx = 0.0;
    double k = 0.0;
    double pitch_x = 0.0;
    double pitch_y = 0.0;

    bool valid() const noexcept {
        return crop_w >= 96 && crop_h >= 80 && crop_w <= 16384 && crop_h <= 16384 &&
               cx >= 0.0 && cx <= crop_w && std::abs(k * crop_h) < 0.25 &&
               pitch_x >= 16.0 && pitch_x <= crop_w && pitch_y >= 16.0 && pitch_y <= crop_h;
    }
};

// pano_meta.json（字段与 Android Kotlin IslandMeta 严格对齐）。
struct IslandMeta {
    std::string island_id;
    std::string display_name;
    std::string center_dhash;
    double tile_size_px = 32.0;
    int grid_w = 0;
    int grid_h = 0;
    double origin_px_x = 0.0;
    double origin_px_y = 0.0;
    int pano_w = 0;
    int pano_h = 0;
    bool use_spherical_unwarp = false;
    // PR #54 Tier-A 最大放大网格拼接标记：为 true 时 reprobe_player_on_map 同样切最大放大 '+' 进行同尺度配准。
    bool flat_max_zoom = false;
    MapGridProjection grid_projection{};
    // 地图重建档位与 B（游戏缓存地形）溯源；terrain_only=true 时只有 grid.bin，
    // 没有 pano_rect/objects，寻路可用但砍树必须显式拒绝。
    std::string rebuild_tier = "original";
    bool terrain_only = false;
    bool bpp_used = false;
    std::string bpp_uid;
    std::string bpp_navmesh;
    std::string bpp_source_root;
    std::vector<std::string> bpp_missing_layers;
    Mat3 h_rect = Mat3::identity();
    std::int64_t updated_at = 0; // Unix epoch seconds

    Vec2d px_to_tile(double px_x, double px_y) const {
        const double inv = (tile_size_px > 1e-6) ? (1.0 / tile_size_px) : 1.0;
        return {(px_x - origin_px_x) * inv, (px_y - origin_px_y) * inv};
    }

    Vec2d tile_to_px(double tx, double ty) const {
        return {origin_px_x + tx * tile_size_px, origin_px_y + ty * tile_size_px};
    }
};

// objects.json 单条对象记录（坐标为统一拉正体素格坐标 tile coords，与 Kotlin MapObject 严格对齐）。
struct MapObject {
    std::string id;
    std::string species = "plain"; // "fruit" | "plain" | "building" | "landmark"
    bool has_fruit_now = false;
    double x = 0.0;
    double y = 0.0;
    double trunk_x = 0.0;
    double trunk_y = 0.0;
    double approach_x = 0.0;
    double approach_y = 0.0;
    double face_yaw_deg = 0.0;
    double confidence = 1.0;
    int dot_count = 0;
    std::string detector = "classical_voxel_v1";
    bool removed = false;
    Rect bbox_px{};
};

// user_overrides.json 中的矩形框选区域（tile 坐标）。
struct MapZone {
    std::string id;
    std::string label;
    double x = 0.0;
    double y = 0.0;
    double w = 0.0;
    double h = 0.0;
    std::vector<std::string> tasks;

    bool matches_task(std::string_view task_tag) const {
        if (tasks.empty()) {
            return false;
        }
        auto ieq = [](std::string_view a, std::string_view b) {
            if (a.size() != b.size()) return false;
            for (std::size_t i = 0; i < a.size(); ++i) {
                const auto ca = static_cast<unsigned char>(a[i]);
                const auto cb = static_cast<unsigned char>(b[i]);
                const auto la = (ca >= 'A' && ca <= 'Z') ? (ca - 'A' + 'a') : ca;
                const auto lb = (cb >= 'A' && cb <= 'Z') ? (cb - 'A' + 'a') : cb;
                if (la != lb) return false;
            }
            return true;
        };
        for (const auto& t : tasks) {
            if (t == "*" || ieq(t, task_tag)) {
                return true;
            }
        }
        return false;
    }

    bool contains(double px, double py) const {
        const double nx = (w < 0.0) ? (x + w) : x;
        const double ny = (h < 0.0) ? (y + h) : y;
        const double nw = std::abs(w);
        const double nh = std::abs(h);
        if (nw <= 0.0 || nh <= 0.0) {
            return false;
        }
        return px >= nx && px <= (nx + nw) && py >= ny && py <= (ny + nh);
    }
};

struct CustomMapNode {
    std::string id;
    std::string species = "plain";
    double x = 0.0;
    double y = 0.0;
    std::string note;
};

struct CellOverride {
    int gx = 0;
    int gy = 0;
    std::string kind = "blocked"; // "blocked" | "walkable"
};

// 任务地图寻路开始点（按 task_tag 绑定，坐标单位 tile，与 Kotlin TaskStartPoint 1:1 对齐）。
struct TaskStartPoint {
    std::string task_tag;
    double x = 0.0;
    double y = 0.0;
    double yaw_deg = 0.0;
    bool has_yaw = false;
    std::string label;
};

// user_overrides.json（与 Android Kotlin UserMapOverrides 严格精确对齐）。
struct UserMapOverrides {
    int schema_version = 1;
    std::int64_t revision = 0;
    std::string island_id;
    std::string zone_mode = "include_only_if_nonempty";
    std::vector<MapZone> include_zones;
    std::vector<MapZone> exclude_zones;
    std::vector<std::string> excluded_ids;
    std::vector<std::string> force_included_ids;
    std::vector<CustomMapNode> custom_nodes;
    std::map<std::string, std::string> type_overrides;
    std::vector<CellOverride> cell_overrides;
    std::vector<std::string> runtime_false_positives;
    std::vector<TaskStartPoint> start_points;
};

// calibration.json 运动学与定位标定参数（未标定初值对齐手机端外圈实测移速：满推 ~1.31 / 慢走 ~0.77 tiles/s）。
struct CalibrationData {
    // 未标定初值。三档比例按真机内存坐标实测校准（同一台机、60fps 去重后按速度阈值分档）：
    //   walk 2.989 m/s / sprint 4.180 m/s / slow 0.875 m/s，比例 1 : 1.398 : 0.293。
    // v_walk 保持 1.30 不动：它的单位是建图 tile 而不是世界格，tile 对应的米数
    // 由建图时的 tile_size_px 与全景尺度共同决定，需要实建一次图才能定，不能直接套 m/s。
    // 但 sprint 与 slow 相对 walk 的比例是与尺度无关的，可以直接用实测值。
    double v_walk = 1.30;                // tiles / s（无 BPP 未知尺度时的向后兼容初值）
    double v_sprint = 1.82;              // tiles / s（实测 1.3985×walk）
    double v_slow_walk = 0.75;           // tiles / s（摇杆内圈慢走档）
    double deg_per_camera_px = 0.215;    // deg / 720p px（对齐 kCameraBaseDegPerPx720 与实抓 0.212°/px）
    double arrow_foot_offset_px = 18.0;
    double px_to_tile_vo = 0.015;        // 3D 主画面像素位移 -> tile 位移（未标定时默认不参与位置融合）
    double move_startup_deadtime_s = 0.195; // C++ 65ms 落指驻留 + 游戏本体 ~130ms 起步滞后
    bool vo_translation_calibrated = false;
    bool yaw_calibrated = false;
    bool speed_calibrated = false;
    std::string self_player_name;
};

// BPP 网格物理尺度固定为 0.6 m/cell：实抓 cmd 150 稳态速度 2.895 / 4.049 / 0.80 m/s 对应 4.825 / 6.748 / 1.333 格/s。
inline void apply_bpp_metric_defaults(CalibrationData& calib) noexcept {
    calib.v_walk = 4.825;
    calib.v_sprint = 6.748;
    calib.v_slow_walk = 1.333;
    if (!calib.yaw_calibrated) {
        calib.deg_per_camera_px = 0.215;
    }
    calib.move_startup_deadtime_s = 0.195;
}

// 按标定参数计算摇杆推幅 move_magnitude∈[0,1] 与冲刺态下的有效移速（tiles/s）：
// 实抓 cmd 150 验证摇杆响应为三档阶跃平台（而非分段线性）：
// - mag <= 0.15：死区 0；
// - 0.15 < mag <= 0.65：内圈慢走恒速平台 v_slow_walk（涵盖半推 0.45 与实测 r=27.5..72px）；
// - mag > 0.65：外圈满速平台 v_walk（实测 r=84..152px 恒定 ±0.005m）。
inline double effective_motion_speed_tiles_s(const CalibrationData& calib,
                                             double move_magnitude,
                                             bool sprinting) noexcept {
    const double mag = std::isfinite(move_magnitude) ? std::clamp(move_magnitude, 0.0, 1.0) : 0.0;
    constexpr double kStickDeadzoneMag = 0.15;
    constexpr double kStickSlowUpperMag = 0.65;
    if (mag <= kStickDeadzoneMag) {
        return 0.0;
    }
    if (sprinting) {
        return (std::isfinite(calib.v_sprint) && calib.v_sprint > 0.0) ? calib.v_sprint : 0.0;
    }
    const double v_walk = (std::isfinite(calib.v_walk) && calib.v_walk > 0.0) ? calib.v_walk : 0.0;
    if (mag <= kStickSlowUpperMag) {
        return (std::isfinite(calib.v_slow_walk) && calib.v_slow_walk > 0.0 &&
                calib.v_slow_walk <= v_walk)
                   ? calib.v_slow_walk
                   : (v_walk * (0.80 / 2.895));
    }
    return v_walk;
}

// daily_progress.json（按 06:00 UTC+8 服务端日重置）。
struct DailyProgress {
    std::string game_day;
    std::vector<std::string> completed_ids;
    std::vector<std::string> shaken_ids;
};

// minimap_state.json 实时位姿与路径快照（<= 12 Hz 原子写出）。
struct MinimapStateSnapshot {
    std::string island_id;
    std::int64_t revision = 0;
    int pano_w = 0;
    int pano_h = 0;
    std::int64_t pano_updated_at = 0; // 对齐 pano_meta.json updated_at，供 Android 端自动淘汰旧全景 Bitmap
    std::string phase = "idle";       // "idle" | "ready" | "running" | "unreachable"
    double player_x = 0.0;
    double player_y = 0.0;
    double player_yaw_deg = 0.0;
    double sigma_xy = 0.0;
    double w_vo = 0.0;
    std::string target_id;
    std::vector<Vec2d> active_path;
    std::vector<std::string> tsp_order;
    int targets_total = 0;
    int targets_done = 0;
    std::string status = "idle";
    std::int64_t updated_at_ms = 0;
};

// 无向栅格边（用于动态跳跃失败封边）。
struct GridEdge {
    int x0 = 0;
    int y0 = 0;
    int x1 = 0;
    int y1 = 0;

    GridEdge canonical() const {
        if (x0 < x1 || (x0 == x1 && y0 <= y1)) {
            return *this;
        }
        return {x1, y1, x0, y0};
    }

    bool operator<(const GridEdge& other) const {
        const auto a = canonical();
        const auto b = other.canonical();
        if (a.x0 != b.x0) return a.x0 < b.x0;
        if (a.y0 != b.y0) return a.y0 < b.y0;
        if (a.x1 != b.x1) return a.x1 < b.x1;
        return a.y1 < b.y1;
    }

    bool operator==(const GridEdge& other) const {
        const auto a = canonical();
        const auto b = other.canonical();
        return a.x0 == b.x0 && a.y0 == b.y0 && a.x1 == b.x1 && a.y1 == b.y1;
    }
};

// 有向栅格步进边（用于单向台阶/高台封禁：(from -> to) 封禁不影响逆向 (to -> from)）。
struct DirectedGridStep {
    int from_gx = 0;
    int from_gy = 0;
    int to_gx = 0;
    int to_gy = 0;

    bool operator<(const DirectedGridStep& other) const noexcept {
        if (from_gx != other.from_gx) return from_gx < other.from_gx;
        if (from_gy != other.from_gy) return from_gy < other.from_gy;
        if (to_gx != other.to_gx) return to_gx < other.to_gx;
        return to_gy < other.to_gy;
    }

    bool operator==(const DirectedGridStep& other) const noexcept = default;
};

struct Waypoint {
    int gx = 0;
    int gy = 0;
    double x = 0.0;
    double y = 0.0;
    bool jump = false;
};

struct Pose2D {
    double x = 0.0;
    double y = 0.0;
    double yaw_deg = 0.0;       // 0 = 正北 (-y), +90 = 正东 (+x)
    double sigma_xy = 0.5;      // tile 单位不确定半径
    double sigma_yaw_deg = 10.0;
    double w_vo = 0.0;
    bool yaw_known = true;
};

} // namespace petit::nav
