#pragma once

#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/nav/nav_types.hpp"
#include "petit/types.hpp"

namespace petit::nav {

// 动态障碍作用域：Session 在整场导航会话内存活并参与二次确认落盘；
// Sweep 仅在单轮巡航/扫描内生效，end_sweep() 时清空且绝不落盘。
enum class ObstacleBlockScope : std::uint8_t {
    Session = 0,
    Sweep = 1,
};

// 单次动态碰撞/光流受阻观察记录（参考 SessionObstacleOverlay.cs Contact 契约）。
struct ObstacleContact {
    int hit_gx = 0;
    int hit_gy = 0;
    int radius = 0; // 仅允许 0（单格）或 1（内存中 3x3 临时观察，落盘时仍仅存单格中心）
    ObstacleBlockScope scope = ObstacleBlockScope::Session;
    std::int64_t expires_at_ms = std::numeric_limits<std::int64_t>::max();
    std::string evidence_id;
    // 若有值，表示软绕行惩罚代价（>0 且有限），且必须仅用于 Sweep 作用域，绝不持久化。
    std::optional<double> soft_seconds;
};

// 动态障碍不可变快照（供路径规划与大码头脱困只读消费）。
struct ObstacleSnapshot {
    std::string island_id;
    std::int64_t map_revision = 0;
    std::int64_t version = 0;
    std::set<std::pair<int, int>> blocked_cells;
    std::map<std::pair<int, int>, double> soft_seconds;
    std::set<DirectedGridStep> blocked_steps;

    bool is_blocked(int gx, int gy) const noexcept {
        return blocked_cells.find({gx, gy}) != blocked_cells.end();
    }

    double soft_penalty(int gx, int gy) const noexcept {
        const auto it = soft_seconds.find({gx, gy});
        return (it != soft_seconds.end() && std::isfinite(it->second) && it->second > 0.0)
                   ? it->second
                   : 0.0;
    }

    bool is_step_blocked(int from_gx, int from_gy, int to_gx, int to_gy) const noexcept {
        return blocked_steps.find(DirectedGridStep{from_gx, from_gy, to_gx, to_gy}) !=
               blocked_steps.end();
    }
};

struct SessionObstacleOverlayConfig {
    std::string island_id;
    std::int64_t map_revision = 0;
    std::filesystem::path persistence_path; // 空路径表示纯内存模式
    int confirmation_count = 2;             // 持久化所需的同一中心格最少硬碰撞确认次数（默认 >=2）
    std::vector<Point> retreat_cells;       // 额外显式豁免格（如起点/撤离格）
    std::vector<Point> stair_endpoints;     // 额外显式楼梯/坡道端点（自动扩展 3x3 豁免区）
    bool protect_bridge_entrances = true;   // 自动保护桥梁本体及桥头出入口 3x3
    bool protect_elevation_stairs = true;   // 自动保护台阶/高程阶跃与跳跃口 3x3
    bool protect_narrow_channels = true;    // 自动保护 1 格窄通道两端出入口 3x3
};

// 提取离线栅格上必须受 3x3 豁免保护的格集合：
// - 楼梯/高程阶跃/Cliff1/NarrowRiver 两端 3x3；
// - 木桥本体及桥头出入口 3x3；
// - 1 格宽窄通道两端出入口 3x3；
// - 调用方显式传入的 stair_endpoints (3x3) 与 retreat_cells（单格）。
std::set<std::pair<int, int>> compute_protected_obstacle_cells(
    const GridData& grid,
    const SessionObstacleOverlayConfig& cfg = {});

// 会话级动态障碍叠加层（线程安全，严格遵循二次确认单格中心落盘与 3x3 豁免保护）：
// 1) 单次碰撞/光流误检仅在内存会话生效（即使 radius=1），绝不首次落盘，防止强光沙滩误判封成 3x3 死墙；
// 2) 仅当同一中心格 (hit_gx, hit_gy) 在 Session 作用域硬阻挡累计确认 >= confirmation_count 次，
//    且不在 3x3 受保护豁免区内，才仅持久化该单格中心；
// 3) 支持有向步进封禁（(from -> to) 不封反向）、TTL 过期衰减、Sweep 清空与会话重置。
class SessionObstacleOverlay {
public:
    static constexpr std::string_view kPersistedEvidenceId = "persisted-obstacle";

    SessionObstacleOverlay() = default;
    SessionObstacleOverlay(GridData grid, SessionObstacleOverlayConfig config = {});

    // 记录一次动态碰撞/阻挡观察；参数非法时返回 failure，合法时返回最新快照。
    Result<ObstacleSnapshot> record(const ObstacleContact& hit,
                                    const std::set<std::pair<int, int>>& confirmed_free,
                                    std::int64_t now_ms);

    // 有向封禁单条相邻步进边（from -> to），并同步持久化（若配置了落盘路径）。
    Result<bool> block_directed_step(const DirectedGridStep& step);

    // 解除单条有向步进封禁（会话态恢复/重测）。
    bool unblock_directed_step(const DirectedGridStep& step);

    // 生成当前时刻有效快照（内部自动清理已过期条目）。
    ObstacleSnapshot snapshot(std::int64_t now_ms);

    // 仅清理已过期条目（可用于周期性衰减），返回被移除条目数。
    int decay_expired(std::int64_t now_ms);

    // 结束当前巡航扫描段：移除所有 Sweep 作用域的临时障碍。
    void end_sweep();

    // 重置会话动态观察：keep_persisted=true 时保留已落盘的单格障碍与有向步进封禁；
    // keep_persisted=false 时彻底清空内存状态（不删除磁盘文件）。
    void reset_session(bool keep_persisted = true);

    bool is_protected(int gx, int gy) const noexcept;
    std::size_t protected_cell_count() const noexcept;
    int confirmation_count() const noexcept { return confirmation_count_; }
    std::int64_t version() const noexcept;
    // 查询某中心格当前在会话中尚未过期的硬确认次数（测试与诊断用）。
    int session_hit_count(int gx, int gy, std::int64_t now_ms);

private:
    struct Entry {
        ObstacleContact contact;
        std::vector<Point> cells;
    };

    int expire_locked(std::int64_t now_ms);
    ObstacleSnapshot snapshot_locked(std::int64_t now_ms);
    void load_persisted_locked();
    void save_persisted_locked();

    GridData grid_{};
    SessionObstacleOverlayConfig config_{};
    int confirmation_count_ = 2;
    std::set<std::pair<int, int>> protected_cells_;
    mutable std::mutex mu_;
    std::vector<Entry> entries_;
    std::set<DirectedGridStep> blocked_steps_;
    std::set<DirectedGridStep> unblocked_steps_;
    std::int64_t version_ = 0;
};

} // namespace petit::nav
