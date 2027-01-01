#pragma once

#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/dock_departure.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/nav/pose_estimator.hpp"
#include "petit/nav/route_planner.hpp"
#include "petit/nav/session_obstacle_overlay.hpp"
#include "petit/tasks.hpp"

namespace petit {

class VirtualJoystick;

namespace nav {

// 栅格瓦片整型坐标（tile 中心位于 (gx + 0.5, gy + 0.5)）。
struct TileCoord {
    int gx = 0;
    int gy = 0;

    double center_x() const noexcept { return static_cast<double>(gx) + 0.5; }
    double center_y() const noexcept { return static_cast<double>(gy) + 0.5; }
    Point to_point() const noexcept { return Point{gx, gy}; }

    bool operator==(const TileCoord& other) const = default;
};

// 全任务规范化导航画像（决定路点拓扑、岸线/河岸偏好与区域约束作用域）。
enum class NavTaskProfile {
    Woodcutting,
    CoastalFishing,
    RiverFishing,
    BazaarFishing,
    CoastalPickup,
    BugCatch,
    TongsCatch,
    NpcChat,
    AutoNavigate,
    NavigateToCoast,
};

NavTaskProfile nav_profile_from_tag(std::string_view task_tag) noexcept;

// 自动寻路至海边结果（与 @builder-nav-social 冻结共享契约）。
struct CoastNavResult {
    bool ok = true;
    bool arrived = false;
    bool used_cached_map = false;
    bool used_uncached_map_fallback = false;
    double elapsed_s = 0.0;
    std::string message;
};

// ---- 共享导航基础工具（从 task_nav_actions.cpp 提升） ----

std::int64_t current_epoch_sec();
std::int64_t current_epoch_ms();
std::filesystem::path resolve_pi_root(const TaskContext& ctx,
                                      const std::filesystem::path& explicit_root = {});

void emit_nav_metric(TaskContext& ctx,
                     std::string_view island_id,
                     std::int64_t revision,
                     int targets_total,
                     int targets_done,
                     int active_zone_count,
                     double sigma_xy,
                     int reprobes,
                     double fps);

void sleep_interruptible(TaskContext& ctx, double seconds);

// 统一无惯性分段拖动：非 Accessibility 模式走 L0 interpolate_swipe_points 分段匀速拖动并在终点停顿消惯性；
// Accessibility 模式自动退回慢速单指 swipe，异常/中断时经 TouchReleaseGuard 保证释放触点。
void swipe_controlled_no_inertia(TaskContext& ctx,
                                 int x0,
                                 int y0,
                                 int x1,
                                 int y1,
                                 int dur_ms,
                                 int steps = 10,
                                 double end_hold_s = 0.07,
                                 int accessibility_min_dur_ms = 360,
                                 const std::function<bool()>& extra_stop = {});

// 移动端打开大地图失败的结构化原因：
// - ServiceUnavailableIndoor / MapRejectedIndoor：已点开手机并点击「地图」后被游戏拒绝或提示当前区域暂不可用（典型室内场景），应立即止损；
// - MapOpenFailed：点击手机钮未展开/未找到图标等偶发可重试失败，保留常规有限重试。
enum class MapOpenFailure : std::uint8_t {
    None = 0,
    Stopped,
    ServiceUnavailableIndoor,
    MapRejectedIndoor,
    MapOpenFailed,
};

// 移动端大地图入口/关闭/缩放与区域负荷显示切换：严禁发送 Android keyevent 4；
// 最小/最大缩放统一点左侧 '-' / '+' 钮，不依赖真机上不稳定的多指捏合。
bool open_mobile_map(TaskContext& ctx,
                     double settle_s = 1.35,
                     std::string* out_profile_name = nullptr,
                     MapOpenFailure* out_failure = nullptr);
bool close_mobile_map(TaskContext& ctx, double settle_s = 0.45);

// 统一 RAII 移动端大地图浮层守卫（替代散落 4 处的 MapOverlayGuard / LocalMapCloseGuard / MapCloseGuard）：
// 退出作用域必调用 close_mobile_map，且严禁将异常抛离析构函数。
class MapOverlayGuard {
public:
    explicit MapOverlayGuard(TaskContext& ctx, bool armed = true) noexcept
        : ctx_(&ctx), armed_(armed) {}
    ~MapOverlayGuard() noexcept { close(); }
    MapOverlayGuard(const MapOverlayGuard&) = delete;
    MapOverlayGuard& operator=(const MapOverlayGuard&) = delete;

    void close() noexcept {
        if (!armed_ || ctx_ == nullptr) {
            return;
        }
        armed_ = false;
        TaskContext* target = ctx_;
        ctx_ = nullptr;
        try {
            (void)close_mobile_map(*target);
        } catch (const std::exception& e) {
            target->emit_log(std::string("[warn] MapOverlayGuard 关闭大地图异常: ") + e.what());
        } catch (...) {
            target->emit_log("[warn] MapOverlayGuard 关闭大地图未知异常");
        }
    }

    void close_now() noexcept { close(); }
    void dismiss() noexcept {
        armed_ = false;
        ctx_ = nullptr;
    }

private:
    TaskContext* ctx_ = nullptr;
    bool armed_ = false;
};
bool ensure_min_map_zoom(TaskContext& ctx,
                         bool assume_min_zoom = false,
                         double manual_zoom_grace_s = 8.0);
bool ensure_max_map_zoom(TaskContext& ctx, double deadline_s = 0.0);
bool set_mobile_region_load_grid(TaskContext& ctx, bool enable);

// 读取大地图标题栏 OCR（隐私红线：调用方严禁将原始名称写入日志、METRIC 或 minimap_state.json）。
std::string ocr_planet_name(TaskContext& ctx,
                            const ImageView& map_frame,
                            std::string_view fallback = "island");
NameOcrCallback make_name_ocr_cb(TaskContext& ctx);
FullOcrCallback make_full_ocr_cb(TaskContext& ctx);

std::optional<std::pair<std::string, double>> locate_cached_island(
    const std::filesystem::path& pi_root,
    std::string_view preferred_id,
    std::string_view fingerprint_id,
    const ImageView& center_frame,
    double match_ncc_thresh = 0.78,
    std::string_view planet_name = {});

// Project a player hit through the fitted grid camera, or the legacy spherical/translation path.
// 缺全景图时严格返回 nullopt；同尺寸仍走高通子窗/相位相关真实配准；落点须通过 is_projected_pt_in_valid_pano 校验。
std::optional<PlayerArrowHit> project_map_hit_to_pano_px(
    const ImageView& frame_bgr,
    const PlayerArrowHit& screen_hit,
    const ImageView& pano_bgr,
    const IslandMeta& meta,
    std::optional<Vec2d> predicted_pano_px = std::nullopt,
    double* out_reg_ncc = nullptr);

// 同态高通降采样粗配准（cur 相对 prev 的像素偏移 reg_dx/reg_dy），供增量更新在初始 phase_correlate 失败时二次配准。
std::optional<Vec2d> estimate_coarse_highpass_shift(const ImageView& prev_pano_bgr,
                                                    const ImageView& new_pano_bgr,
                                                    double* out_ncc = nullptr);

// 定向开 M 图闭环纠偏：中心帧优先 -> 四向离屏白色小箭头顺向滑入屏幕内侧 -> 名字导向拉回中心 -> 0~2 次定向拖拽 -> 钳位螺旋兜底；
// 传入非空 pano_bgr 时自动将实际捕获视口帧中的屏幕坐标投影配准回全景画布坐标；
// 只要成功打开大地图，退出前通过 RAII 守卫确保关闭地图浮层。
std::optional<PlayerArrowHit> reprobe_player_on_map(TaskContext& ctx,
                                                    const IslandMeta& meta,
                                                    const Pose2D& predicted_pose,
                                                    const CalibrationData& calib,
                                                    bool assume_min_zoom = true,
                                                    double grace_s = 0.0,
                                                    bool* out_map_opened = nullptr,
                                                    const ImageView& pano_bgr = {},
                                                    std::string* out_confirmed_name = nullptr);

// ---- 非 PII 不透明目标键与进程内线程安全会话锚点缓存 ----

// 64-bit FNV-1a 哈希：将目标键映射为不透明整型键，避免日志或内存表留存原始玩家/好友/岛屿名。
std::uint64_t hash_target_key_fnv1a(std::string_view raw) noexcept;

void remember_session_anchor(std::string_view island_id,
                             std::uint64_t key_hash,
                             TileCoord tile);
std::optional<TileCoord> lookup_session_anchor(std::string_view island_id,
                                               std::uint64_t key_hash);
void clear_session_anchors();

// ---- 共享任务级地图导航会话 ----

// 深度脱卡配置：拜访指定星空码或好友星球后返航本岛码头，自动走出码头、留足安全缓冲并朝海走至海岸线。
struct UnstuckConfig {
    bool enable_visit_unstuck = false;
    std::string visit_star_code;
    bool exit_dock_to_coast = true; // 拜访回家落地码头后自动出码头、留足缓冲并视觉朝海走至海岸线
    int max_attempts = 2;
    double cooldown_s = 90.0;
};

struct UnstuckState {
    int attempts = 0;
    double last_attempt_s = -1e9;
};

// 地图寻路检查点密度：控制长途行进中打开 M 地图校准位置的频率（精度足够高时可选 Low 减少开图）。
enum class MapCheckpointDensity {
    Low,
    Medium,
    High,
};

bool is_valid_map_checkpoint_density(std::string_view raw) noexcept;
MapCheckpointDensity parse_map_checkpoint_density(
    std::string_view raw,
    MapCheckpointDensity fallback = MapCheckpointDensity::Medium) noexcept;
std::string_view map_checkpoint_density_wire_name(MapCheckpointDensity d) noexcept;

struct NavSessionOptions {
    bool use_cached_map = true;
    std::string island_id;                 // 可选显式覆盖；空则开图指纹匹配
    bool allow_initial_map_open = true;
    float sigma_reprobe_thresh = 1.6f;
    int reprobe_every_n_events = 7;
    double min_reprobe_interval_s = 12.0;
    double long_leg_reprobe_tiles = 30.0;  // 跨岛长路线强制中途开图纠偏里程阈值（由检查点密度档位控制）
    MapCheckpointDensity checkpoint_density = MapCheckpointDensity::Medium;
    std::filesystem::path pi_root;         // 可选显式覆盖；空则走 resolve_pi_root(ctx)
    bool assume_min_zoom = true;           // 无障碍单指模式默认跳过 8s 手动捏合等待
    double manual_zoom_grace_s = 0.0;
    double match_ncc_thresh = 0.78;
    bool auto_jump_on_prompt = false;      // 碰到右下角真实跳跃图标时是否自动按跳（默认关闭，由各任务开关显式启用）
    bool lock_camera_360_steering = true;  // 多指+平面/BPP 缓存图默认启用锁镜头 360° 摇杆转向（零转镜漂移）
    bool zero_periodic_reprobe = false;    // true 时（Low 档自动启用）单次标定后仅由真实卡滞/跳失败/目标丢失触发开图
    UnstuckConfig unstuck{};
};

void apply_checkpoint_density(MapCheckpointDensity density, NavSessionOptions& opt) noexcept;

// 生命周期约束：try_attach 会缓存 ctx.clock 指针用于 <= 12 Hz 限频，ctx.clock 需长于本会话存活。
class NavSession {
public:
    NavSession() = default;
    bool auto_jump_on_prompt() const noexcept { return options_.auto_jump_on_prompt; }
    void set_auto_jump_on_prompt(bool enabled) noexcept { options_.auto_jump_on_prompt = enabled; }

    // 开关关闭、无缓存或开图无法匹配任何缓存岛屿时返回 false（active() == false）；
    // 开关关闭或无缓存时保证零次开图点击，完全回退旧逻辑。
    bool try_attach(TaskContext& ctx,
                    std::string_view task_tag,
                    const NavSessionOptions& opt = {});

    bool active() const noexcept { return active_; }
    bool has_map_anchor() const noexcept { return active_ && reprobe_has_anchor_; }
    bool camera_yaw_verified() const noexcept { return camera_yaw_verified_; }
    NavTaskProfile profile() const noexcept { return profile_; }
    const std::string& island_id() const noexcept { return island_id_; }
    const std::string& opaque_island_key() const noexcept { return opaque_island_key_; }
    const std::filesystem::path& island_dir() const noexcept { return island_dir_; }
    const std::string& task_tag() const noexcept { return task_tag_; }
    Pose2D pose() const noexcept { return pose_.pose(); }
    PoseEstimator2D& pose_estimator_mut() noexcept { return pose_; }
    StallDetector& stall_detector_mut() noexcept { return stall_; }
    UnstuckState& unstuck_state_mut() noexcept { return unstuck_state_; }
    const IslandMeta& meta() const noexcept { return meta_; }
    const CalibrationData& calibration() const noexcept { return calib_; }
    CalibrationData& calibration_mut() noexcept { return calib_; }
    // 若当前会话已完成有效转镜在线标定（yaw_calibrated==true），返回该灵敏度（deg / 720p px），供全域统一消费。
    std::optional<double> calibrated_deg_per_camera_px() const noexcept;
    // 返回当前会话生效的水平转镜灵敏度：在线标定 > 文件加载值 > 全域在线标定 > DPI 补偿默认值。
    double effective_deg_per_camera_px(int frame_height = 0) const noexcept;
    const WeightedTraversableGrid& grid() const noexcept { return grid_; }
    WeightedTraversableGrid& grid_mut() noexcept { return grid_; }
    // 只读地形分区侧车（terrain_zones.bin 或旧缓存内存热回退）；缺失或尺寸失配时返回 nullptr。
    bool has_terrain_zones() const noexcept {
        return !terrain_zones_.empty() &&
               terrain_zones_.width == grid_.width() &&
               terrain_zones_.height == grid_.height();
    }
    const TerrainZonesData* terrain_zones() const noexcept {
        return has_terrain_zones() ? &terrain_zones_ : nullptr;
    }
    void set_terrain_zones(TerrainZonesData zones) { terrain_zones_ = std::move(zones); }
    const UserMapOverrides& overrides() const noexcept { return overrides_; }
    UserMapOverrides& overrides_mut() noexcept { return overrides_; }
    std::int64_t override_revision() const noexcept { return override_rev_; }
    const std::vector<MapObject>& objects() const noexcept { return objects_; }
    int map_open_count() const noexcept { return map_open_count_; }
    int reprobe_count() const noexcept { return reprobe_count_; }
    int frame_counter() const noexcept { return frame_counter_; }
    double attach_ncc() const noexcept { return attach_ncc_; }
    int minimap_write_count() const noexcept;
    bool is_stalled() const noexcept { return stall_.is_stalled() || wall_slide_streak_ >= 2; }
    int count_active_zones_for(std::string_view task_tag = {}) const noexcept {
        return count_active_zones(effective_task_tag(task_tag));
    }

    // 热重载 user_overrides.json；revision 递增时重载 grid.bin 基座并重新应用 cell_overrides；返回是否发生更新。
    bool poll_overrides();

    // 更新 VO + PoseEstimator2D + StallDetector，轮询 overrides 并限频写入 minimap_state.json。
    Pose2D record_motion(const Image& prev_frame,
                         const Image& cur_frame,
                         const MotionCommand& cmd);

    // 原地转镜（无位移）时的朝向角增量记录。
    Pose2D record_yaw_delta(float delta_deg);

    // 结算多指持续按住左摇杆期间尚未入账的墙钟位移（如 step_along_path 外部 ONNX 推理或松杆前）；
    // release_after=true 时同步安全松开左摇杆并重置连续持杆计时起点。
    void flush_held_motion(TaskContext& ctx, VirtualJoystick& joy, bool release_after = false);

    // 按 ReprobePolicy 与 min_reprobe_interval_s 限频触发 M 图闭环纠偏；
    // 在满足有效直行位移条件时利用实测位移/单向拉镜通过 EMA 在线微调 v_walk / deg_per_camera_px 并持久化 calibration.json；
    // 仅发射不透明 @@PETIT:METRIC@@ 字段（零 PII），并刷新 minimap_state.json。
    // 返回 true 表示成功命中玩家箭头并完成硬闭环锚定。
    bool maybe_reprobe(TaskContext& ctx,
                       bool stalled,
                       bool target_missing,
                       bool force = false);

    // 判断当前是否已达「寻路检查点密度」对应的开图校准条件（不执行开图），供外部在开图前先结算持杆位移。
    bool is_reprobe_due(const TaskContext& ctx, bool include_long_leg = true) const noexcept;

    void notify_event_completed();

    // 同步当前任务总目标/已完成数与 TSP 规划序（供 publish_state 落盘给 Android 小地图与状态栏）。
    void set_progress_counts(int targets_total,
                             int targets_done,
                             std::vector<std::string> tsp_order = {});

    // 记录某跳跃格连续失败；累计 >= 2 次时调用 grid_.block_jump_cell_edges(gx, gy) 封锁 8 邻接边并返回 true。
    bool record_jump_fail_at_cell(int gx, int gy);
    void reset_jump_fail_at_cell(int gx, int gy);

    // 记录平地无跳跃按钮阻挡格；在锚定精度可信（sigma_xy <= 1.2）、非楼梯/桥梁/窄口 3x3 豁免区
    // 且累计 >=2 次确认阻挡时，仅持久化单格中心至 learned_obstacles.json 与 user_overrides.json。
    bool learn_flat_obstacle_cell(TaskContext& ctx, int gx, int gy);

    // 动态障碍叠加层接口（二次确认单格持久化 + 3x3 楼梯/桥梁/窄口保护 + 有向步进封禁 + 会话衰减）。
    const SessionObstacleOverlay* obstacle_overlay() const noexcept { return obstacle_overlay_.get(); }
    SessionObstacleOverlay* obstacle_overlay_mut() noexcept { return obstacle_overlay_.get(); }
    bool record_dynamic_obstacle_hit(TaskContext& ctx,
                                     int gx,
                                     int gy,
                                     int radius = 0,
                                     ObstacleBlockScope scope = ObstacleBlockScope::Session,
                                     std::string_view evidence_id = "runtime_collision",
                                     std::optional<double> soft_seconds = std::nullopt,
                                     std::int64_t ttl_ms = 600000);
    bool block_directed_step(int from_gx, int from_gy, int to_gx, int to_gy);
    void end_obstacle_sweep();
    void reset_obstacle_session(bool keep_persisted = true);

    // 写出 MinimapStateSnapshot（默认 <= 12 Hz，force=true 立即写出）；
    // 写入 pano_w / pano_h / pano_updated_at / phase / targets_total / targets_done；绝不含 PII。
    void publish_state(std::string_view status,
                       std::optional<TileCoord> goal = std::nullopt,
                       const std::vector<TileCoord>& path = {},
                       bool force = false,
                       std::string_view custom_target_id = {},
                       std::string_view phase_override = {});

    // 校验 (tx, ty) 处于可通行格内，且满足 task_tag 对应的 include_zones / exclude_zones（遵循 MapZone::matches_task 约定）。
    bool is_point_allowed(float tx, float ty, std::string_view task_tag = {}) const;
    bool has_zone_constraints(std::string_view task_tag = {}) const;

    // 查找距 (tx, ty) 最近且允许通行的 Walkable 岸边格（优先外海 WaterDeep，避免误选内陆小水潭）。
    std::optional<TileCoord> find_nearest_shore_tile(float tx,
                                                     float ty,
                                                     std::string_view task_tag = {}) const;

    // 查找距 (tx, ty) 最近的允许通行格（用于回归 include_zones 或脱离 exclude_zones）。
    std::optional<TileCoord> find_nearest_allowed_tile(float tx,
                                                       float ty,
                                                       std::string_view task_tag = {}) const;

    // 查找距 near 最近的建筑/地标可站立接近格（优先 objects.json，其次 grid.bin Building 格）。
    std::optional<TileCoord> find_nearest_building_approach_tile(TileCoord near) const;

    // 按 NavTaskProfile 生成巡逻路点：
    // - CoastalFishing / CoastalPickup / TongsCatch：外海沿岸 Walkable 环带（避内陆塘、悬崖与大码头 4 格安全围裙）；
    // - RiverFishing：内陆河/窄河岸边环带（优先木桥落点）；
    // - BugCatch / Woodcutting / 其他：平地蛇形安全巡逻网。
    std::vector<TileCoord> build_patrol_waypoints(std::string_view task_tag = {},
                                                  int stride_tiles = 6,
                                                  int max_points = 32) const;

    // 基于 SpotTour 有向闭环优化器（2-opt + 1..4 Or-opt + 首圈最优切入点旋转）规划多点巡航环线：
    // 自动遵循高程上下坡不对称、有向步进封禁与 4 格码头围裙加罚，并保持移动端连续向量转向特性。
    std::vector<TileCoord> build_optimized_patrol_tour(std::string_view task_tag = {},
                                                       int stride_tiles = 6,
                                                       int max_points = 32,
                                                       bool closed_cycle = true) const;

    // 大码头桥面中心线 Dijkstra 脱困与 4 格安全围裙接口（仅复用离线地图栅格，零新增缓存读取）。
    void set_dock_mask(std::vector<std::uint8_t> dock_mask);
    void set_beach_mask(std::vector<std::uint8_t> beach_mask);
    DockDepartureResult plan_dock_departure(std::optional<Point> start_override = std::nullopt) const;
    bool is_on_dock_area(std::optional<Point> cell_override = std::nullopt) const;
    bool is_in_dock_safety_apron(int gx, int gy) const;

    // 加权 A* 寻路；有区域约束且目标在允许区内时优先绕开禁区，无法绕开（如已漂移入禁区）时回退全图脱困。
    std::vector<TileCoord> plan_path_to(TileCoord goal, bool allow_cliff_jump = true) const;

    // 开局纯前探定真相机航向（仅在 active_ && !camera_yaw_verified_ && allow_initial_map_open 时执行一次）：
    // 纯前推 0.65s + 强制 M 图纠偏由真实位移反推真实 camera_yaw，彻底杜绝初始身体背向/侧向镜头导致 180° 走反。
    // allow_turn_retry=true 时若正前方受阻（位移 < 0.35 格）会自动右转 +90° 再前探一次。
    bool verify_camera_yaw_by_forward_probe(TaskContext& ctx,
                                            VirtualJoystick& joy,
                                            bool allow_turn_retry = true);

    // 复用 VirtualJoystick 沿 path 推进最多 max_steps 步：
    // - 多指模式下并发用 contact 1 自动相机偏航跟随（10°<|yaw_err|<=38° 边走边柔和追正，>38° 先转正镜头再近正前方前推）；
    // - keep_holding=true 且未到终点/未触发跳跃/未停止时，尾部不松开左摇杆以消除一顿一顿（调用方须配 RAII 释放守卫）；
    // - 到达终点（<= 0.85 tile）松杆并返回 true；步数耗尽、should_stop() 或卡阻边被封边返回 false。
    bool step_along_path(TaskContext& ctx,
                         VirtualJoystick& joy,
                         const Image& prev_frame,
                         Image& out_cur_frame,
                         const std::vector<TileCoord>& path,
                         int max_steps,
                         std::string_view status,
                         bool keep_holding = false,
                         double deadline_s = 0.0);

    // 三级自动寻路至海边：
    // 1) 实拍直判（ocean_ratio >= 0.14 即到位；远海地平线 >= 0.08 守卫直走 <= 2.2s）；
    // 2) 缓存岛图快路径（外海 flood-fill -> 最近可达平地岸格 -> A* + VO + 纠偏 + 2×跳败封边，见海早停）；
    // 3) 无缓存 M 图 360° 外海方位兜底（开图 RAII 关图 -> 玩家定位 -> 外海方位角 -> 分段守卫行进+侧绕脱困）。
    CoastNavResult navigate_to_coast(TaskContext& ctx,
                                     VirtualJoystick& joy,
                                     double timeout_s = 60.0,
                                     bool allow_uncached_map_fallback = true);

private:
    void reset_state();
    void reset_reprobe_calib_window(double anchor_x,
                                    double anchor_y,
                                    double anchor_yaw_deg,
                                    bool anchor_yaw_known,
                                    bool has_anchor) noexcept;
    std::string_view effective_task_tag(std::string_view task_tag) const noexcept;
    int count_active_zones(std::string_view task_tag) const noexcept;
    double current_time_s(const IClock* clock_override = nullptr) const noexcept;
    std::optional<TileCoord> find_center_walkable_tile() const;
    std::optional<TileCoord> find_nearest_shore_tile_filtered(
        float tx,
        float ty,
        std::string_view task_tag,
        const std::set<std::pair<int, int>>* excluded_shores) const;
    WeightedTraversableGrid build_planning_grid(bool allow_cliff_jump,
                                                bool mask_disallowed_zones) const;
    void init_obstacle_overlay();
    void sync_obstacle_overlay_to_grid();

    bool active_ = false;
    bool camera_yaw_verified_ = false;
    bool calib_loaded_from_file_ = false;
    int calib_frame_height_ = 0;
    NavTaskProfile profile_ = NavTaskProfile::AutoNavigate;
    std::string task_tag_;
    std::string island_id_;
    std::string opaque_island_key_;
    std::filesystem::path island_dir_;
    NavSessionOptions options_{};

    IslandMeta meta_{};
    Image pano_bgr_{};
    GridData base_grid_{};
    WeightedTraversableGrid grid_{};
    TerrainZonesData terrain_zones_{};
    std::unique_ptr<SessionObstacleOverlay> obstacle_overlay_;
    std::vector<std::uint8_t> dock_mask_;
    std::vector<std::uint8_t> beach_mask_;
    std::vector<MapObject> objects_{};
    UserMapOverrides overrides_{};
    std::int64_t override_rev_ = 0;
    CalibrationData calib_{};

    VisualOdometry2D vo_{};
    StallDetector stall_{5, 1.2, 0.15};
    PoseEstimator2D pose_{};
    ReprobePolicy reprobe_policy_{};
    std::optional<MinimapStateWriter> state_writer_;

    const IClock* clock_ = nullptr;
    double run_start_s_ = 0.0;
    double last_reprobe_s_ = -1e18;
    int map_open_count_ = 0;
    int reprobe_count_ = 0;
    int events_since_reprobe_ = 0;
    int events_total_ = 0;
    int targets_total_ = 0;
    int targets_done_override_ = -1;
    std::vector<std::string> tsp_order_;
    int consecutive_jump_fails_ = 0;
    std::map<std::pair<int, int>, int> jump_cell_fails_;
    std::map<std::pair<int, int>, int> learned_obstacle_hits_;
    double last_reprobe_hit_yaw_deg_ = 0.0;
    bool last_reprobe_hit_yaw_known_ = false;
    GridEdge flat_stall_edge_{};
    int flat_stall_steps_ = 0;
    int frame_counter_ = 0;
    double attach_ncc_ = 1.0;

    // 两次成功 M 图硬锚定间的运动学累计量，用于在线反推步行速度与拉镜灵敏度。
    bool reprobe_has_anchor_ = false;
    double reprobe_anchor_x_ = 0.0;
    double reprobe_anchor_y_ = 0.0;
    double reprobe_anchor_yaw_ = 0.0;
    bool reprobe_anchor_yaw_known_ = false;
    double reprobe_walk_s_ = 0.0;
    double reprobe_slow_walk_s_ = 0.0;
    double reprobe_sprint_s_ = 0.0;
    double reprobe_pred_dist_tiles_ = 0.0;
    double reprobe_pred_dx_tiles_ = 0.0;
    double reprobe_pred_dy_tiles_ = 0.0;
    double reprobe_cam_drag_dx_ = 0.0;
    double reprobe_cam_drag_abs_dx_ = 0.0;
    int wall_slide_streak_ = 0;
    bool prev_step_holding_ = false;
    double prev_move_rel_deg_ = 0.0;
    double last_body_yaw_deg_ = 0.0;
    bool has_last_body_yaw_ = false;
    bool reprobe_had_stall_ = false;
    double last_hold_motion_clock_s_ = -1.0;
    std::uint64_t frozen_turn_frame_hash_ = 0;

    UnstuckState unstuck_state_{};

    std::string last_status_ = "idle";
    std::optional<TileCoord> last_goal_;
    std::vector<TileCoord> last_path_;

    // 按 grid_.geometry_version() 惰性缓存大码头禁行与安全围裙平铺掩膜，彻底消除每次 plan_path_to 的 75 万格腐蚀与整图深拷贝。
    void ensure_dock_policy_cache() const;
    mutable std::uint64_t cached_dock_version_ = 0;
    mutable bool cached_dock_has_cells_ = false;
    mutable std::vector<std::uint8_t> cached_dock_forbidden_;
    mutable std::vector<float> cached_dock_apron_soft_;
};

// 统一独立自动寻路至海边入口（内部自动挂载 NavSession 并安装 RAII idle 守卫，无缓存时平滑走 M 图 360° 兜底）。
CoastNavResult navigate_to_coast_unified(TaskContext& ctx,
                                         const NavSessionOptions& opt,
                                         double timeout_s = 60.0,
                                         bool allow_uncached_map_fallback = true);

// ---- 巡逻/赶海任务共享导航辅助（去重 task_patrol.cpp 与 task_patrol_pickup.cpp） ----

struct NavIdleGuard {
    NavSession* session = nullptr;
    TaskContext* log_ctx = nullptr;
    ~NavIdleGuard() noexcept {
        if (session != nullptr && session->active()) {
            try {
                session->publish_state("idle", std::nullopt, {}, true);
            } catch (const std::exception& e) {
                if (log_ctx != nullptr) {
                    log_ctx->emit_log(std::string("[warn] NavIdleGuard 发布 idle 状态异常: ") + e.what());
                }
            } catch (...) {
                if (log_ctx != nullptr) {
                    log_ctx->emit_log("[warn] NavIdleGuard 发布 idle 状态未知异常");
                }
            }
        }
    }
};

double stick_angle_to_rel_deg(double stick_angle_rad) noexcept;
void record_cam_drag_yaw(NavSession& nav, double dx_720);
void record_kinematic_step(NavSession& nav, double stick_angle_rad, double mag, double dur_s);
bool try_nav_shore_recovery(TaskContext& ctx, VirtualJoystick& stick, NavSession& nav,
                            const Image& cur_frame, Image& out_frame,
                            std::string_view task_tag, bool stalled, bool target_missing,
                            bool out_of_zone_only, int& io_stall_attempts, bool& out_arrived);

namespace grid_detail {

inline constexpr int kGridDx8[8] = {1, -1, 0, 0, 1, 1, -1, -1};
inline constexpr int kGridDy8[8] = {0, 0, 1, -1, 1, -1, 1, -1};

// 检查栅格 (gx, gy) 的 8-邻域与 4-邻域是否命中 pred(nx, ny)，返回 {adj8, adj4}。
template <typename Pred>
inline std::pair<bool, bool> check_grid_neighbor_adj(const WeightedTraversableGrid& grid,
                                                     int gx,
                                                     int gy,
                                                     Pred&& pred) {
    bool adj8 = false;
    for (int d = 0; d < 8; ++d) {
        const int nx = gx + kGridDx8[d];
        const int ny = gy + kGridDy8[d];
        if (grid.in_bounds(nx, ny) && pred(nx, ny)) {
            if (d < 4) return {true, true};
            adj8 = true;
        }
    }
    return {adj8, false};
}

inline std::pair<bool, bool> check_grid_adj_kind(const WeightedTraversableGrid& grid,
                                                 int gx,
                                                 int gy,
                                                 GridCellKind target) {
    return check_grid_neighbor_adj(
        grid, gx, gy, [&](int nx, int ny) { return grid.cell_kind(nx, ny) == target; });
}

inline bool has_grid_neighbor_kind8(const WeightedTraversableGrid& grid,
                                    int gx,
                                    int gy,
                                    GridCellKind target) {
    return check_grid_adj_kind(grid, gx, gy, target).first;
}

} // namespace grid_detail

} // namespace nav
} // namespace petit
