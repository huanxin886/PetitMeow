#include "flower_placement_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "petit/common/io/atomic_file.hpp"

namespace petit {

namespace {

bool json_equal(const JsonValue& a, const JsonValue& b) {
    return a.dump() == b.dump();
}

std::optional<JsonValue> read_json_file(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return std::nullopt;
    std::string text((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    auto parsed = parse_json(text);
    if (!parsed.ok()) return std::nullopt;
    return std::move(parsed.value);
}

} // namespace

namespace flower_place_detail {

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

bool write_json_atomic(const std::filesystem::path& path, const JsonValue& val) {
    return common::write_file_atomic(path, val.dump(), common::AtomicWriteMode::Fast);
}

} // namespace flower_place_detail

bool FlowerInventoryEarlyStopTracker::observe_page(const std::vector<FlowerStack>& page_cards) {
    if (required_ == nullptr || required_->empty()) {
        return false;
    }
    for (const auto& st : page_cards) {
        if (required_->find(st.name) == required_->end()) {
            continue;
        }
        const std::pair<std::string, bool> key{st.name, st.bud};
        if (!st.count || *st.count <= 0) {
            uncertain_.insert(key);
        } else {
            // 保留首次有效读数；已扫页内的跨页读数冲突仍交由最终 flower_inventory_counts 校验（提前停扫后不再访问后续页）。
            seen_.emplace(key, *st.count);
        }
    }

    std::set<std::string> incomplete;
    for (const auto& key : uncertain_) {
        if (seen_.find(key) == seen_.end()) {
            incomplete.insert(key.first);
        }
    }
    std::map<std::string, int> totals;
    for (const auto& [key, count] : seen_) {
        if (incomplete.find(key.first) == incomplete.end()) {
            totals[key.first] += count;
        }
    }
    return std::all_of(required_->begin(), required_->end(), [&](const auto& item) {
        if (incomplete.find(item.first) != incomplete.end()) return false;
        const auto it = totals.find(item.first);
        return it != totals.end() && it->second >= item.second;
    });
}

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
    using flower_place_detail::is_strict_int;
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

Result<std::vector<FlowerTarget>> flower_prepare_resume_checkpoint(
    const std::filesystem::path& checkpoint_path,
    const JsonValue& params,
    const std::vector<FlowerTarget>& targets,
    std::vector<int>& out_confirmed) {
    using flower_place_detail::build_layout_json;
    using flower_place_detail::is_strict_int;
    using flower_place_detail::write_json_atomic;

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

namespace flower_place_detail {

Image FlowerPlacementRunner::wait_for_unhighlighted_cards(Image frame, bool recheck_immediately) {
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

bool FlowerPlacementRunner::page_end(std::pair<int, int> progress, int direction) {
    return (direction < 0) ? (progress.first <= 39) : (progress.second >= 1240);
}

std::optional<Image> FlowerPlacementRunner::wait_for_page(const Image& frame,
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

std::optional<Image> FlowerPlacementRunner::turn_page(const Image& frame, int direction) {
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

std::vector<FlowerStack> FlowerPlacementRunner::page_stacks(const Image& frame) {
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

int FlowerPlacementRunner::search_direction(const Image& frame,
                                            const std::set<std::string>& wanted) const {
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

void FlowerPlacementRunner::visit_pages(Image frame,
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

std::map<std::string, int> FlowerPlacementRunner::read_inventory(
    Image frame,
    const std::map<std::string, int>* required) {
    stack_positions_.clear();
    unreadable_ = 0;
    std::vector<FlowerStack> collected;
    bool found_any = false;
    FlowerInventoryEarlyStopTracker early_stop(required);
    visit_pages(std::move(frame), {}, [&](const Image& page) -> bool {
        auto cards = (required != nullptr) ? page_stacks(page) : vision_.stacks(page.view());
        if (required == nullptr) {
            unreadable_ += vision_.unidentified_cards();
        }
        const bool satisfied = early_stop.observe_page(cards);
        for (auto& st : cards) {
            if (!st.count || *st.count <= 0) {
                ++unreadable_;
            }
            found_any = true;
            collected.push_back(std::move(st));
        }
        return satisfied;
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

FlowerStack FlowerPlacementRunner::find_stack(
    const std::vector<std::pair<FlowerTarget, Point>>& pending,
    Image frame) {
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

void FlowerPlacementRunner::save_progress(const FlowerTarget* pending_target) {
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

} // namespace flower_place_detail

} // namespace petit
