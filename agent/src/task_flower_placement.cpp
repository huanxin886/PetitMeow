#include "petit/flower_placement.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace petit {

namespace {

bool is_strict_int(const JsonValue& v, int& out) {
    if (!v.is_number()) return false;
    const double d = v.as_double();
    if (!std::isfinite(d) || std::floor(d) != d) return false;
    if (d < static_cast<double>(std::numeric_limits<int>::min()) ||
        d > static_cast<double>(std::numeric_limits<int>::max())) {
        return false;
    }
    out = static_cast<int>(d);
    return true;
}

double point_dist(Point a, Point b) {
    return std::hypot(static_cast<double>(a.x - b.x), static_cast<double>(a.y - b.y));
}

JsonValue build_layout_json(const JsonValue& params) {
    JsonValue layout = JsonValue::object();
    const char* keys[4] = {"rows", "cols", "cells", "obstacles"};
    for (const char* k : keys) {
        if (const auto* val = params.find(k)) {
            layout.set(k, *val);
        } else {
            layout.set(k, JsonValue(nullptr));
        }
    }
    return layout;
}

bool json_equal(const JsonValue& a, const JsonValue& b) {
    return a.dump() == b.dump();
}

bool write_json_atomic(const std::filesystem::path& path, const JsonValue& val) {
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) return false;
    }
    const auto tmp = path.string() + ".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        const std::string text = val.dump();
        ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!ofs.good()) return false;
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::error_code ec2;
        std::filesystem::remove(path, ec2);
        ec.clear();
        std::filesystem::rename(tmp, path, ec);
        if (ec) {
            std::filesystem::remove(tmp, ec2);
            return false;
        }
    }
    return true;
}

std::optional<JsonValue> read_json_file(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return std::nullopt;
    std::string text((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    auto parsed = parse_json(text);
    if (!parsed.ok()) return std::nullopt;
    return std::move(parsed.value);
}

class PlacementFailure : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class PlacementStopped : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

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
            }
        }
    }
};

} // namespace

Result<std::map<std::string, int>> flower_inventory_counts(
    const std::vector<FlowerStack>& stacks,
    const std::map<std::string, int>* required) {
    using StackKey = std::pair<std::string, bool>;
    std::map<StackKey, int> seen;
    std::set<StackKey> uncertain;

    for (const auto& st : stacks) {
        if (required != nullptr && required->find(st.name) == required->end()) {
            continue;
        }
        const StackKey key{st.name, st.bud};
        if (!st.count || *st.count <= 0) {
            uncertain.insert(key);
        } else {
            auto it = seen.find(key);
            if (it != seen.end() && it->second != *st.count) {
                return Result<std::map<std::string, int>>::failure(
                    st.name + "的两次库存读数不一致，请重新检测。");
            }
            seen[key] = *st.count;
        }
    }

    std::set<std::string> incomplete;
    for (const auto& key : uncertain) {
        if (seen.find(key) == seen.end()) {
            incomplete.insert(key.first);
        }
    }

    std::map<std::string, int> totals;
    for (const auto& [key, count] : seen) {
        if (incomplete.find(key.first) == incomplete.end()) {
            totals[key.first] += count;
        }
    }

    if (required != nullptr) {
        std::vector<std::string> problems;
        for (const auto& [name, need] : *required) {
            const int have = totals.count(name) ? totals[name] : 0;
            if (incomplete.find(name) != incomplete.end()) {
                problems.push_back(name + "需 " + std::to_string(need) + " 株，库存数量未读清");
            } else if (have < need) {
                problems.push_back(name + "需 " + std::to_string(need) + " 株，识别到 " +
                                   std::to_string(have) + " 株，缺 " + std::to_string(need - have) + " 株");
            }
        }
        if (!problems.empty()) {
            std::string msg = "库存核对未通过，整阵未摆放。";
            for (std::size_t i = 0; i < problems.size(); ++i) {
                if (i > 0) msg += "；";
                msg += problems[i];
            }
            msg += "。";
            return Result<std::map<std::string, int>>::failure(std::move(msg));
        }
    }

    return Result<std::map<std::string, int>>::success(std::move(totals));
}

Result<std::vector<FlowerTarget>> parse_flower_targets(
    const JsonValue& params,
    const std::vector<std::string>& valid_names) {
    if (!params.is_object()) {
        return Result<std::vector<FlowerTarget>>::failure("排阵数据或花色无效，请重新计算。");
    }
    const auto* rows_v = params.find("rows");
    const auto* cols_v = params.find("cols");
    const auto* cells_v = params.find("cells");
    int rows = 0;
    int cols = 0;
    if (!rows_v || !cols_v || !cells_v ||
        !is_strict_int(*rows_v, rows) || !is_strict_int(*cols_v, cols) ||
        rows < 1 || cols < 1 || !cells_v->is_array() ||
        cells_v->as_array().size() != static_cast<std::size_t>(rows) * static_cast<std::size_t>(cols)) {
        return Result<std::vector<FlowerTarget>>::failure("排阵数据或花色无效，请重新计算。");
    }

    std::set<std::string> name_set(valid_names.begin(), valid_names.end());
    for (const auto& cell : cells_v->as_array()) {
        if (!cell.is_null() && (!cell.is_string() || name_set.find(cell.as_string()) == name_set.end())) {
            return Result<std::vector<FlowerTarget>>::failure("排阵数据或花色无效，请重新计算。");
        }
    }

    const auto* obs_v = params.find("obstacles");
    std::vector<bool> obstacles;
    if (obs_v != nullptr && !obs_v->is_null()) {
        if (!obs_v->is_array()) {
            return Result<std::vector<FlowerTarget>>::failure("地形数据与阵型尺寸不一致，请重新计算。");
        }
        const auto& arr = obs_v->as_array();
        if (!arr.empty() && arr.size() != cells_v->as_array().size()) {
            return Result<std::vector<FlowerTarget>>::failure("地形数据与阵型尺寸不一致，请重新计算。");
        }
        obstacles.reserve(arr.size());
        for (const auto& o : arr) {
            obstacles.push_back(o.is_bool() ? o.as_bool() : (o.is_number() && o.as_double() != 0.0));
        }
    }

    std::vector<FlowerTarget> targets;
    const auto& cells = cells_v->as_array();
    for (std::size_t i = 0; i < cells.size(); ++i) {
        if (cells[i].is_string() && (obstacles.empty() || !obstacles[i])) {
            targets.push_back(FlowerTarget{
                cells[i].as_string(),
                static_cast<int>(i) % cols,
                static_cast<int>(i) / cols,
            });
        }
    }
    if (targets.empty()) {
        return Result<std::vector<FlowerTarget>>::failure("当前阵型没有需要摆放的花。");
    }
    return Result<std::vector<FlowerTarget>>::success(std::move(targets));
}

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

Result<std::vector<FlowerTarget>> flower_prepare_resume_checkpoint(
    const std::filesystem::path& checkpoint_path,
    const JsonValue& params,
    const std::vector<FlowerTarget>& targets,
    std::vector<int>& out_confirmed) {
    out_confirmed.clear();
    const bool resume = params.find("resume") != nullptr && params.find("resume")->is_bool() &&
                        params.find("resume")->as_bool();
    const bool restart = params.find("restart") != nullptr && params.find("restart")->is_bool() &&
                         params.find("restart")->as_bool();
    const bool track = params.find("track") != nullptr && params.find("track")->is_bool() &&
                       params.find("track")->as_bool();

    if (resume && restart) {
        return Result<std::vector<FlowerTarget>>::failure("恢复与清场重摆不能同时启用。");
    }
    if ((resume || restart) && !track) {
        return Result<std::vector<FlowerTarget>>::failure("恢复或清场重摆需要启用进度记录。");
    }

    const JsonValue layout = build_layout_json(params);
    if (restart) {
        JsonValue doc = JsonValue::object();
        doc.set("layout", layout);
        doc.set("confirmed", JsonValue::array());
        doc.set("pending", JsonValue(nullptr));
        if (!write_json_atomic(checkpoint_path, doc)) {
            return Result<std::vector<FlowerTarget>>::failure("无法记录摆放进度，请核对地图后再试。");
        }
        return Result<std::vector<FlowerTarget>>::success(targets);
    }

    std::error_code ec;
    if (!std::filesystem::exists(checkpoint_path, ec)) {
        if (resume) {
            return Result<std::vector<FlowerTarget>>::failure("未找到上次摆放进度，无法恢复。");
        }
        return Result<std::vector<FlowerTarget>>::success(targets);
    }

    const auto saved_opt = read_json_file(checkpoint_path);
    if (!saved_opt || !saved_opt->is_object()) {
        return Result<std::vector<FlowerTarget>>::failure("无法读取上次摆放进度，请核对地图。");
    }
    const JsonValue& saved = *saved_opt;

    const auto* saved_layout = saved.find("layout");
    const auto* saved_confirmed = saved.find("confirmed");
    const auto* saved_pending = saved.find("pending");

    if (!saved_layout || !json_equal(*saved_layout, layout)) {
        if (resume) {
            return Result<std::vector<FlowerTarget>>::failure("阵型与上次记录不符，无法恢复。请重新载入原阵型。");
        }
        const bool has_pending = saved_pending != nullptr && !saved_pending->is_null();
        const bool has_confirmed = saved_confirmed != nullptr && saved_confirmed->is_array() &&
                                   !saved_confirmed->as_array().empty();
        if (has_pending || has_confirmed) {
            return Result<std::vector<FlowerTarget>>::failure(
                "上次阵型尚未完成，请核对现场并载入原阵型，或清场后重摆。");
        }
        return Result<std::vector<FlowerTarget>>::success(targets);
    }

    int cols = 1;
    if (const auto* cv = params.find("cols")) {
        (void)is_strict_int(*cv, cols);
    }
    std::set<int> valid;
    for (const auto& t : targets) {
        valid.insert(t.row * cols + t.col);
    }

    if (!saved_confirmed || !saved_confirmed->is_array()) {
        return Result<std::vector<FlowerTarget>>::failure("上次摆放进度与花田不符。");
    }
    std::set<int> done_set;
    for (const auto& item : saved_confirmed->as_array()) {
        int idx = -1;
        if (!is_strict_int(item, idx) || valid.find(idx) == valid.end()) {
            return Result<std::vector<FlowerTarget>>::failure("上次摆放进度与花田不符。");
        }
        done_set.insert(idx);
    }

    if (saved_pending != nullptr && !saved_pending->is_null()) {
        int pend = -1;
        if (!is_strict_int(*saved_pending, pend) || valid.find(pend) == valid.end()) {
            return Result<std::vector<FlowerTarget>>::failure("待核对格无效。");
        }
        const int r = pend / cols;
        const int c = pend % cols;
        std::string flower_name;
        if (const auto* cells_v = params.find("cells");
            cells_v && cells_v->is_array() && static_cast<std::size_t>(pend) < cells_v->as_array().size()) {
            flower_name = cells_v->as_array()[static_cast<std::size_t>(pend)].as_string();
        }
        return Result<std::vector<FlowerTarget>>::failure(
            "第 " + std::to_string(r + 1) + " 行第 " + std::to_string(c + 1) + " 列" + flower_name +
            "落位结果未知，请人工核对该格，清空目标区域后再重新开始。");
    }

    if (done_set.empty()) {
        if (resume) {
            return Result<std::vector<FlowerTarget>>::failure("没有需要恢复的摆放进度。");
        }
        return Result<std::vector<FlowerTarget>>::success(targets);
    }
    if (!resume) {
        return Result<std::vector<FlowerTarget>>::failure(
            "上次已确认 " + std::to_string(done_set.size()) + " 株，请核对地图后选择恢复或重新开始。");
    }

    out_confirmed.assign(done_set.begin(), done_set.end());
    std::vector<FlowerTarget> remaining;
    for (const auto& t : targets) {
        if (done_set.find(t.row * cols + t.col) == done_set.end()) {
            remaining.push_back(t);
        }
    }
    if (remaining.empty()) {
        return Result<std::vector<FlowerTarget>>::failure("上次已确认全部落位。");
    }
    return Result<std::vector<FlowerTarget>>::success(std::move(remaining));
}

namespace {

class FlowerPlacementRunner {
public:
    FlowerPlacementRunner(TaskContext& ctx, const std::filesystem::path& data_dir)
        : ctx_(ctx), data_dir_(data_dir) {}

    FlowerPlacementResult run(const JsonValue& params) {
        FlowerPlacementResult res{};
        try {
            run_impl(params, res);
            res.ok = true;
            res.placed = placed_;
            res.skipped = static_cast<int>(skipped_.size());
            res.unreadable_cards = unreadable_;
            res.last_confirmed = last_confirmed_;
            res.stage = stage_;
            if (res.message.empty()) {
                res.message = "完成，" + format_progress();
            }
        } catch (const PlacementStopped& e) {
            res.ok = false;
            res.placed = placed_;
            res.skipped = static_cast<int>(skipped_.size());
            res.unreadable_cards = unreadable_;
            res.last_confirmed = last_confirmed_;
            res.stage = stage_;
            res.message = e.what();
            log(e.what());
        } catch (const PlacementFailure& e) {
            res.ok = false;
            res.placed = placed_;
            res.skipped = static_cast<int>(skipped_.size());
            res.unreadable_cards = unreadable_;
            res.last_confirmed = last_confirmed_;
            res.stage = stage_;
            const std::string prog = (placed_ > 0 || !skipped_.empty()) ? (" " + format_progress()) : "";
            const std::string stg = !stage_.empty() ? (stage_ + "。") : "";
            res.message = "已停止。" + stg + std::string(e.what()) + prog;
            log(res.message);
        } catch (const std::exception& e) {
            res.ok = false;
            res.placed = placed_;
            res.skipped = static_cast<int>(skipped_.size());
            res.unreadable_cards = unreadable_;
            res.last_confirmed = last_confirmed_;
            res.stage = stage_;
            res.message = std::string("已停止。") + e.what();
            log(res.message);
        }
        return res;
    }

private:
    void log(std::string_view msg) const {
        ctx_.emit_log(std::string("【自动摆阵】") + std::string(msg));
    }

    void check_stop(const char* msg = "已停止摆阵。") const {
        if (ctx_.should_stop()) {
            throw PlacementStopped(msg);
        }
    }

    void sleep_s(double sec) const {
        if (sec <= 0.0) return;
        check_stop();
        if (ctx_.clock != nullptr) {
            ctx_.clock->sleep_s(sec);
        }
        check_stop();
    }

    Point to_phys(Point ref_pt) const {
        if (ctx_.mapper != nullptr && ctx_.mapper->frame_width() > 0 && ctx_.mapper->frame_height() > 0) {
            const int w = ctx_.mapper->frame_width();
            const int h = ctx_.mapper->frame_height();
            const int px = std::clamp(
                static_cast<int>(std::lround(static_cast<double>(ref_pt.x) * static_cast<double>(w) / 1280.0)),
                0, w - 1);
            const int py = std::clamp(
                static_cast<int>(std::lround(static_cast<double>(ref_pt.y) * static_cast<double>(h) / 720.0)),
                0, h - 1);
            return Point{px, py};
        }
        return Point{std::clamp(ref_pt.x, 0, 1279), std::clamp(ref_pt.y, 0, 719)};
    }

    Image capture_norm() {
        check_stop();
        if (ctx_.frames == nullptr) {
            throw PlacementFailure("画面采集接口未就绪。");
        }
        auto raw = ctx_.frames->capture();
        if (!raw.ok() || raw.value.empty()) {
            throw PlacementFailure("截取游戏画面失败。");
        }
        Image bgr = (raw.value.channels() == 3) ? std::move(raw.value) : to_bgr24(raw.value.view());
        if (bgr.width() != 1280 || bgr.height() != 720) {
            return resize(bgr.view(), 1280, 720, InterpMode::Bilinear);
        }
        return bgr;
    }

    void click_pt(Point pt, double post_delay = 0.55) {
        check_stop();
        if (ctx_.touch == nullptr) {
            throw PlacementFailure("触控接口未就绪。");
        }
        const Point phys = to_phys(pt);
        if (!ctx_.touch->click(phys.x, phys.y)) {
            throw PlacementFailure("点击失败，已停止操作。");
        }
        sleep_s(post_delay);
    }

    void swipe_pts(Point from, Point to, int duration_ms, int contact = 0, double post_delay = 0.36) {
        check_stop();
        if (ctx_.touch == nullptr) {
            throw PlacementFailure("触控接口未就绪。");
        }
        const Point p1 = to_phys(from);
        const Point p2 = to_phys(to);
        if (!ctx_.touch->swipe(p1.x, p1.y, p2.x, p2.y, duration_ms, contact)) {
            throw PlacementFailure("滑动操作失败。");
        }
        sleep_s(post_delay);
    }

    void move_held(Point pt, double delay = 0.18) {
        check_stop();
        if (ctx_.touch == nullptr) {
            throw PlacementFailure("触控接口未就绪。");
        }
        const Point phys = to_phys(pt);
        if (!ctx_.touch->move(0, phys.x, phys.y)) {
            throw PlacementFailure("无法移动拖放触点，请检查游戏窗口。");
        }
        held_cursor_ = pt;
        sleep_s(delay);
    }

    Image park(bool clear_grid = false) {
        (void)clear_grid;
        sleep_s(0.12);
        return capture_norm();
    }

    std::optional<FlowerGrid> detect_grid(const Image& frame, Point cursor) const {
        return flower_grid_near(frame.view(), cursor, vision_.sy(), vision_.sx());
    }

    Point wait_camera_icon(std::string_view name, const char* err) {
        for (int attempt = 0; attempt < 6; ++attempt) {
            if (attempt > 0) sleep_s(0.2);
            const Image frame = capture_norm();
            const auto pt = vision_.button(frame.view(), name);
            if (pt && (name != "brush" || vision_.button(frame.view(), "plant"))) {
                return *pt;
            }
        }
        throw PlacementFailure(err);
    }

    void reset_heading() {
        log("正在通过画笔回正镜头。");
        const Point brush = wait_camera_icon("brush", "未识别到左上角的画笔或「物品」底栏，无法回正镜头。");
        click_pt(brush);
        const Point moon = wait_camera_icon("moon", "未识别到月亮图标，请返回「物品」后重试。");
        click_pt(moon);
    }

    std::pair<std::string, Image> current_menu() {
        Image frame = park();
        auto stage = vision_.menu_stage(frame.view());
        if (!stage) {
            sleep_s(0.45);
            frame = capture_norm();
            stage = vision_.menu_stage(frame.view());
        }
        if (!stage) {
            throw PlacementFailure("无法确认当前步骤，请展开星球建设的「物品」底栏。");
        }
        return {*stage, std::move(frame)};
    }

    Image return_to_items(Image frame) {
        auto in_items = [&](const Image& cur) {
            return vision_.button(cur.view(), "items").has_value() ||
                   vision_.button(cur.view(), "brush").has_value() ||
                   vision_.button(cur.view(), "plant").has_value();
        };
        if (in_items(frame)) return frame;
        if (!vision_.button(frame.view(), "selector")) return frame;
        const auto moon = vision_.button(frame.view(), "moon");
        if (!moon) return frame;
        log("当前不是「物品」分类，正在切回「物品」。");
        click_pt(*moon);
        for (int i = 0; i < 6; ++i) {
            sleep_s(0.2);
            frame = capture_norm();
            if (in_items(frame)) return frame;
        }
        return frame;
    }

    Image open_flowers(Image frame, bool do_reset_heading = false) {
        if (!vision_.button(frame.view(), "plant") && !vision_.button(frame.view(), "selector")) {
            throw PlacementFailure("未识别到星球建设界面，请先进入星球建设后重试。");
        }
        frame = return_to_items(std::move(frame));
        if (do_reset_heading) {
            reset_heading();
        }
        auto [stage, cur] = current_menu();
        if (stage == "items") {
            log("已在星球建设，正在打开「植物」。");
            const auto plant_btn = vision_.button(cur.view(), "plant");
            if (!plant_btn) throw PlacementFailure("未识别到「植物」页签。");
            click_pt(*plant_btn);
            std::tie(stage, cur) = current_menu();
        }
        if (stage == "plants") {
            log("已在「植物」，正在打开花卉栏。");
            const auto flower_btn = vision_.button(cur.view(), "flower");
            if (!flower_btn) throw PlacementFailure("未识别到花卉栏按钮。");
            click_pt(*flower_btn);
            std::tie(stage, cur) = current_menu();
        }
        if (stage != "flowers") {
            throw PlacementFailure("没有进入花卉栏，请检查游戏界面。");
        }
        log("已确认花卉栏。");
        return cur;
    }

    void check_bar(const Image& frame) const {
        if (!vision_.flowers_open(frame.view()) || !vision_.button(frame.view(), "plant")) {
            throw PlacementFailure("未确认花卉栏，可能有拖放冲突。请检查游戏画面，未继续操作。");
        }
    }

    void check_camera(const Image& frame) const {
        if (!map_frame_.empty() && flower_camera_moved(map_frame_.view(), frame.view())) {
            throw PlacementFailure("检测到镜头移动，原格位已失效。请重新定位后再摆放。");
        }
    }

    Image wait_for_unhighlighted_cards(Image frame, bool recheck_immediately = true) {
        const int start_attempt = recheck_immediately ? 0 : 1;
        for (int attempt = start_attempt; attempt < 4; ++attempt) {
            if (attempt > 0) {
                sleep_s(0.15);
                frame = capture_norm();
            }
            check_bar(frame);
            if (vision_.card_boxes(frame.view(), true).empty()) {
                return frame;
            }
        }
        throw PlacementFailure("花卡仍在高亮，请将鼠标移出花卉栏后重试。");
    }

    void prepare_camera(int rows, int cols) {
        (void)rows;
        (void)cols;
        log("正在检查镜头层数，请暂时松开操作。");
        Image frame = park();
        const auto selector = vision_.button(frame.view(), "selector");
        if (!selector || !vision_.button(frame.view(), "plant")) {
            throw PlacementFailure("无法识别右侧层数控件，请检查控件是否被遮挡后重试。");
        }
        if (!vision_.button(frame.view(), "ten")) {
            log("正在调整到 10 层。");
            click_pt(*selector);
            if (!vision_.selector_open(capture_norm().view(), *selector)) {
                throw PlacementFailure("没有识别到层数选单，已停止。");
            }
            swipe_pts(Point{selector->x - 44, selector->y},
                      Point{selector->x - 44, selector->y + 410},
                      590, 0, 0.65);
            frame = park();
            if (!vision_.button(frame.view(), "ten")) {
                throw PlacementFailure("未确认已切到 10 层，请检查右侧层数后重试。");
            }
        }
        for (int i = 0; i < 2; ++i) {
            log("正在将镜头调到俯视，下拖 " + std::to_string(i + 1) + "/2。");
            swipe_pts(Point{640, 160}, Point{640, 596}, 550, 0, 0.35);
        }
    }

    std::pair<Image, Point> held_frame(Point cursor) {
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

    FlowerGrid locate_grid() {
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

    void confirm_cancel() {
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

    bool drag_flower(const FlowerStack& source, const std::function<bool()>& preview) {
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

        // Recall without dropping onto an active green cell: move smoothly to safe cancel point then release.
        const Point final_recall = occupied_.value_or(Point{640, 680});
        guard.safe_release_phys = to_phys(final_recall);
        move_held(final_recall, 0.12);
        (void)ctx_.touch->up(0);
        guard.active = false;
        confirm_cancel();
        return false;
    }

    std::optional<FlowerTilePreview> preview_tile(Point pt, int extra_frames = 0) {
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

    std::optional<Point> measure_covered_corner(Point pt) {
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

    FlowerStack check_recall(const FlowerStack& source) {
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

    std::vector<std::optional<Point>> find_site(int rows,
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

    static bool page_end(std::pair<int, int> progress, int direction) {
        return (direction < 0) ? (progress.first <= 39) : (progress.second >= 1240);
    }

    std::optional<Image> wait_for_page(const Image& frame,
                                       std::pair<int, int> initial_progress,
                                       int direction) {
        const int left = initial_progress.first;
        const int right = initial_progress.second;
        std::optional<std::pair<int, int>> previous;
        for (int attempt = 0; attempt < 4; ++attempt) {
            Image page = (attempt > 0) ? (sleep_s(0.15), capture_norm()) : park();
            page = wait_for_unhighlighted_cards(std::move(page));
            const auto progress = vision_.page_progress(page.view());
            if (!progress) {
                previous.reset();
                continue;
            }
            const int advance = (progress->first - left) * direction;
            const auto shift = vision_.card_shift(frame.view(), page.view(), direction, advance, right - left);
            if (!shift) {
                previous.reset();
                continue;
            }
            if (previous && std::abs(advance - previous->first) <= 1 &&
                std::abs(*shift - previous->second) <= 2) {
                if (advance > 0 && *shift >= 4) {
                    return page;
                }
                if (attempt == 3 && advance == 0 && std::abs(*shift) <= 1) {
                    return std::nullopt;
                }
            }
            previous = std::make_pair(advance, *shift);
        }
        throw PlacementFailure("花卉栏翻页后无法确认进度条和花卡位置，已停止扫描。");
    }

    std::optional<Image> turn_page(const Image& frame, int direction) {
        check_bar(frame);
        const auto progress = vision_.page_progress(frame.view());
        if (!progress || page_end(*progress, direction)) {
            return std::nullopt;
        }
        std::vector<Point> centers;
        for (const auto& box : vision_.card_boxes(frame.view(), false)) {
            centers.push_back(Point{box.x + box.w / 2, box.y + box.h / 2});
        }
        if (centers.empty()) {
            throw PlacementFailure("未识别到完整花卡，无法翻页。");
        }
        const int end_x = 640 - direction * 400;
        std::vector<Point> candidates;
        for (const auto& p : centers) {
            const int dist_dir = (p.x - end_x) * direction;
            if (dist_dir >= 400 && dist_dir <= 900) {
                candidates.push_back(p);
            }
        }
        if (candidates.empty()) {
            throw PlacementFailure("花卡位置无法确认，已停止翻页。");
        }
        const int pref_x = 640 + direction * 400;
        std::sort(candidates.begin(), candidates.end(),
                  [pref_x](Point a, Point b) { return std::abs(a.x - pref_x) < std::abs(b.x - pref_x); });
        const std::size_t tries = std::min<std::size_t>(3, candidates.size());
        for (std::size_t attempt = 0; attempt < tries; ++attempt) {
            check_stop("已停止扫描。");
            if (attempt > 0) {
                log("花卉栏未移动，换一张花卡慢速重试（" + std::to_string(attempt) + "/2）。");
            }
            const Point start = flower_drag_point(candidates[attempt]);
            swipe_pts(start, Point{end_x, start.y}, 460 + 200 * static_cast<int>(attempt), 0, 0.36);
            auto page = wait_for_page(frame, *progress, direction);
            if (page) return page;
        }
        throw PlacementFailure("花卉栏翻页后未检测到进度变化，请检查游戏画面。");
    }

    std::vector<FlowerStack> page_stacks(const Image& frame) {
        auto stacks = vision_.stacks(frame.view());
        if (const auto progress = vision_.page_progress(frame.view())) {
            const double left = static_cast<double>(progress->first);
            const double right = static_cast<double>(progress->second);
            const double scale = (right - left) / (1280.0 - 70.0 * vision_.sx());
            for (const auto& st : stacks) {
                if (st.count && *st.count > 0) {
                    stack_positions_[{st.name, st.bud}] =
                        0.5 * (left + right) + static_cast<double>(st.center.x - 640) * scale;
                }
            }
        }
        return stacks;
    }

    int search_direction(const Image& frame, const std::set<std::string>& wanted) const {
        if (const auto progress = vision_.page_progress(frame.view())) {
            const double center = 0.5 * static_cast<double>(progress->first + progress->second);
            bool found = false;
            double nearest = 0.0;
            for (const auto& [key, pos] : stack_positions_) {
                if (wanted.count(key.first)) {
                    const double off = pos - center;
                    if (!found || std::abs(off) < std::abs(nearest)) {
                        nearest = off;
                        found = true;
                    }
                }
            }
            if (found && nearest > 0.0) return 1;
        }
        return -1;
    }

    // 遍历页面，visitor 返回 true 时提前停止。
    void visit_pages(Image frame,
                     const std::set<std::string>& wanted,
                     const std::function<bool(const Image&)>& visitor) {
        frame = wait_for_unhighlighted_cards(std::move(frame));
        if (visitor(frame)) return;
        const int first = wanted.empty() ? -1 : search_direction(frame, wanted);
        for (int direction : {first, -first}) {
            bool hit_end = false;
            for (int step = 0; step < 22; ++step) {
                check_stop("已停止扫描。");
                auto page = turn_page(frame, direction);
                if (!page) {
                    hit_end = true;
                    break;
                }
                frame = std::move(*page);
                if (visitor(frame)) return;
            }
            if (!hit_end) {
                const auto prog = vision_.page_progress(frame.view());
                if (!prog || !page_end(*prog, direction)) {
                    throw PlacementFailure("未能确认花卉栏已翻到边界，已停止扫描。");
                }
            }
        }
    }

    std::map<std::string, int> read_inventory(Image frame, const std::map<std::string, int>* required) {
        stack_positions_.clear();
        unreadable_ = 0;
        std::vector<FlowerStack> collected;
        bool found_any = false;
        visit_pages(std::move(frame), {}, [&](const Image& page) -> bool {
            auto cards = (required != nullptr) ? page_stacks(page) : vision_.stacks(page.view());
            if (required == nullptr) {
                unreadable_ += vision_.unidentified_cards();
            }
            for (auto& st : cards) {
                if (!st.count || *st.count <= 0) {
                    ++unreadable_;
                }
                found_any = true;
                collected.push_back(std::move(st));
            }
            return false;
        });
        check_stop("已停止扫描。");
        if (!found_any) {
            throw PlacementFailure("未识别到花卡，无法确认库存。请确认花卉栏中有花苞或花株后重试。");
        }
        auto counts = flower_inventory_counts(collected, required);
        if (!counts.ok()) {
            throw PlacementFailure(counts.error);
        }
        return std::move(counts.value);
    }

    FlowerStack find_stack(const std::vector<std::pair<FlowerTarget, Point>>& pending, Image frame) {
        std::vector<std::string> wanted_order;
        std::set<std::string> wanted_set;
        for (const auto& [t, _] : pending) {
            if (wanted_set.insert(t.name).second) {
                wanted_order.push_back(t.name);
            }
        }
        std::optional<FlowerStack> found;
        visit_pages(std::move(frame), wanted_set, [&](const Image& page) -> bool {
            std::map<std::string, FlowerStack> avail;
            for (const auto& st : page_stacks(page)) {
                if (st.count && *st.count > 0 && avail.find(st.name) == avail.end()) {
                    avail.emplace(st.name, st);
                }
            }
            for (const auto& name : wanted_order) {
                auto it = avail.find(name);
                if (it != avail.end()) {
                    found = it->second;
                    return true;
                }
            }
            return false;
        });
        if (found) return *found;
        const auto& t = pending.front().first;
        throw PlacementFailure("摆到" + t.label() + "时未找到可用的" + t.name + "，请检查仓库数量。");
    }

    void save_progress(const FlowerTarget* pending_target = nullptr) {
        if (!checkpoint_enabled_) return;
        std::sort(confirmed_.begin(), confirmed_.end());
        confirmed_.erase(std::unique(confirmed_.begin(), confirmed_.end()), confirmed_.end());
        JsonValue doc = JsonValue::object();
        doc.set("layout", checkpoint_layout_);
        JsonValue arr = JsonValue::array();
        for (int idx : confirmed_) arr.push_back(idx);
        doc.set("confirmed", std::move(arr));
        if (pending_target != nullptr) {
            doc.set("pending", pending_target->row * layout_cols_ + pending_target->col);
        } else {
            doc.set("pending", JsonValue(nullptr));
        }
        if (!write_json_atomic(checkpoint_path_, doc)) {
            throw PlacementFailure("无法记录摆放进度，请核对地图后再试。");
        }
        if (pending_target == nullptr) {
            stage_.clear();
        }
    }

    void skip_target(const FlowerTarget& target) {
        skipped_.push_back(target);
        log(target.label() + "有障碍物，跳过" + target.name + "。");
    }

    bool place_one(const FlowerTarget& target, Point pos, FlowerStack source) {
        if (!source.count || *source.count <= 0) {
            throw PlacementFailure(target.label() + "的" + target.name + "花卡数量无效，已停止操作。");
        }
        const Image base = map_frame_;
        std::optional<FlowerTilePreview> preview;
        bool dropped = false;
        std::string label;

        bool got_preview = false;
        for (int retry = 0; retry <= kFlowerMaxPreviewRetries; ++retry) {
            check_stop();
            if (retry > 0) {
                log(target.label() + "未识别到红框或绿框，已收回" + target.name +
                    "，正在原格重试（" + std::to_string(retry) + "/" +
                    std::to_string(kFlowerMaxPreviewRetries) + "）。");
            }
            label = target.label() + target.name + "（重试 " + std::to_string(retry) + "/" +
                    std::to_string(kFlowerMaxPreviewRetries) + "）";
            stage_ = label + "未确认预览";
            save_progress(&target);
            preview.reset();
            dropped = drag_flower(source, [&]() -> bool {
                preview = preview_tile(pos, retry);
                return preview.has_value() && !preview->blocked;
            });
            stage_ = label + "落位结果未知";
            if (preview.has_value()) {
                got_preview = true;
                break;
            }
            source = check_recall(source);
            stage_ = label + "已收回";
            save_progress(nullptr);
        }

        if (!got_preview) {
            throw PlacementFailure(target.label() + "重试 " + std::to_string(kFlowerMaxPreviewRetries) +
                                   " 次后仍无法确认红框或绿框，已收回" + target.name + "。");
        }
        if (preview->blocked) {
            (void)check_recall(source);
            stage_ = label + "已收回";
            save_progress(nullptr);
            return false;
        }
        if (!dropped) {
            throw PlacementFailure(target.label() + "已取消拖动" + target.name + "。");
        }

        const Point center = preview->center;
        check_bar(capture_norm());
        const bool covered = preview_grid_.has_value() && !flower_clear_of_controls(center, preview_grid_->pitch());
        Image after = park(true);

        bool visible = false;
        int count_val = -1;
        bool has_count = false;
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (attempt > 0) {
                sleep_s(0.30);
                after = capture_norm();
            }
            check_bar(after);
            check_camera(after);
            auto find_cur = [&](const Image& img) -> std::optional<FlowerStack> {
                for (const auto& s : vision_.stacks(img.view())) {
                    if (s.name == source.name && s.bud == source.bud) return s;
                }
                return std::nullopt;
            };
            auto current = find_cur(after);
            if (!current && !vision_.card_boxes(after.view(), true).empty()) {
                after = wait_for_unhighlighted_cards(std::move(after), false);
                check_camera(after);
                current = find_cur(after);
            }
            has_count = false;
            count_val = -1;
            if (current && current->count.has_value()) {
                has_count = true;
                count_val = *current->count;
            } else if (!current && source.count.has_value() && *source.count == 1) {
                has_count = true;
                count_val = 0;
            }
            visible = covered || flower_drop_visible(base.view(), after.view(), center);
            if (visible && source.count.has_value() && has_count && count_val == *source.count - 1) {
                if (count_val == 0) {
                    stack_positions_.erase({source.name, source.bud});
                }
                occupied_ = flower_drag_point(center, drag_top_, drag_bottom_);
                ++placed_;
                last_confirmed_ = target.label() + target.name;
                stage_ = label + "已落位";
                if (checkpoint_enabled_) {
                    confirmed_.push_back(target.row * layout_cols_ + target.col);
                    save_progress(nullptr);
                }
                log("已摆放 " + std::to_string(placed_) + " 株，" + target.label() + "放入" + target.name + "。");
                return true;
            }
        }

        const std::string tile_desc = covered ? "已确认绿色可放框" : (visible ? "目标格已变化" : "未见目标格变化");
        const std::string qty_desc = has_count ? std::to_string(count_val) : "未读到";
        const std::string kind = source.bud ? "花苞" : "花株";
        throw PlacementFailure(target.label() + "的" + target.name + "落位未确认，" + tile_desc + "，" +
                               kind + "库存 " + std::to_string(source.count.value_or(0)) + " → " + qty_desc +
                               "。未重试拖放，请核对该格。");
    }

    std::string format_progress() const {
        std::string s = "已摆放 " + std::to_string(placed_) + " 株";
        if (!skipped_.empty()) {
            s += "，跳过 " + std::to_string(skipped_.size()) + " 个障碍格（";
            for (std::size_t i = 0; i < skipped_.size(); ++i) {
                if (i > 0) s += "、";
                s += skipped_[i].label();
            }
            s += "）";
        }
        if (!last_confirmed_.empty()) {
            s += "，最后确认 " + last_confirmed_;
        }
        s += "。";
        return s;
    }

    void run_impl(const JsonValue& params, FlowerPlacementResult& res) {
        if (!params.is_object()) {
            throw PlacementFailure("请从花朵工作台启动。");
        }
        const std::string mode = params.find("mode") ? params.find("mode")->as_string() : "";

        if (mode == "place") {
            int r = 0, c = 0;
            if (params.find("rows") && params.find("cols") &&
                is_strict_int(*params.find("rows"), r) && is_strict_int(*params.find("cols"), c) &&
                std::max(r, c) > kFlowerMaxPlacementSide) {
                throw PlacementFailure("当前阵型为 " + std::to_string(r) + "×" + std::to_string(c) +
                                       "，自动摆阵最多支持 " + std::to_string(kFlowerMaxPlacementSide) + "×" +
                                       std::to_string(kFlowerMaxPlacementSide) + "。请将行数和列数都调到 " +
                                       std::to_string(kFlowerMaxPlacementSide) + " 以内。");
            }
        }

        if (ctx_.resolver == nullptr || !vision_.load_from_resolver(*ctx_.resolver)) {
            throw PlacementFailure("未能加载花朵识别资源（flower_inventory / flower_ui）。");
        }

        Image frame = capture_norm();
        if (mode == "scan") {
            const std::string scan_id = params.find("scan_id") ? params.find("scan_id")->as_string() : "";
            Image flowers = open_flowers(std::move(frame), false);
            log("正在扫描花卉栏，合计各花色的花苞与花株。");
            const auto stock = read_inventory(std::move(flowers), nullptr);
            if (stock.empty()) {
                throw PlacementFailure("没有识别到可靠的花卉数量，未更新看板。");
            }
            JsonValue counts_obj = JsonValue::object();
            int total = 0;
            for (const auto& [name, cnt] : stock) {
                counts_obj.set(name, cnt);
                total += cnt;
            }
            JsonValue out = JsonValue::object();
            out.set("id", scan_id);
            out.set("counts", std::move(counts_obj));
            if (unreadable_ > 0) {
                out.set("unreadable", unreadable_);
            }
            if (!data_dir_.empty()) {
                (void)write_json_atomic(data_dir_ / "config" / "flower_scan.json", out);
            }
            res.scanned_species = static_cast<int>(stock.size());
            res.scanned_total = total;
            res.message = "已识别 " + std::to_string(stock.size()) + " 种花色，共 " +
                          std::to_string(total) + " 株。";
            log(res.message);
            return;
        }

        if (mode != "place") {
            throw PlacementFailure("请从花朵工作台启动。");
        }

        auto parsed_targets = parse_flower_targets(params, vision_.names());
        if (!parsed_targets.ok()) {
            throw PlacementFailure(parsed_targets.error);
        }
        std::vector<FlowerTarget> targets = std::move(parsed_targets.value);

        int rows = 0, cols = 0;
        (void)is_strict_int(*params.find("rows"), rows);
        (void)is_strict_int(*params.find("cols"), cols);
        layout_cols_ = cols;

        // 先校验 reserve 参数范围，避免 restart=true 搭配非法 reserve 时提前清空断点。
        std::map<std::string, int> reserve_map;
        if (const auto* res_v = params.find("reserve"); res_v != nullptr && !res_v->is_null()) {
            if (!res_v->is_object()) {
                throw PlacementFailure("预留母株数量无效。");
            }
            for (const auto& [k, v] : res_v->as_object()) {
                int n = -1;
                if (!is_strict_int(v, n) || n < 0 || n > 99) {
                    throw PlacementFailure("预留母株数量无效。");
                }
                reserve_map[k] = n;
            }
        }

        const bool track = params.find("track") != nullptr && params.find("track")->is_bool() &&
                           params.find("track")->as_bool();
        const bool resume = params.find("resume") != nullptr && params.find("resume")->is_bool() &&
                            params.find("resume")->as_bool();
        const bool restart = params.find("restart") != nullptr && params.find("restart")->is_bool() &&
                             params.find("restart")->as_bool();
        if ((resume || restart) && !track) {
            throw PlacementFailure("恢复或清场重摆需要启用进度记录。");
        }
        if (track) {
            checkpoint_enabled_ = true;
            checkpoint_layout_ = build_layout_json(params);
            checkpoint_path_ = data_dir_ / "config" / "flower_progress.json";
            auto rem = flower_prepare_resume_checkpoint(checkpoint_path_, params, targets, confirmed_);
            if (!rem.ok()) {
                throw PlacementFailure(rem.error);
            }
            if (resume) {
                log("继续摆放，已确认 " + std::to_string(confirmed_.size()) +
                    " 株，重新定位地图并检查剩余 " + std::to_string(rem.value.size()) + " 株库存。");
            }
            targets = std::move(rem.value);
        }

        std::map<std::string, int> required;
        for (const auto& t : targets) required[t.name] += 1;
        for (const auto& [k, n] : reserve_map) {
            if (required.count(k)) {
                required[k] += n;
            }
        }

        Image flowers = open_flowers(std::move(frame), true);
        log("正在核对整阵所需的 " + std::to_string(required.size()) + " 种花色，共 " +
            std::to_string(targets.size()) + " 株。");
        (void)read_inventory(std::move(flowers), &required);
        log("整阵库存充足。");

        const int client_w = (ctx_.mapper != nullptr && ctx_.mapper->frame_width() > 0)
                                 ? ctx_.mapper->frame_width()
                                 : 1280;
        const int client_h = (ctx_.mapper != nullptr && ctx_.mapper->frame_height() > 0)
                                 ? ctx_.mapper->frame_height()
                                 : 720;
        pickup_side_ = flower_pickup_side_margin(client_w);
        drag_top_ = flower_drag_top_limit(client_h, false);
        drag_bottom_ = 720 - flower_drag_margin(client_h);

        prepare_camera(rows, cols);

        std::vector<bool> obstacles;
        if (const auto* obs_v = params.find("obstacles"); obs_v && obs_v->is_array()) {
            obstacles.reserve(obs_v->as_array().size());
            for (const auto& o : obs_v->as_array()) {
                obstacles.push_back(o.is_bool() ? o.as_bool() : (o.is_number() && o.as_double() != 0.0));
            }
        }
        std::set<std::string> preferred;
        for (const auto& [name, _] : required) preferred.insert(name);

        const auto sites = find_site(rows, cols, obstacles, preferred);
        for (const auto& t : targets) {
            const auto& pos = sites[static_cast<std::size_t>(t.row * cols + t.col)];
            if (pos && !flower_can_preview(*pos, *preview_grid_, drag_top_, drag_bottom_)) {
                throw PlacementFailure(t.label() + "校准后无法安全拖入，请调整视角。尚未摆放。");
            }
        }

        log("定位完成，优先摆放当前页的花，再就近翻页。请保持镜头不动。");
        std::vector<std::pair<FlowerTarget, Point>> pending;
        for (const auto& t : targets) {
            const auto& pos = sites[static_cast<std::size_t>(t.row * cols + t.col)];
            if (!pos) {
                skip_target(t);
            } else {
                pending.emplace_back(t, *pos);
            }
        }

        while (!pending.empty()) {
            Image base = park(true);
            check_camera(base);
            map_frame_ = base;
            const FlowerStack source = find_stack(pending, std::move(base));
            auto it = std::find_if(pending.begin(), pending.end(),
                                   [&](const auto& item) { return item.first.name == source.name; });
            if (it == pending.end()) {
                throw PlacementFailure("未找到匹配的待摆花格。");
            }
            const FlowerTarget target = it->first;
            const Point pos = it->second;
            pending.erase(it);
            if (!place_one(target, pos, source)) {
                skip_target(target);
            }
        }

        if (checkpoint_enabled_ && skipped_.empty()) {
            confirmed_.clear();
            save_progress(nullptr);
        }
        log("完成，" + format_progress());
    }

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

} // namespace

FlowerPlacementResult run_flower_placement(TaskContext& ctx,
                                           std::string_view params_json,
                                           const std::filesystem::path& data_dir_override) {
    const auto parsed = parse_json(params_json.empty() ? "{}" : params_json);
    if (!parsed.ok()) {
        FlowerPlacementResult res{};
        res.ok = false;
        res.message = "已停止。摆阵参数 JSON 格式无效。";
        ctx.emit_log("【自动摆阵】" + res.message);
        return res;
    }
    std::filesystem::path data_dir = data_dir_override;
    if (data_dir.empty() && ctx.resolver != nullptr) {
        data_dir = ctx.resolver->overrides_root();
    }
    FlowerPlacementRunner runner(ctx, data_dir);
    return runner.run(parsed.value);
}

} // namespace petit
