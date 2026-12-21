#pragma once

#include <cmath>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/tasks.hpp"

namespace petit::nav {

// 对齐上游 #584 / #568：1280x720 林区地图拼接图幅与选树巡收常量。
inline constexpr int kOrchardNormW = 1280;
inline constexpr int kOrchardNormH = 720;
inline constexpr int kOrchardOx = 1024;
inline constexpr int kOrchardOy = 800;
inline constexpr int kOrchardAtlasW = kOrchardNormW + 2 * kOrchardOx; // 3328
inline constexpr int kOrchardAtlasH = kOrchardNormH + 2 * kOrchardOy; // 2320
inline constexpr int kOrchardStep = 6;
inline constexpr double kOrchardTreeFootDy = 15.0;
inline constexpr double kOrchardDefaultSpacing = 40.0;
inline constexpr double kOrchardMinTreeDist = 16.0;
inline constexpr std::size_t kOrchardMaxTrees = 64;
inline constexpr std::size_t kOrchardMaxBlocked = 100;
inline constexpr std::size_t kOrchardMaxCodeLen = 3000;
inline constexpr int kOrchardHeadingNorth = 1;
inline constexpr int kOrchardHeadingSouth = -1;
inline constexpr double kOrchardLedgerMatchRadius = 12.0;
inline constexpr double kOrchardReceiptSettleS = 4.25;
inline constexpr int kOrchardReceiptBlankFrames = 3;
inline constexpr double kOrchardPageLeftNccThreshold = 0.52;

struct OrchardPoint {
    double x = 0.0;
    double y = 0.0;

    OrchardPoint tree_foot() const noexcept { return {x, y + kOrchardTreeFootDy}; }
    double dist(const OrchardPoint& other) const noexcept {
        return std::hypot(x - other.x, y - other.y);
    }
};

struct OrchardTree {
    int index = 0;
    OrchardPoint center{};
    int side = 1; // +1 或 -1

    OrchardPoint foot() const noexcept { return center.tree_foot(); }
    OrchardPoint stand(double spacing = kOrchardDefaultSpacing) const noexcept {
        return {center.x - static_cast<double>(side) * spacing * 0.30, foot().y};
    }
};

struct OrchardSelection {
    std::string version; // 12 位小写十六进制版本指纹
    std::vector<OrchardPoint> trees;
    std::vector<OrchardPoint> blocked;

    // 校验并解析 `<12hex>|<x1,y1;...>|<bx1,by1;...>`；空串或格式错误返回 std::nullopt。
    static std::optional<OrchardSelection> parse(std::string_view code, std::string* error_out = nullptr);
    std::string encode() const;
    static std::string compute_version(const ImageView& atlas_bgr);

    // PR #1128：读写候选树位 candidates.json，提取未选中的障碍树干（校验版本与邻近冲突）。
    static bool save_candidates(const std::filesystem::path& folder,
                                std::string_view version_hex,
                                const std::vector<OrchardPoint>& candidate_points);
    std::optional<std::vector<OrchardPoint>> load_obstacles(const std::filesystem::path& folder,
                                                            std::string* error_out = nullptr) const;
};

struct OrchardStopPlan {
    bool reachable = false;
    OrchardPoint goal{};
    std::vector<OrchardPoint> path;
    double cost = 0.0;
};

class OrchardTerrain {
public:
    int step = kOrchardStep;
    int grid_w = 0;
    int grid_h = 0;
    std::vector<std::uint8_t> floor_mask;         // 扣除禁行圆(r=4)后的可走地面
    std::vector<std::uint8_t> grid_mask;          // 再扣除树根圆(r=1)后的寻路网格
    std::vector<std::uint8_t> visible_mask;       // 降采样后的可见地面掩码
    std::vector<std::uint8_t> isolated_tint_mask; // 暗影弱蓝单元格（仅回退 last_stand 允许）

    bool build_from_atlas(const ImageView& atlas_bgr,
                          const OrchardSelection& selection,
                          std::string* error_out = nullptr,
                          const std::vector<OrchardPoint>& unselected_obstacles = {});

    bool in_grid(int gx, int gy) const noexcept {
        return gx >= 0 && gy >= 0 && gx < grid_w && gy < grid_h;
    }
    std::size_t cell_index(int gx, int gy) const noexcept {
        return static_cast<std::size_t>(gy) * static_cast<std::size_t>(grid_w) +
               static_cast<std::size_t>(gx);
    }

    std::pair<int, int> to_grid(const OrchardPoint& p) const noexcept;
    OrchardPoint to_world(int gx, int gy) const noexcept;

    bool is_floor(int gx, int gy) const noexcept;
    bool is_walkable_cell(int gx, int gy, bool allow_isolated = false) const noexcept;
    bool is_walkable(const OrchardPoint& p, bool allow_isolated = false) const noexcept;
    bool clear_segment(const OrchardPoint& a,
                       const OrchardPoint& b,
                       bool allow_isolated = false) const noexcept;

    static bool clear_of_neighbours(const OrchardPoint& p,
                                    const OrchardTree& target,
                                    const std::vector<OrchardTree>& all_trees) noexcept;
    static bool aligned_to_tree(const OrchardPoint& p,
                                const OrchardTree& target,
                                double spacing,
                                const std::vector<OrchardTree>& all_trees) noexcept;

    OrchardStopPlan next_stop(const OrchardPoint& start,
                              const OrchardTree& target,
                              const std::vector<OrchardTree>& all_trees,
                              double spacing = kOrchardDefaultSpacing,
                              bool allow_isolated = false) const;
};

struct OrchardMotionSample {
    double cmd_dx = 0.0;
    double cmd_dy = 0.0;
    double meas_dx = 0.0;
    double meas_dy = 0.0;
};

class OrchardMotionHistory {
public:
    static constexpr std::size_t kMaxSamples = 6;

    void record(double cmd_dx, double cmd_dy, double meas_dx, double meas_dy);
    void clear() noexcept { samples_.clear(); }
    std::size_t size() const noexcept { return samples_.size(); }

    double yaw_offset_rad() const noexcept;
    double gain_x() const noexcept;
    double gain_y() const noexcept;
    bool straight_walk() const noexcept { return std::abs(yaw_offset_rad()) <= 0.08; }
    OrchardPoint compensate(double target_dx, double target_dy) const noexcept;

private:
    std::deque<OrchardMotionSample> samples_;
};

struct OrchardStepDirective {
    enum class Kind {
        Approach,
        Realign,
        Brake,
        Depart,
        Detour,
        FrontPickup,
        Arrived,
        Blocked,
    };

    Kind kind = Kind::Blocked;
    OrchardPoint delta{}; // 经 MotionHistory 补偿后的图幅位移向量
    int facing_steps = 0; // 小幅朝向微调步数
};

struct OrchardLaneStep {
    int target_index = -1;
    OrchardPoint goal{};
    int direction = 0; // +1 north (-y), -1 south (+y)
    int duration_ms = 0;
};

class OrchardRoute {
public:
    std::vector<OrchardTree> trees;
    std::vector<OrchardTree> obstacle_trees; // PR #1128：未选中候选树干，仅参与避障，不计入砍伐目标
    double spacing = kOrchardDefaultSpacing;
    int heading = kOrchardHeadingNorth; // +1 north, -1 south
    OrchardMotionHistory motion;

    static OrchardRoute from_selection(const OrchardSelection& sel,
                                       int heading_dir = kOrchardHeadingNorth,
                                       const std::vector<OrchardPoint>& unselected_obstacles = {});
    static double estimate_spacing(const std::vector<OrchardPoint>& pts);

    // 合并已选树与未选障碍树（供邻树避障与对齐判断使用）。
    std::vector<OrchardTree> all_trees_with_obstacles() const;

    bool near_target(const OrchardPoint& pos, const OrchardTree& target) const noexcept;
    bool correctable(const OrchardPoint& pos,
                     const OrchardTree& target,
                     const OrchardTerrain& terrain) const noexcept;
    // PR #1131：校验短步实测落点是否同向有效推进且余下路径畅通。
    bool correctable_landing(const OrchardPoint& start,
                             const OrchardPoint& goal,
                             const OrchardPoint& landed,
                             const OrchardTerrain& terrain) const noexcept;

    std::optional<int> select_successor(int current_idx,
                                        const std::vector<bool>& done,
                                        const OrchardTerrain& terrain) const;

    // PR #957：同列快速走位规划（仅限确认木材到账、同列规则间距、直行无偏航且通道无阻挡；单段上限 1100ms）。
    std::optional<OrchardLaneStep> plan_fast_lane_step(int current_idx,
                                                       int next_idx,
                                                       const OrchardPoint& at,
                                                       const OrchardTerrain& terrain,
                                                       bool wood_received) const;

    OrchardStepDirective plan_step(const OrchardPoint& pos,
                                   const OrchardTree& target,
                                   const OrchardTerrain& terrain,
                                   bool stalled = false,
                                   const std::optional<OrchardPoint>& last_stand = std::nullopt) const;
    OrchardStepDirective plan_front_pickup(const OrchardPoint& pos,
                                           const OrchardTree& target) const noexcept;
};

// 8 种标准木材名（源自上游 resource/data/material_prices.json WOOD_IDS）。
const std::vector<std::string>& orchard_wood_names();
bool is_orchard_wood_name(std::string_view text);

struct OrchardWoodRow {
    std::string name;
    int count = 1;
    bool operator==(const OrchardWoodRow& o) const noexcept {
        return name == o.name && count == o.count;
    }
    bool operator<(const OrchardWoodRow& o) const noexcept {
        return std::tie(name, count) < std::tie(o.name, o.count);
    }
};

// 从左侧获得 Toast OCR 命中中提取木材行（自动过滤联机好友副行）。
std::vector<OrchardWoodRow> parse_wood_toast_rows(const std::vector<OcrHit>& hits, double scale = 1.0);

// 2 帧稳定增量 + 翻页检测（NCC < 0.52）+ 4.25s/3 空帧结算的木材到账追踪器。
class OrchardReceipts {
public:
    void reset();
    // 传入当前帧木材行与可选的 Toast ROI 灰度/BGR 切片，返回本帧新入账木材增量。
    std::vector<OrchardWoodRow> observe(const std::vector<OrchardWoodRow>& rows,
                                        const ImageView& toast_roi = {});
    bool settled(double elapsed_s) const noexcept;
    int total_credited() const noexcept;
    const std::map<std::string, int>& credited_by_wood() const noexcept { return credited_by_wood_; }
    bool has_anchor() const noexcept { return !anchor_gray_.empty(); }
    int blank_frames() const noexcept { return blank_frames_; }

    static double normalized_cross_correlation(const std::vector<std::uint8_t>& a,
                                               const std::vector<std::uint8_t>& b) noexcept;

private:
    static std::vector<std::uint8_t> to_small_gray(const ImageView& roi);

    std::vector<OrchardWoodRow> previous_rows_;
    std::map<OrchardWoodRow, int> credited_rows_;
    std::map<std::string, int> credited_by_wood_;
    std::vector<std::uint8_t> anchor_gray_;
    int blank_frames_ = 0;
};

struct OrchardAttempt {
    int reserved = 3;
    std::vector<int> levels; // 每次挥斧前后的树生命/可砍档位
    int direct_wood = 0;
    int recovered_wood = 0;

    bool hit() const noexcept;
    bool confirmed() const noexcept;
    int total_wood() const noexcept { return direct_wood + recovered_wood; }
    std::string status() const; // "unconfirmed" | "no_receipt" | "partial" | "verified"
};

struct OrchardHarvestSummary {
    int verified = 0;
    int partial = 0;
    int no_receipt = 0;
    int unconfirmed = 0;
    int total_wood = 0;
    std::map<std::string, int> wood_by_species;
};

class OrchardHarvestLog {
public:
    void record(int tree_index, const OrchardAttempt& attempt, const std::map<std::string, int>& wood_delta);
    OrchardHarvestSummary summary() const;
    std::size_t count() const noexcept { return records_.size(); }

private:
    struct Entry {
        int tree_index = 0;
        std::string status;
        int wood = 0;
    };
    std::vector<Entry> records_;
    std::map<std::string, int> wood_by_species_;
};

struct OrchardReturnEntry {
    std::string token;
    int side = 0; // 0 = checked
};

struct OrchardResultEntry {
    std::string token;
    std::string status;
    int wood = 0;
};

// 每日按账号哈希隔离的选树账本（零 PII：仅接收 AccountUidReader 哈希 `acct_<16hex>` 或 "default"）。
class OrchardLedger {
public:
    std::string day_key;
    std::string account_hash = "default";
    std::map<std::string, int> trees; // key "x,y" -> reserved 1..3
    std::map<std::string, OrchardReturnEntry> returns;
    std::map<std::string, OrchardResultEntry> results;

    static std::string make_tree_key(const OrchardPoint& p);
    static std::optional<OrchardPoint> parse_tree_key(std::string_view key);
    static std::string sanitize_account_hash(std::string_view raw_hash);
    static std::filesystem::path ledger_file_path(const std::filesystem::path& dir,
                                                  std::string_view account_hash);

    std::optional<std::string> find_matching_key(const OrchardPoint& p,
                                                 double radius = kOrchardLedgerMatchRadius) const;

    int reserve_tree(const OrchardPoint& p, int default_hits = 3);
    void set_return(const OrchardPoint& p, std::string_view token, int side);
    void mark_return_checked(const OrchardPoint& p);
    void record_result(const OrchardPoint& p,
                       std::string_view token,
                       std::string_view status,
                       int wood,
                       int hits_consumed);

    bool load_from_file(const std::filesystem::path& path, std::string_view expected_day_key);
    bool save_to_file(const std::filesystem::path& path) const;
};

// 林区视野与镜头辅助（纯 C++20，零 OpenCV 依赖）。
double orchard_visible_score(const ImageView& frame_bgr);

// PR #1131：检测地图右上角是否被浅色大幅通知横幅遮挡（1280x720 规范坐标）。
bool orchard_map_notice_visible(const ImageView& frame_bgr);

// PR #1131：检测最近落点序列是否出现周期为 2 或 3 的重复折返循环。
bool orchard_repeats_path(const std::vector<OrchardPoint>& landings) noexcept;

// PR #860：低光色度检查 3x3 中心是否为橙色玩家箭头内部（排除白箭头棕色轮廓）。
bool orchard_has_orange_center(const ImageView& frame_bgr, int cx, int cy) noexcept;

// PR #860：1x15 横向顶帽 + 低光字色提取带暗描边的名牌字带（浅色广场分离名牌与地面）。
std::vector<Rect> orchard_outlined_nameplates(const ImageView& frame_bgr);

struct OrchardSceneDelta {
    double dx = 0.0;
    double dy = 0.0;
    bool valid = false;
    bool unchanged = false;
    bool restored = false;
    double pitch_response = 0.0;
};

class OrchardSceneTrack {
public:
    void reset(const ImageView& ref_bgr);
    OrchardSceneDelta update(const ImageView& cur_bgr);

private:
    static std::vector<std::uint8_t> downsample_gray(const ImageView& bgr, int& out_w, int& out_h);

    int w_ = 0;
    int h_ = 0;
    std::vector<std::uint8_t> ref_gray_;
    std::vector<std::uint8_t> prev_gray_;
};

// 主入口：林区地图选树巡收（route_style == "orchard_select"）。
bool run_woodcut_orchard_route(TaskContext& ctx, const AutoWoodcuttingConfig& cfg);

} // namespace petit::nav
