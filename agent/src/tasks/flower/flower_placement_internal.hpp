#pragma once

#include <cmath>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/flower_placement.hpp"

namespace petit::flower_place_detail {

// 跨 TU 共享的 JSON 校验、布局快照构造与断点文件原子写入工具（定义于 flower_placement_inventory.cpp）。
bool is_strict_int(const JsonValue& v, int& out);
JsonValue build_layout_json(const JsonValue& params);
bool write_json_atomic(const std::filesystem::path& path, const JsonValue& val);

inline double point_dist(Point a, Point b) {
    return std::hypot(static_cast<double>(a.x - b.x), static_cast<double>(a.y - b.y));
}

// 具备外部链接的内部控制流异常，保证跨 TU 抛出与捕获使用同一 RTTI 类型。
class PlacementFailure : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
    ~PlacementFailure() noexcept override;
};

class PlacementStopped : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
    ~PlacementStopped() noexcept override;
};

// 自动摆阵与库存扫描执行器：按几何校准、翻页库存、主控编排拆分到三个 TU 实现。
class FlowerPlacementRunner {
public:
    FlowerPlacementRunner(TaskContext& ctx, const std::filesystem::path& data_dir);

    FlowerPlacementResult run(const JsonValue& params);

    // 仅供离线单测校验页签切换等待、重试逻辑、10 层确认与神经原型挂载（不暴露到公共头文件）。
    bool load_vision_from_resolver(const ResourceResolver& resolver, double sy = 1.0, double sx = 1.0);
    Image open_flowers_for_test(Image frame, bool do_reset_heading = false);
    void prepare_camera_for_test();
    [[nodiscard]] const FlowerVision& vision_for_test() const noexcept { return vision_; }

private:
    // --- 基础设备原语、菜单导航与主控编排（flower_placement_runner.cpp） ---
    void attach_neural_flower_vision(const ResourceResolver& resolver);
    void log(std::string_view msg) const;
    void check_stop(const char* msg = "已停止摆阵。") const;
    void sleep_s(double sec) const;
    Point to_phys(Point ref_pt) const;
    Image capture_norm();
    void click_pt(Point pt, double post_delay = 0.55);
    void swipe_pts(Point from, Point to, int duration_ms, int contact = 0, double post_delay = 0.36);
    void move_held(Point pt, double delay = 0.18);
    Image park();
    std::optional<FlowerGrid> detect_grid(const Image& frame, Point cursor) const;

    Point wait_camera_icon(std::string_view name, const char* err);
    void reset_heading();
    std::pair<std::string, Image> current_menu(std::span<const std::string_view> expected = {});
    std::pair<std::string, Image> collapse_raised_bar(Image frame);
    std::pair<std::string, Image> open_next_tab(const std::string& stage, Image frame);
    Image return_to_items(Image frame);
    Image open_flowers(Image frame, bool do_reset_heading = false);
    void check_bar(const Image& frame) const;
    void check_camera(const Image& frame) const;
    void confirm_level_ten(Point selector);
    void prepare_camera();

    void skip_target(const FlowerTarget& target);
    bool place_one(const FlowerTarget& target, Point pos, FlowerStack source);
    std::string format_progress() const;
    void run_impl(const JsonValue& params, FlowerPlacementResult& res);

    // --- 拖放交互、俯视粗网格定位与四角校准（flower_placement_geometry.cpp） ---
    std::pair<Image, Point> held_frame(Point cursor);
    FlowerGrid locate_grid();
    void confirm_cancel();
    bool drag_flower(const FlowerStack& source, const std::function<bool()>& preview);
    std::optional<FlowerTilePreview> preview_tile(Point pt, int extra_frames = 0);
    std::optional<Point> measure_covered_corner(Point pt);
    FlowerStack check_recall(const FlowerStack& source);
    std::vector<std::optional<Point>> find_site(int rows,
                                                int cols,
                                                const std::vector<bool>& obstacles,
                                                const std::set<std::string>& preferred_names);

    // --- 花卉栏翻页、库存扫描、就近寻卡与断点存档（flower_placement_inventory.cpp） ---
    Image wait_for_unhighlighted_cards(Image frame, bool recheck_immediately = true);
    static bool page_end(std::pair<int, int> progress, int direction);
    std::optional<Image> wait_for_page(const Image& frame,
                                       std::pair<int, int> initial_progress,
                                       int direction);
    std::optional<Image> turn_page(const Image& frame, int direction);
    std::vector<FlowerStack> page_stacks(const Image& frame);
    int search_direction(const Image& frame, const std::set<std::string>& wanted) const;
    // 遍历页面，visitor 返回 true 时提前停止。
    void visit_pages(Image frame,
                     const std::set<std::string>& wanted,
                     const std::function<bool(const Image&)>& visitor);
    std::map<std::string, int> read_inventory(Image frame, const std::map<std::string, int>* required);
    FlowerStack find_stack(const std::vector<std::pair<FlowerTarget, Point>>& pending, Image frame);
    void save_progress(const FlowerTarget* pending_target = nullptr);

    TaskContext& ctx_;
    std::filesystem::path data_dir_;
    FlowerVision vision_{1.0, 1.0};
    int placed_ = 0;
    int unreadable_ = 0;
    int layout_cols_ = 1;
    int pickup_side_ = kFlowerDragSide;
    int drag_top_ = kFlowerDragTop;
    int drag_bottom_ = kFlowerDragBottom;
    std::string last_confirmed_;
    std::string stage_;
    bool checkpoint_enabled_ = false;
    std::filesystem::path checkpoint_path_;
    JsonValue checkpoint_layout_;
    std::vector<int> confirmed_;
    std::vector<FlowerTarget> skipped_;
    std::optional<FlowerGrid> preview_grid_;
    std::optional<Point> occupied_;
    Point held_cursor_{640, 360};
    Image map_frame_;
    std::map<std::pair<std::string, bool>, double> stack_positions_;
};

} // namespace petit::flower_place_detail
