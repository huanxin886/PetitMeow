#include "flower_placement_internal.hpp"
#include "../task_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace petit {

namespace flower_place_detail {

PlacementFailure::~PlacementFailure() noexcept = default;
PlacementStopped::~PlacementStopped() noexcept = default;

FlowerPlacementRunner::FlowerPlacementRunner(TaskContext& ctx, const std::filesystem::path& data_dir)
    : ctx_(ctx), data_dir_(data_dir) {}

FlowerPlacementResult FlowerPlacementRunner::run(const JsonValue& params) {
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

void FlowerPlacementRunner::log(std::string_view msg) const {
    ctx_.emit_log(std::string("【自动摆阵】") + std::string(msg));
}

void FlowerPlacementRunner::check_stop(const char* msg) const {
    if (ctx_.should_stop()) {
        throw PlacementStopped(msg);
    }
}

void FlowerPlacementRunner::sleep_s(double sec) const {
    if (sec <= 0.0) return;
    check_stop();
    if (ctx_.clock != nullptr) {
        ctx_.clock->sleep_s(sec);
    }
    check_stop();
}

Point FlowerPlacementRunner::to_phys(Point ref_pt) const {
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

Image FlowerPlacementRunner::capture_norm() {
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

void FlowerPlacementRunner::click_pt(Point pt, double post_delay) {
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

void FlowerPlacementRunner::swipe_pts(Point from, Point to, int duration_ms, int contact, double post_delay) {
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

void FlowerPlacementRunner::move_held(Point pt, double delay) {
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

Image FlowerPlacementRunner::park() {
    sleep_s(0.12);
    return capture_norm();
}

std::optional<FlowerGrid> FlowerPlacementRunner::detect_grid(const Image& frame, Point cursor) const {
    return flower_grid_near(frame.view(), cursor, vision_.sy(), vision_.sx());
}

Point FlowerPlacementRunner::wait_camera_icon(std::string_view name, const char* err) {
    for (int attempt = 0; attempt < 6; ++attempt) {
        if (attempt > 0) sleep_s(0.2);
        const Image frame = capture_norm();
        auto pt = vision_.button(frame.view(), name);
        if (pt && (name != "brush" || vision_.button(frame.view(), "plant"))) {
            return *pt;
        }
        if (pt && name == "brush" && vision_.menu_stage(frame.view()) == std::optional<std::string>("raised")) {
            auto [_, collapsed] = collapse_raised_bar(frame.clone());
            const auto after_pt = vision_.button(collapsed.view(), name);
            if (after_pt && vision_.button(collapsed.view(), "plant")) {
                return *after_pt;
            }
        }
    }
    throw PlacementFailure(err);
}

void FlowerPlacementRunner::reset_heading() {
    log("正在通过画笔回正镜头。");
    const Point brush = wait_camera_icon("brush", "未识别到左上角的画笔或「物品」底栏，无法回正镜头。");
    click_pt(brush);
    const Point moon = wait_camera_icon("moon", "未识别到月亮图标，请返回「物品」后重试。");
    click_pt(moon);
}

void FlowerPlacementRunner::attach_neural_flower_vision(const ResourceResolver& resolver) {
    if (ctx_.coastal_ai == nullptr) {
        return;
    }
    const BackpackItemRecognizer* rec = ctx_.coastal_ai->resolve_backpack_item_recognizer(&resolver);
    if (rec == nullptr || !rec->ready()) {
        return;
    }
    // 只要 backpack_item 常驻视觉识别器与 flower_dock_bank.bin（2*N 对齐校验）均就绪即启用快路径；
    // 其余情形保持 item_recognizer_=nullptr，零开销运行原版 icons.npy 匹配。
    if (vision_.load_flower_bank(resolver)) {
        vision_.set_item_recognizer(rec);
        PETIT_DBG_LOG(ctx_, "[FLOWER_PLACE] neural flower_dock_bank enabled ep=" +
                                std::string(active_ep_to_string(rec->active_ep())) +
                                " classes=" + std::to_string(vision_.flower_bank().num_classes()));
    } else {
        vision_.set_item_recognizer(nullptr);
    }
}

bool FlowerPlacementRunner::load_vision_from_resolver(const ResourceResolver& resolver,
                                                      double sy,
                                                      double sx) {
    vision_ = FlowerVision(sy, sx);
    if (!vision_.load_from_resolver(resolver)) {
        return false;
    }
    attach_neural_flower_vision(resolver);
    return true;
}

Image FlowerPlacementRunner::open_flowers_for_test(Image frame, bool do_reset_heading) {
    return open_flowers(std::move(frame), do_reset_heading);
}

void FlowerPlacementRunner::prepare_camera_for_test() {
    prepare_camera();
}

std::pair<std::string, Image> FlowerPlacementRunner::current_menu(
    std::span<const std::string_view> expected) {
    static constexpr std::array<std::string_view, 3> kAllStages = {"items", "plants", "flowers"};
    const std::span<const std::string_view> target_stages =
        expected.empty() ? std::span<const std::string_view>(kAllStages) : expected;
    auto in_expected = [&](const std::optional<std::string>& st) -> bool {
        if (!st) return false;
        for (std::string_view e : target_stages) {
            if (*st == e) return true;
        }
        return false;
    };
    // 慢速切换时菜单仍可能停留在点击前的旧页签；最多再等两拍确认过渡，不立即重复点击（#1508）。
    Image frame = park();
    auto stage = vision_.menu_stage(frame.view());
    for (int i = 0; i < 2; ++i) {
        if (in_expected(stage)) {
            break;
        }
        sleep_s(0.25);
        frame = capture_norm();
        stage = vision_.menu_stage(frame.view());
    }
    if (!stage) {
        throw PlacementFailure("无法确认当前步骤，请展开星球建设的「物品」底栏。");
    }
    return {*stage, std::move(frame)};
}

std::pair<std::string, Image> FlowerPlacementRunner::collapse_raised_bar(Image frame) {
    static constexpr std::array<std::string_view, 3> kExpected = {"items", "plants", "flowers"};
    auto in_expected = [&](std::string_view cur) -> bool {
        for (std::string_view e : kExpected) {
            if (cur == e) return true;
        }
        return false;
    };

    log("检测到「物品」底栏已拉高展开，正在收起为单行。");
    for (int attempt = 0; attempt <= kFlowerMaxTabRetries; ++attempt) {
        check_stop("已停止收起底栏。");
        const auto point = vision_.collapse_button(frame.view());
        if (!point) {
            throw PlacementFailure(
                "检测到「物品」底栏已拉高展开，但未识别到右侧收起按钮，请先手动收起底栏恢复单行后重试。");
        }
        if (attempt > 0) {
            log("底栏仍处于拉高状态，正在重试收起（" + std::to_string(attempt) + "/" +
                std::to_string(kFlowerMaxTabRetries) + "）。");
        }
        click_pt(*point);
        auto [current, next_frame] = current_menu(kExpected);
        if (in_expected(current)) {
            return {std::move(current), std::move(next_frame)};
        }
        if (current != "raised") {
            break;
        }
        frame = std::move(next_frame);
    }
    throw PlacementFailure("检测到「物品」底栏已拉高展开，未能自动收起，请先点击底栏右侧收起按钮恢复单行后重试。");
}

std::pair<std::string, Image> FlowerPlacementRunner::open_next_tab(const std::string& stage, Image frame) {
    static constexpr std::array<std::string_view, 2> kAfterItems = {"plants", "flowers"};
    static constexpr std::array<std::string_view, 1> kAfterPlants = {"flowers"};
    const bool from_items = (stage == "items");
    const std::string_view button = from_items ? "plant" : "flower";
    const std::string label = from_items ? "「植物」" : "花卉栏";
    const std::span<const std::string_view> expected =
        from_items ? std::span<const std::string_view>(kAfterItems)
                   : std::span<const std::string_view>(kAfterPlants);

    auto in_expected = [&](std::string_view cur) -> bool {
        for (std::string_view e : expected) {
            if (cur == e) return true;
        }
        return false;
    };

    log("正在打开" + label + "。");
    for (int attempt = 0; attempt <= kFlowerMaxTabRetries; ++attempt) {
        check_stop("已停止打开花卉栏。");
        // 第二排页签展开后按钮位置会移动，严禁复用前一次识别到的旧坐标（#1508）。
        const auto point = vision_.button(frame.view(), button);
        if (!point) {
            throw PlacementFailure("未识别到" + label + "按钮，请检查游戏界面。");
        }
        if (attempt > 0) {
            log("仍在原分类，正在重试打开" + label + "（" + std::to_string(attempt) + "/" +
                std::to_string(kFlowerMaxTabRetries) + "）。");
        }
        click_pt(*point);
        auto [current, next_frame] = current_menu(expected);
        if (in_expected(current)) {
            return {std::move(current), std::move(next_frame)};
        }
        if (current != stage) {
            break;
        }
        frame = std::move(next_frame);
    }
    throw PlacementFailure("未能打开" + label + "，请检查游戏界面后重试。");
}

Image FlowerPlacementRunner::return_to_items(Image frame) {
    auto in_items = [&](const Image& cur) {
        return vision_.button(cur.view(), "items").has_value() ||
               vision_.button(cur.view(), "brush").has_value() ||
               vision_.button(cur.view(), "plant").has_value() ||
               vision_.menu_stage(cur.view()) == std::optional<std::string>("raised");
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

Image FlowerPlacementRunner::open_flowers(Image frame, bool do_reset_heading) {
    if (!vision_.button(frame.view(), "plant") && !vision_.button(frame.view(), "selector")) {
        throw PlacementFailure("未识别到星球建设界面，请先进入星球建设后重试。");
    }
    frame = return_to_items(std::move(frame));
    if (do_reset_heading) {
        if (vision_.menu_stage(frame.view()) == std::optional<std::string>("raised")) {
            auto [_, collapsed] = collapse_raised_bar(std::move(frame));
            frame = std::move(collapsed);
        }
        reset_heading();
    }
    static constexpr std::array<std::string_view, 4> kOpenStages = {"raised", "items", "plants", "flowers"};
    auto [stage, cur] = current_menu(kOpenStages);
    while (stage != "flowers") {
        if (stage == "raised") {
            std::tie(stage, cur) = collapse_raised_bar(std::move(cur));
        } else {
            std::tie(stage, cur) = open_next_tab(stage, std::move(cur));
        }
    }
    log("已确认花卉栏。");
    return cur;
}

void FlowerPlacementRunner::check_bar(const Image& frame) const {
    if (!vision_.flowers_open(frame.view()) || !vision_.button(frame.view(), "plant")) {
        throw PlacementFailure("未确认花卉栏，可能有拖放冲突。请检查游戏画面，未继续操作。");
    }
}

void FlowerPlacementRunner::check_camera(const Image& frame) const {
    if (!map_frame_.empty() && flower_camera_moved(map_frame_.view(), frame.view())) {
        throw PlacementFailure("检测到镜头移动，原格位已失效。请重新定位后再摆放。");
    }
}

void FlowerPlacementRunner::confirm_level_ten(Point selector) {
    // PR #1793：切层滑动后右侧层数选单可能仍在收起/淡入，按新鲜帧最多重试 6 次而不重复滑动。
    Image frame = park();
    std::optional<double> best_score;
    double best_rejected = -1.0;
    for (int attempt = 0; attempt < kFlowerMaxLevelConfirmAttempts; ++attempt) {
        if (attempt > 0) {
            sleep_s(0.2);
            frame = capture_norm();
        }
        if (vision_.button(frame.view(), "ten")) {
            return;
        }
        const auto& scores = vision_.last_ten_scores();
        double top = -1.0;
        bool has_eligible = false;
        double rej = -1.0;
        for (const auto& [k, v] : scores) {
            if (k == "bright_bg_digits_rejected") {
                rej = v;
            } else {
                if (!has_eligible || v > top) {
                    top = v;
                    has_eligible = true;
                }
            }
        }
        if (has_eligible && (!best_score || top > *best_score)) {
            best_score = top;
        }
        if (rej > best_rejected) {
            best_rejected = rej;
        }
    }
    PETIT_DBG_LOG(ctx_, "[FLOWER_PLACE] level_ten_confirm_failed attempts=" +
                            std::to_string(kFlowerMaxLevelConfirmAttempts) +
                            " selector=(" + std::to_string(selector.x) + "," + std::to_string(selector.y) + ")" +
                            " best_score=" + (best_score ? std::to_string(*best_score) : std::string("none")) +
                            " rejected=" + std::to_string(best_rejected));
    throw PlacementFailure("未确认已切到 10 层，请检查右侧层数后重试。");
}

void FlowerPlacementRunner::prepare_camera() {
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
        confirm_level_ten(*selector);
        PETIT_DBG_LOG(ctx_, "[FLOWER_PLACE] layer_switched_to_10");
    }
    for (int i = 0; i < 2; ++i) {
        log("正在将镜头调到俯视，下拖 " + std::to_string(i + 1) + "/2。");
        swipe_pts(Point{640, 160}, Point{640, 596}, 550, 0, 0.35);
    }
}

void FlowerPlacementRunner::skip_target(const FlowerTarget& target) {
    skipped_.push_back(target);
    log(target.label() + "有障碍物，跳过" + target.name + "。");
}

bool FlowerPlacementRunner::place_one(const FlowerTarget& target, Point pos, FlowerStack source) {
    PETIT_OP_SPAN(common::OpCategory::Action, "place_flower");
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
            PETIT_DBG_LOG(ctx_, "[FLOWER_PLACE] preview_hit retry=" + std::to_string(retry) +
                                    " blocked=" + std::to_string(preview->blocked ? 1 : 0) +
                                    " pt=(" + std::to_string(preview->center.x) + "," +
                                    std::to_string(preview->center.y) + ")");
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
    Image after = park();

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
            PETIT_DBG_LOG(ctx_, "[FLOWER_PLACE] confirmed placed=" + std::to_string(placed_) +
                                    " remain=" + std::to_string(count_val) +
                                    " attempt=" + std::to_string(attempt + 1));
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

std::string FlowerPlacementRunner::format_progress() const {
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

void FlowerPlacementRunner::run_impl(const JsonValue& params, FlowerPlacementResult& res) {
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

    if (ctx_.resolver == nullptr || !load_vision_from_resolver(*ctx_.resolver)) {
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

    prepare_camera();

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
        PETIT_OP_ROUND(ctx_);
        Image base = park();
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

} // namespace flower_place_detail

FlowerPlacementResult run_flower_placement(TaskContext& ctx,
                                           std::string_view params_json,
                                           const std::filesystem::path& data_dir_override) {
    const auto parsed = parse_json(params_json.empty() ? "{}" : params_json);
    if (!parsed.ok() || !parsed.value.is_object()) {
        FlowerPlacementResult res{};
        res.ok = false;
        res.message = "已停止。摆阵参数 JSON 格式无效。";
        ctx.emit_log("【自动摆阵】" + res.message);
        return res;
    }

    // 兼容 UI 经由 FlowerPlacement_PlanJson 下发的 plan_json 字符串，同时尊重顶层显式 mode 覆写。
    JsonValue effective_params = parsed.value;
    std::string explicit_mode;
    if (const auto* mv = parsed.value.find("mode"); mv != nullptr && mv->is_string()) {
        explicit_mode = common::to_lower_ascii(common::trim_ascii(mv->as_string()));
    }
    if (const auto* pj = parsed.value.find("plan_json"); pj != nullptr && pj->is_string()) {
        const std::string raw_plan = common::trim_ascii(pj->as_string());
        if (!raw_plan.empty()) {
            const auto nested = parse_json(raw_plan);
            if (!nested.ok() || !nested.value.is_object()) {
                FlowerPlacementResult res{};
                res.ok = false;
                res.message = "已停止。摆阵方案 plan_json 格式无效，需为包含 rows/cols/cells 的 JSON 对象。";
                ctx.emit_log("【自动摆阵】" + res.message);
                return res;
            }
            for (const auto& [k, v] : nested.value.as_object()) {
                if (k == "mode" && !explicit_mode.empty()) {
                    continue;
                }
                effective_params.set(k, v);
            }
        }
    }

    const std::string final_mode = [&]() {
        if (const auto* mv = effective_params.find("mode"); mv != nullptr && mv->is_string()) {
            return common::to_lower_ascii(common::trim_ascii(mv->as_string()));
        }
        return std::string("place");
    }();
    if (final_mode != "scan" && effective_params.find("cells") == nullptr &&
        effective_params.find("rows") == nullptr) {
        FlowerPlacementResult res{};
        res.ok = false;
        res.message = "已停止。当前为自动摆阵放置模式但未提供摆阵方案 JSON，请先在选项 FlowerPlacement_PlanJson 中填写方案或通过花朵工具下发，亦可将模式切换为「扫描库存(scan)」。";
        ctx.emit_log("【自动摆阵】" + res.message);
        return res;
    }

    std::filesystem::path data_dir = data_dir_override;
    if (data_dir.empty() && ctx.resolver != nullptr) {
        data_dir = ctx.resolver->overrides_root();
    }
    flower_place_detail::FlowerPlacementRunner runner(ctx, data_dir);
    return runner.run(effective_params);
}

} // namespace petit
