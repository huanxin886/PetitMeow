#include "flower_placement_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace petit {

namespace {

// 拖起花卡期间的 RAII 触控守卫：发生异常或中断时优先拉回安全点再抬指，防止花株意外落位。
struct ScopedTouchRelease {
    TouchGuard* guard = nullptr;
    int contact = 0;
    bool active = false;
    Point safe_release_phys{};
    bool has_safe_release = false;

    ~ScopedTouchRelease() noexcept {
        if (active && guard != nullptr) {
            try {
                if (has_safe_release) {
                    (void)guard->move(contact, safe_release_phys.x, safe_release_phys.y);
                }
                (void)guard->up(contact);
            } catch (...) {
                // 析构兜底释放必须保持 noexcept，避免栈展开期间二次异常触发 terminate。
            }
        }
    }
};

} // namespace

int flower_drag_margin(int client_height) {
    const int h = (client_height > 0) ? client_height : 1080;
    return std::max(kFlowerDragTop,
                    static_cast<int>(std::ceil(static_cast<double>(kFlowerDragClearancePx) * 720.0 /
                                               static_cast<double>(h))));
}

int flower_pickup_side_margin(int client_width) {
    const int w = (client_width > 0) ? client_width : 1280;
    return std::max(kFlowerDragSide,
                    static_cast<int>(std::ceil(static_cast<double>(kFlowerDragClearancePx) * 1280.0 /
                                               static_cast<double>(w))));
}

int flower_drag_top_limit(int client_height, bool fullscreen_profile) {
    const int top = fullscreen_profile ? kFlowerHeaderBottom : kFlowerDragTop;
    return std::max(top, flower_drag_margin(client_height));
}

Point flower_drag_point(Point pt, int drag_top, int drag_bottom) {
    int x = pt.x;
    int y = std::max(drag_top, std::min(drag_bottom, pt.y));
    if (flower_over_load_meter(Point{x, y - 1})) {
        if (kFlowerHeaderBottom + 1 - y <= x - 895) {
            y = kFlowerHeaderBottom + 1;
        } else {
            x = 895;
        }
    } else if (y < kFlowerHeaderBottom && x >= 240 && x < 248) {
        x = 248;
    }
    x = std::max(kFlowerDragSide, std::min(1280 - kFlowerDragSide, x));
    return Point{x, y};
}

bool flower_same_tile(Point center, Point pt, const FlowerGrid& grid) {
    return std::abs(static_cast<double>(center.x - pt.x)) <= 0.38 * grid.right.first &&
           std::abs(static_cast<double>(center.y - pt.y)) <= 0.38 * grid.down.second;
}

bool flower_reachable(Point center, Point pointer, const FlowerGrid& grid) {
    const bool name = pointer.x < 245 && pointer.y < kFlowerHeaderBottom;
    const bool shortcuts = pointer.x < 120 && pointer.y < 130;
    if (name || shortcuts || flower_over_load_meter(pointer)) {
        return false;
    }
    return flower_same_tile(center, pointer, grid);
}

bool flower_can_preview(Point pt, const FlowerGrid& grid, int drag_top, int drag_bottom) {
    const Point cursor = flower_drag_point(pt, drag_top, drag_bottom);
    if (drag_top == kFlowerDragTop && cursor.y == drag_top && pt.y < drag_top &&
        static_cast<double>(drag_top - pt.y) <= 0.44 * grid.down.second) {
        return flower_reachable(Point{pt.x, drag_top}, cursor, grid);
    }
    return flower_reachable(pt, cursor, grid);
}

bool flower_clear_of_controls(Point pt, double pitch) {
    const int top = (pt.x >= 390 && pt.x <= 875)
                        ? std::max(24, static_cast<int>(std::lround(pitch * 0.45)))
                        : 110;
    return pt.x >= 45 && pt.x <= 1160 && pt.y >= top && pt.y <= 488;
}

std::vector<Point> flower_layout_points(const FlowerGrid& grid,
                                        int rows,
                                        int cols,
                                        int drag_top,
                                        int drag_bottom) {
    const double pitch = grid.pitch();
    const double min_step = std::min(pitch, grid.down.second);
    if (min_step <= 1.0 || rows < 1 || cols < 1) return {};
    const int radius = static_cast<int>(std::ceil(1280.0 / min_step));
    const int margin = static_cast<int>(std::lround(grid.down.second * 0.5));

    std::map<std::pair<int, int>, Point> visible;
    for (int row = -radius; row <= radius; ++row) {
        for (int col = -radius; col <= radius; ++col) {
            const Point p = grid.point(col, row);
            if (!flower_can_preview(p, grid, drag_top, drag_bottom)) continue;
            if (p.y >= margin && p.y < 720 - margin) {
                visible[{col, row}] = p;
            }
        }
    }
    if (static_cast<std::size_t>(rows) * static_cast<std::size_t>(cols) > visible.size()) {
        return {};
    }

    std::vector<std::pair<int, int>> origins;
    origins.reserve(visible.size());
    for (const auto& [k, _] : visible) {
        origins.push_back(k);
    }
    auto dist_to_center = [&](const std::pair<int, int>& origin) {
        const Point tl = visible.at(origin);
        const Point br = grid.point(origin.first + cols - 1, origin.second + rows - 1);
        const double mx = 0.5 * static_cast<double>(tl.x + br.x);
        const double my = 0.5 * static_cast<double>(tl.y + br.y);
        return std::hypot(mx - static_cast<double>(kFlowerScreenCenter.x),
                          my - static_cast<double>(kFlowerScreenCenter.y));
    };
    std::stable_sort(origins.begin(), origins.end(),
                     [&](const auto& a, const auto& b) { return dist_to_center(a) < dist_to_center(b); });

    std::vector<Point> fallback;
    for (const auto& [left, top] : origins) {
        if (visible.find({left + cols - 1, top + rows - 1}) == visible.end()) continue;
        std::vector<Point> pts;
        pts.reserve(static_cast<std::size_t>(rows) * static_cast<std::size_t>(cols));
        bool all_vis = true;
        bool any_meter = false;
        for (int r = 0; r < rows && all_vis; ++r) {
            for (int c = 0; c < cols; ++c) {
                auto it = visible.find({left + c, top + r});
                if (it == visible.end()) {
                    all_vis = false;
                    break;
                }
                if (flower_over_load_meter(it->second)) any_meter = true;
                pts.push_back(it->second);
            }
        }
        if (!all_vis) continue;
        if (drag_top >= kFlowerHeaderBottom || !any_meter) {
            return pts;
        }
        if (fallback.empty()) {
            fallback = std::move(pts);
        }
    }
    return fallback;
}

std::vector<int> flower_corner_indices(int rows, int cols) {
    const int raw[4] = {0, cols - 1, rows * cols - 1, (rows - 1) * cols};
    std::vector<int> out;
    for (int idx : raw) {
        if (idx >= 0 && std::find(out.begin(), out.end(), idx) == out.end()) {
            out.push_back(idx);
        }
    }
    return out;
}

std::vector<Point> flower_align_to_corners(const std::vector<Point>& points,
                                           int rows,
                                           int cols,
                                           const std::map<int, Point>& measured) {
    if (points.size() != static_cast<std::size_t>(rows) * static_cast<std::size_t>(cols) ||
        rows < 1 || cols < 1) {
        return points;
    }
    auto offset = [&](int idx) -> std::pair<double, double> {
        const Point orig = points[static_cast<std::size_t>(idx)];
        auto it = measured.find(idx);
        if (it == measured.end()) return {0.0, 0.0};
        return {static_cast<double>(it->second.x - orig.x),
                static_cast<double>(it->second.y - orig.y)};
    };
    auto blend = [](std::pair<double, double> a, std::pair<double, double> b, double t) {
        return std::make_pair(a.first + (b.first - a.first) * t,
                              a.second + (b.second - a.second) * t);
    };

    const auto tl = offset(0);
    const auto tr = offset(cols - 1);
    const auto bl = offset((rows - 1) * cols);
    const auto br = offset(rows * cols - 1);

    std::vector<Point> aligned;
    aligned.reserve(points.size());
    for (int r = 0; r < rows; ++r) {
        const double v = static_cast<double>(r) / static_cast<double>(std::max(1, rows - 1));
        const auto left = blend(tl, bl, v);
        const auto right = blend(tr, br, v);
        for (int c = 0; c < cols; ++c) {
            const double u = static_cast<double>(c) / static_cast<double>(std::max(1, cols - 1));
            const auto [dx, dy] = blend(left, right, u);
            const Point orig = points[static_cast<std::size_t>(r * cols + c)];
            aligned.push_back(Point{orig.x + static_cast<int>(std::lround(dx)),
                                    orig.y + static_cast<int>(std::lround(dy))});
        }
    }
    return aligned;
}

namespace flower_place_detail {

std::pair<Image, Point> FlowerPlacementRunner::held_frame(Point cursor) {
    Image frame = capture_norm();
    if (point_dist(held_cursor_, cursor) > 5.0) {
        throw PlacementFailure("触点偏离预览格，请保持游戏在前台。");
    }
    if (vision_.flowers_open(frame.view())) {
        throw PlacementFailure("拖动预览已中断，请检查花卉栏。");
    }
    check_camera(frame);
    return {std::move(frame), held_cursor_};
}

FlowerGrid FlowerPlacementRunner::locate_grid() {
    const std::array<Point, 4> probes = {
        kFlowerScreenCenter, kFlowerMapCenter, Point{662, 278}, Point{586, 308},
    };
    for (Point pt : probes) {
        move_held(pt, 0.30);
        auto [frame, _] = held_frame(pt);
        if (auto g = detect_grid(frame, pt)) {
            return *g;
        }
    }
    throw PlacementFailure("拖花时未识别到俯视粗网格，请检查镜头和物品栏。");
}

void FlowerPlacementRunner::confirm_cancel() {
    sleep_s(0.30);
    if (vision_.flowers_open(capture_norm().view())) {
        return;
    }
    for (int i = 0; i < 2; ++i) {
        if (vision_.flowers_open(capture_norm().view())) {
            return;
        }
        sleep_s(0.60);
    }
    if (vision_.flowers_open(capture_norm().view())) {
        return;
    }
    throw PlacementFailure("未确认拖花预览已取消，花株可能已落位，请核对地图和库存。");
}

bool FlowerPlacementRunner::drag_flower(const FlowerStack& source,
                                        const std::function<bool()>& preview) {
    if (ctx_.touch == nullptr) {
        throw PlacementFailure("触控接口未就绪。");
    }
    const int x = source.center.x;
    const int y = source.center.y;
    const int w = std::max(1, source.card_size.first);
    const int h = std::max(1, source.card_size.second);

    const int safe_x = std::max(pickup_side_, std::min(1280 - pickup_side_, x));
    const int reach = (2 * w) / 5;
    const int start_x = std::max(x - reach, std::min(x + reach, safe_x));
    const int start_y = std::max(y - (2 * h) / 5, std::min(y, drag_bottom_));

    const Point recall_pt = occupied_.value_or(Point{640, 680});
    ScopedTouchRelease guard{ctx_.touch, 0, false, to_phys(recall_pt), true};
    const Point start_phys = to_phys(Point{start_x, start_y});
    if (!ctx_.touch->down(0, start_phys.x, start_phys.y)) {
        throw PlacementFailure("拖起花卡失败。");
    }
    guard.active = true;
    held_cursor_ = Point{start_x, start_y};
    sleep_s(0.06);

    const int rise = 24 + static_cast<int>(std::ceil(static_cast<double>(std::abs(safe_x - start_x) * h) /
                                                     static_cast<double>(w)));
    const int lift_y = std::clamp(start_y - rise, 0, drag_bottom_);
    move_held(Point{safe_x, lift_y}, 0.06);
    int hold_x = safe_x;
    if (x != safe_x) {
        hold_x += (x < safe_x) ? (w / 2) : -(w / 2);
    }
    hold_x = std::clamp(hold_x, 0, 1279);
    const int hold_y = std::clamp(lift_y - 96, 0, drag_bottom_);
    move_held(Point{hold_x, hold_y}, 0.30);

    const bool commit = preview();
    if (commit) {
        if (!ctx_.touch->up(0)) {
            throw PlacementFailure("松开落位失败。");
        }
        guard.active = false;
        sleep_s(0.18);
        return true;
    }

    // 取消预览时不直接在可放绿格上松手，先平滑移至安全取消点再抬指并确认回退。
    const Point final_recall = occupied_.value_or(Point{640, 680});
    guard.safe_release_phys = to_phys(final_recall);
    move_held(final_recall, 0.12);
    (void)ctx_.touch->up(0);
    guard.active = false;
    confirm_cancel();
    return false;
}

std::optional<FlowerTilePreview> FlowerPlacementRunner::preview_tile(Point pt, int extra_frames) {
    if (!preview_grid_) return std::nullopt;
    const Point cursor = flower_drag_point(pt, drag_top_, drag_bottom_);
    if (!flower_can_preview(pt, *preview_grid_, drag_top_, drag_bottom_)) {
        return std::nullopt;
    }
    move_held(cursor, 0.20);
    const int frames = (pt.y >= kFlowerBottomShadeY) ? 3 : 2;
    for (int attempt = 0; attempt < frames + extra_frames; ++attempt) {
        if (attempt > 0) sleep_s(0.15);
        auto [frame, pointer] = held_frame(cursor);
        const auto local = (attempt > 0) ? detect_grid(frame, pt) : std::nullopt;
        const FlowerGrid& grid = local ? *local : *preview_grid_;
        const bool recheck = local.has_value() &&
                             (grid.center.x != pt.x || grid.center.y != pt.y) &&
                             std::abs(grid.pitch() - preview_grid_->pitch()) <= 0.10 * preview_grid_->pitch() &&
                             flower_same_tile(grid.center, pt, *preview_grid_);
        for (bool blocked : {true, false}) {
            auto center = flower_preview_center(frame.view(), pt, grid, blocked);
            if (!center && recheck) {
                auto cand = flower_preview_center(frame.view(), grid.center, grid, blocked);
                if (cand && point_dist(*cand, grid.center) <= 2.0 &&
                    flower_same_tile(*cand, pt, *preview_grid_)) {
                    center = cand;
                }
            }
            if (center && flower_reachable(*center, pointer, *preview_grid_)) {
                if (blocked) occupied_ = cursor;
                return FlowerTilePreview{*center, blocked};
            }
        }
    }
    return std::nullopt;
}

std::optional<Point> FlowerPlacementRunner::measure_covered_corner(Point pt) {
    if (!preview_grid_) return std::nullopt;
    const Point cursor = flower_drag_point(pt, drag_top_, drag_bottom_);
    std::vector<Point> centers;
    for (int i = 0; i < 2; ++i) {
        sleep_s(0.10);
        auto [frame, pointer] = held_frame(cursor);
        const auto local = detect_grid(frame, pt);
        if (!local) {
            log("角格未识别到局部粗网格。");
            return std::nullopt;
        }
        if (std::abs(local->pitch() - preview_grid_->pitch()) > 0.10 * preview_grid_->pitch()) {
            log("角格格距与中央格距不符。");
            return std::nullopt;
        }
        if (!flower_same_tile(local->center, pt, *preview_grid_) ||
            !flower_reachable(local->center, pointer, *preview_grid_)) {
            log("角格与局部格心或触点未对齐。");
            return std::nullopt;
        }
        centers.push_back(local->center);
    }
    if (point_dist(centers[0], centers[1]) > 2.0) {
        log("角格两帧格心漂移过大，未能确认位置。");
        return std::nullopt;
    }
    return centers.back();
}

FlowerStack FlowerPlacementRunner::check_recall(const FlowerStack& source) {
    Image frame = park(true);
    check_bar(frame);
    check_camera(frame);
    for (const auto& st : vision_.stacks(frame.view())) {
        if (st.name == source.name && st.bud == source.bud && st.count == source.count) {
            return st;
        }
    }
    if (!vision_.card_boxes(frame.view(), true).empty()) {
        frame = wait_for_unhighlighted_cards(std::move(frame), false);
        check_camera(frame);
        for (const auto& st : vision_.stacks(frame.view())) {
            if (st.name == source.name && st.bud == source.bud && st.count == source.count) {
                return st;
            }
        }
    }
    throw PlacementFailure("未确认预览花卉已收回，请核对仓库和地图。");
}

std::vector<std::optional<Point>> FlowerPlacementRunner::find_site(
    int rows,
    int cols,
    const std::vector<bool>& obstacles,
    const std::set<std::string>& preferred_names) {
    Image base = park(true);
    check_bar(base);
    map_frame_ = base;

    std::vector<int> corners;
    for (int idx : flower_corner_indices(rows, cols)) {
        if (obstacles.empty() || !obstacles[static_cast<std::size_t>(idx)]) {
            corners.push_back(idx);
        }
    }

    std::vector<FlowerStack> avail;
    for (const auto& st : vision_.stacks(base.view())) {
        if (st.count && *st.count > 0) avail.push_back(st);
    }
    if (avail.empty()) {
        throw PlacementFailure("没有可用于检查四角的花卉卡片。");
    }
    auto best_it = std::min_element(avail.begin(), avail.end(), [&](const FlowerStack& a, const FlowerStack& b) {
        const int pa = preferred_names.count(a.name) ? 0 : 1;
        const int pb = preferred_names.count(b.name) ? 0 : 1;
        if (pa != pb) return pa < pb;
        return std::abs(a.center.x - 640) < std::abs(b.center.x - 640);
    });
    const FlowerStack source = *best_it;
    log("正在用" + source.name + "预览 " + std::to_string(rows) + "×" + std::to_string(cols) +
        " 阵型，检查四角后收回。请松开操作。");

    std::vector<Point> site;
    std::map<int, Point> measured;
    std::set<int> blocked;
    std::optional<int> unreadable_corner;

    drag_flower(source, [&]() -> bool {
        preview_grid_ = locate_grid();
        site = flower_layout_points(*preview_grid_, rows, cols, drag_top_, drag_bottom_);
        if (site.empty()) return false;
        for (int idx : corners) {
            const Point pt = site[static_cast<std::size_t>(idx)];
            if (auto prev = preview_tile(pt)) {
                measured[idx] = prev->center;
                if (prev->blocked) blocked.insert(idx);
                continue;
            }
            if (auto center = measure_covered_corner(pt)) {
                measured[idx] = *center;
                const int r = idx / cols;
                const int c = idx % cols;
                log("第 " + std::to_string(r + 1) + " 行第 " + std::to_string(c + 1) +
                    " 列已用两帧粗网格定位，放花前仍需确认绿框。");
            } else {
                unreadable_corner = idx;
                break;
            }
        }
        return false;
    });

    (void)check_recall(source);
    if (site.empty()) {
        throw PlacementFailure("拖花后，避开屏幕边缘的区域放不下 " + std::to_string(rows) + "×" +
                               std::to_string(cols) + " 阵型，请调整视角或缩小阵型。尚未摆放。");
    }
    if (unreadable_corner) {
        const int r = *unreadable_corner / cols;
        const int c = *unreadable_corner % cols;
        throw PlacementFailure("第 " + std::to_string(r + 1) + " 行第 " + std::to_string(c + 1) +
                               " 列无法确认角格位置。尚未摆放。");
    }

    const auto aligned = flower_align_to_corners(site, rows, cols, measured);
    std::vector<std::optional<Point>> out;
    out.reserve(aligned.size());
    for (std::size_t i = 0; i < aligned.size(); ++i) {
        if (blocked.count(static_cast<int>(i))) {
            out.push_back(std::nullopt);
        } else {
            out.push_back(aligned[i]);
        }
    }
    return out;
}

} // namespace flower_place_detail

} // namespace petit
