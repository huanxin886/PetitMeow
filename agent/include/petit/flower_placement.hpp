#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/flower_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/tasks.hpp"
#include "petit/types.hpp"

namespace petit {

inline constexpr int kFlowerMaxPlacementSide = 15;
inline constexpr int kFlowerMaxPreviewRetries = 2;
inline constexpr int kFlowerMaxTabRetries = 2;
inline constexpr int kFlowerMaxLevelConfirmAttempts = 6;
inline constexpr int kFlowerDragClearancePx = 100;
inline constexpr int kFlowerDragSide = 60;
inline constexpr int kFlowerDragTop = 50;
inline constexpr int kFlowerDragBottom = 670;
inline constexpr Point kFlowerScreenCenter{640, 360};
inline constexpr Point kFlowerMapCenter{640, 256};

struct FlowerTarget {
    std::string name;
    int col = 0;
    int row = 0;

    std::string label() const {
        return "第 " + std::to_string(row + 1) + " 行第 " + std::to_string(col + 1) + " 列";
    }

    bool operator==(const FlowerTarget& other) const {
        return name == other.name && col == other.col && row == other.row;
    }
};

struct FlowerTilePreview {
    Point center{};
    bool blocked = false;
};

struct FlowerPlacementResult {
    bool ok = false;
    int placed = 0;
    int skipped = 0;
    int scanned_species = 0;
    int scanned_total = 0;
    int unreadable_cards = 0;
    std::string last_confirmed;
    std::string stage;
    std::string message;
};

// 纯算法与几何校验函数（与上游 flower_placement.py 对齐，支持宿主单测直接覆盖）。
class FlowerInventoryEarlyStopTracker {
public:
    explicit FlowerInventoryEarlyStopTracker(const std::map<std::string, int>* required) noexcept
        : required_(required) {}

    // 吸收单页识别到的所有花卡并返回是否已满足全部 required 株数（且无未读清同花色半边堆叠）。
    bool observe_page(const std::vector<FlowerStack>& page_cards);

private:
    const std::map<std::string, int>* required_ = nullptr;
    std::map<std::pair<std::string, bool>, int> seen_;
    std::set<std::pair<std::string, bool>> uncertain_;
};

Result<std::map<std::string, int>> flower_inventory_counts(
    const std::vector<FlowerStack>& stacks,
    const std::map<std::string, int>* required = nullptr);

Result<std::vector<FlowerTarget>> parse_flower_targets(
    const JsonValue& params,
    const std::vector<std::string>& valid_names);

int flower_drag_margin(int client_height);
int flower_pickup_side_margin(int client_width);
int flower_drag_top_limit(int client_height, bool fullscreen_profile = false);

Point flower_drag_point(Point pt,
                        int drag_top = kFlowerDragTop,
                        int drag_bottom = kFlowerDragBottom);

bool flower_same_tile(Point center, Point pt, const FlowerGrid& grid);
bool flower_reachable(Point center, Point pointer, const FlowerGrid& grid);
bool flower_can_preview(Point pt,
                        const FlowerGrid& grid,
                        int drag_top = kFlowerDragTop,
                        int drag_bottom = kFlowerDragBottom);
bool flower_clear_of_controls(Point pt, double pitch);

std::vector<Point> flower_layout_points(const FlowerGrid& grid,
                                        int rows,
                                        int cols,
                                        int drag_top = kFlowerDragTop,
                                        int drag_bottom = kFlowerDragBottom);

std::vector<int> flower_corner_indices(int rows, int cols);

std::vector<Point> flower_align_to_corners(const std::vector<Point>& points,
                                           int rows,
                                           int cols,
                                           const std::map<int, Point>& measured);

// 进度断点读写与恢复校验（独立导出以便单测验证 resume/restart/pending 冲突）。
Result<std::vector<FlowerTarget>> flower_prepare_resume_checkpoint(
    const std::filesystem::path& checkpoint_path,
    const JsonValue& params,
    const std::vector<FlowerTarget>& targets,
    std::vector<int>& out_confirmed);

// 执行自动花朵摆阵或库存扫描（对应 pipeline action `maapetit.flower_placement`）。
FlowerPlacementResult run_flower_placement(TaskContext& ctx,
                                           std::string_view params_json,
                                           const std::filesystem::path& data_dir_override = {});

} // namespace petit
