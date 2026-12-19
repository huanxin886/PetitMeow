#include "petit/task_album_sync.hpp"
#include "../task_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <unordered_set>

#include "petit/common/runtime/telemetry.hpp"
#include "petit/json_lite.hpp"
#include "petit/resource_resolver.hpp"

namespace petit {

namespace {

struct SpeedProfile {
    int swipe_ms;
    double settle_s;
    double swipe_dist_720;
};

constexpr std::array<SpeedProfile, 4> kSpeedProfiles = {{
    {650, 0.90, 176.0},
    {500, 0.65, 176.0},
    {350, 0.42, 148.0},
    {220, 0.24, 112.0},
}};

constexpr double kStableDeltaThreshold = 2.5;
constexpr double kMinNameOcrScore = 0.55;
constexpr double kSettlePollIntervalS = 0.15;
constexpr int kMaxSettlePolls = 3;
constexpr int kMaxScrollTopSwipes = 3;

std::string join_delim(const std::vector<std::string>& items, char delim) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out.push_back(delim);
        out += items[i];
    }
    return out;
}

bool is_valid_category(std::string_view cat) {
    return cat == "fish" || cat == "insect" || cat == "shore";
}

bool has_reward_popup_text(const std::vector<OcrHit>& hits) {
    for (const auto& h : hits) {
        if (h.text.find("恭喜获得") != std::string::npos ||
            h.text.find("恭喜獲得") != std::string::npos ||
            h.text.find("点击空白") != std::string::npos ||
            h.text.find("點擊空白") != std::string::npos ||
            h.text.find("领取奖励") != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool is_creature_album_page(TaskContext& ctx, const ImageView& fv) {
    if (fv.empty() || !ctx.ocr || !ctx.mapper) return false;
    const Rect sub_header_roi = detail::map_720(*ctx.mapper, 70, 15, 220, 75);
    if (detail::find_ocr_roi(ctx, fv, sub_header_roi, {"生物"}).has_value()) {
        return true;
    }
    const Rect tabs_roi = detail::map_720(*ctx.mapper, 520, 15, 240, 60);
    return detail::find_ocr_roi(ctx, fv, tabs_roi, {"水生", "陆地", "海岸"}).has_value();
}

// 入口确认与自动导航：已在生物图鉴页直接放行；在万象收藏主桌点「生物」；否则开手机点「万象收藏」再进「生物」。
bool ensure_creature_album_page(TaskContext& ctx) {
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) return false;
    if (is_creature_album_page(ctx, cap.value.view())) return true;

    const Rect home_creature_roi = detail::map_720(*ctx.mapper, 460, 440, 280, 160);
    auto try_enter_creature_from_home = [&](const ImageView& fv) -> bool {
        const auto hit = detail::find_ocr_roi(ctx, fv, home_creature_roi, {"生物"});
        if (!hit.has_value()) return false;
        const Point pt = !hit->box.empty() ? hit->box.center() : album_creature_card_point(*ctx.mapper);
        (void)ctx.touch->click(pt.x, pt.y);
        ctx.clock->sleep_s(0.75);
        auto verify = ctx.frames->capture();
        return verify.ok() && !verify.value.empty() && is_creature_album_page(ctx, verify.value.view());
    };

    if (try_enter_creature_from_home(cap.value.view())) return true;

    if (detail::open_phone_menu(ctx)) {
        auto pc = ctx.frames->capture();
        if (pc.ok() && !pc.value.empty()) {
            const auto app = detail::find_ocr_roi(ctx, pc.value.view(), ctx.mapper->roi("phone_apps"), {"万象收藏"});
            if (app.has_value()) {
                const Point app_pt = !app->box.empty() ? app->box.center() : album_creature_card_point(*ctx.mapper);
                (void)ctx.touch->click(app_pt.x, app_pt.y);
                ctx.clock->sleep_s(0.85);
                auto home_cap = ctx.frames->capture();
                if (home_cap.ok() && !home_cap.value.empty()) {
                    if (is_creature_album_page(ctx, home_cap.value.view())) return true;
                    if (try_enter_creature_from_home(home_cap.value.view())) return true;
                    // 万象收藏主桌 OCR 偶发漏字时回退点击「生物」锚点并复核标题
                    const Point fallback_pt = album_creature_card_point(*ctx.mapper);
                    (void)ctx.touch->click(fallback_pt.x, fallback_pt.y);
                    ctx.clock->sleep_s(0.75);
                    auto verify = ctx.frames->capture();
                    return verify.ok() && !verify.value.empty() && is_creature_album_page(ctx, verify.value.view());
                }
            }
        }
    }
    return false;
}

// 切换大类后先回顶，确保从顶部第 0 页起扫；若相邻帧已静止立即提前结束。
void scroll_category_to_top(TaskContext& ctx) {
    const auto [from_pt, to_pt] = album_scroll_top_points(*ctx.mapper);
    Image prev;
    if (auto init = ctx.frames->capture(); init.ok() && !init.value.empty()) {
        prev = std::move(init.value);
    }
    for (int i = 0; i < kMaxScrollTopSwipes && !ctx.should_stop(); ++i) {
        (void)ctx.touch->swipe(from_pt.x, from_pt.y, to_pt.x, to_pt.y, 280);
        ctx.clock->sleep_s(0.25);
        auto curr = ctx.frames->capture();
        if (!curr.ok() || curr.value.empty()) break;
        if (!prev.empty() && album_grid_frame_delta(prev.view(), curr.value.view()) < kStableDeltaThreshold) {
            break;
        }
        prev = std::move(curr.value);
    }
}

// 翻页后轮询直到网格画面静止，若惯性持续滑动则自动降速一档防跳页。
bool wait_until_grid_settled(TaskContext& ctx, double initial_settle_s, int& current_speed) {
    ctx.clock->sleep_s(initial_settle_s);
    auto a = ctx.frames->capture();
    if (!a.ok() || a.value.empty()) return false;
    Image prev = std::move(a.value);
    for (int poll = 0; poll < kMaxSettlePolls && !ctx.should_stop(); ++poll) {
        ctx.clock->sleep_s(kSettlePollIntervalS);
        auto b = ctx.frames->capture();
        if (!b.ok() || b.value.empty()) return false;
        const double delta = album_grid_frame_delta(prev.view(), b.value.view());
        if (delta < kStableDeltaThreshold) {
            return true;
        }
        prev = std::move(b.value);
    }
    if (current_speed > 0) {
        --current_speed;
    }
    return false;
}

void emit_album_progress(TaskContext& ctx,
                         std::string_view category,
                         int page_index,
                         const std::vector<std::string>& page_names) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string("album_sync_progress"));
    obj.set("category", std::string(category));
    obj.set("page", std::to_string(page_index));
    obj.set("names", join_delim(page_names, '|'));
    common::ProtocolEmitter([&ctx](std::string_view line) { ctx.emit_log(line); }).emit_metric_json(obj);
}

void emit_album_done(TaskContext& ctx,
                     const std::vector<std::string>& all_names,
                     const std::vector<std::string>& scanned_categories,
                     bool overwrite) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string("album_sync_done"));
    obj.set("names", join_delim(all_names, '|'));
    obj.set("categories", join_delim(scanned_categories, ','));
    obj.set("overwrite", overwrite);
    obj.set("total_matched", static_cast<double>(all_names.size()));
    common::ProtocolEmitter([&ctx](std::string_view line) { ctx.emit_log(line); }).emit_metric_json(obj);
}

} // namespace

AlbumSyncConfig AlbumSyncConfig::from_json(std::string_view json_text) {
    AlbumSyncConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& root = parsed.value;

    if (const auto* sp = root.find("speed"); sp && sp->is_number()) {
        cfg.speed = std::clamp(static_cast<int>(std::lround(sp->as_double())), 0, 3);
    }
    if (const auto* mp = root.find("max_pages_per_category"); mp && mp->is_number()) {
        cfg.max_pages_per_category = std::clamp(static_cast<int>(std::lround(mp->as_double())), 1, 60);
    }
    if (const auto* br = root.find("boundary_repeats"); br && br->is_number()) {
        cfg.boundary_repeats = std::clamp(static_cast<int>(std::lround(br->as_double())), 1, 5);
    }
    if (const auto* ov = root.find("overwrite"); ov && ov->is_bool()) {
        cfg.overwrite = ov->as_bool();
    }
    if (const auto* rc = root.find("resume_category"); rc && rc->is_string()) {
        if (is_valid_category(rc->as_string())) {
            cfg.resume_category = rc->as_string();
        }
    }
    if (const auto* rp = root.find("resume_page"); rp && rp->is_number()) {
        cfg.resume_page = std::max(0, static_cast<int>(std::lround(rp->as_double())));
    }
    if (const auto* ve = root.find("verify_entry"); ve && ve->is_bool()) {
        cfg.verify_entry = ve->as_bool();
    }

    if (const auto* cats = root.find("categories")) {
        std::vector<std::string> picked;
        if (cats->is_array()) {
            for (const auto& el : cats->as_array()) {
                if (el.is_string() && is_valid_category(el.as_string())) {
                    picked.push_back(el.as_string());
                }
            }
        } else if (cats->is_string()) {
            const std::string& raw = cats->as_string();
            if (raw != "all" && !raw.empty()) {
                std::size_t start = 0;
                while (start <= raw.size()) {
                    const std::size_t comma = raw.find(',', start);
                    const std::string token = (comma == std::string::npos)
                                                  ? raw.substr(start)
                                                  : raw.substr(start, comma - start);
                    if (is_valid_category(token)) {
                        picked.push_back(token);
                    }
                    if (comma == std::string::npos) break;
                    start = comma + 1;
                }
            }
        }
        if (!picked.empty()) {
            cfg.categories = std::move(picked);
        }
    }
    return cfg;
}

Point album_category_tab_point(const CoordMapper& mapper, std::string_view category) {
    // 对齐上游 1280x720 顶部大类标签：水生(582, 44) / 陆地(640, 44) / 海岸(696, 44)
    double dx = 0.0;
    if (category == "fish") dx = -58.0;
    else if (category == "shore") dx = 56.0;
    return mapper.map_point(PointSpec{Anchor::TopCenter, dx, 44.0});
}

Rect album_grid_ocr_roi(const CoordMapper& mapper) {
    // 1280x720 基准网格内容区 (90, 100, 1100, 510)，经中心锚点映射
    return mapper.map_roi(RoiSpec{Anchor::Center, -550.0, -260.0, 1100.0, 510.0})
        .clamped(mapper.frame_width(), mapper.frame_height());
}

Point album_reward_dismiss_point(const CoordMapper& mapper) {
    return mapper.map_point(PointSpec{Anchor::BottomCenter, 0.0, -64.0});
}

Point album_creature_card_point(const CoordMapper& mapper) {
    // 1280x720 万象收藏主桌「生物」入口卡片中心 (602, 522)
    return mapper.map_point(PointSpec{Anchor::Center, -38.0, 162.0});
}

std::pair<Point, Point> album_swipe_down_points(const CoordMapper& mapper, double dist_720) {
    // 对齐上游 album_sync.py 右侧面板安全滑区：x=810 (+170)，y=450 (+90) -> 450-dist
    const Point from_pt = mapper.map_point(PointSpec{Anchor::Center, 170.0, 90.0});
    const Point to_pt = mapper.map_point(PointSpec{Anchor::Center, 170.0, 90.0 - dist_720});
    return {from_pt, to_pt};
}

std::pair<Point, Point> album_scroll_top_points(const CoordMapper& mapper) {
    // 对齐上游 album_sync.py 回顶手势：x=810 (+170)，y=200 (-160) -> 515 (+155)
    const Point from_pt = mapper.map_point(PointSpec{Anchor::Center, 170.0, -160.0});
    const Point to_pt = mapper.map_point(PointSpec{Anchor::Center, 170.0, 155.0});
    return {from_pt, to_pt};
}

double album_grid_frame_delta(const ImageView& prev_bgr, const ImageView& curr_bgr) {
    if (prev_bgr.empty() || curr_bgr.empty()) return 255.0;
    if (prev_bgr.width() != curr_bgr.width() || prev_bgr.height() != curr_bgr.height()) return 255.0;
    if (prev_bgr.channels() < 3 || curr_bgr.channels() < 3) return 255.0;

    const int w = prev_bgr.width();
    const int h = prev_bgr.height();
    const int x0 = std::clamp(w * 7 / 100, 0, w - 1);
    const int x1 = std::clamp(w * 92 / 100, x0 + 1, w);
    const int y0 = std::clamp(h * 14 / 100, 0, h - 1);
    const int y1 = std::clamp(h * 85 / 100, y0 + 1, h);

    double sum = 0.0;
    int count = 0;
    for (int y = y0; y < y1; y += 6) {
        for (int x = x0; x < x1; x += 6) {
            const auto* p1 = prev_bgr.ptr(x, y);
            const auto* p2 = curr_bgr.ptr(x, y);
            // 取绿通道亮度差，与上游 difference() 对齐且开销极低
            sum += std::abs(static_cast<int>(p1[1]) - static_cast<int>(p2[1]));
            ++count;
        }
    }
    return (count > 0) ? (sum / count) : 255.0;
}

AlbumSyncResult run_album_sync(TaskContext& ctx,
                               const AlbumSyncConfig& cfg,
                               const HarvestCatalog* injected_catalog) {
    AlbumSyncResult res{};
    if (ctx.frames == nullptr || ctx.ocr == nullptr || ctx.mapper == nullptr ||
        ctx.touch == nullptr || ctx.clock == nullptr) {
        res.message = "图鉴同步上下文不完整";
        return res;
    }

    HarvestCatalog local_catalog;
    const HarvestCatalog* catalog = injected_catalog;
    if (catalog == nullptr && ctx.resolver != nullptr) {
        if (local_catalog.load_default(*ctx.resolver).ok() && !local_catalog.empty()) {
            catalog = &local_catalog;
        }
    }

    if (cfg.verify_entry && !ensure_creature_album_page(ctx)) {
        res.ok = false;
        res.message = "未能进入万象收藏-生物图鉴页，请确认已处于主世界或生物图鉴界面";
        return res;
    }

    int current_speed = std::clamp(cfg.speed, 0, 3);
    std::unordered_set<std::string> seen_names;
    bool skipping_resume = !cfg.resume_category.empty();

    for (const std::string& cat : cfg.categories) {
        if (ctx.should_stop()) {
            res.stopped = true;
            break;
        }
        if (skipping_resume) {
            if (cat == cfg.resume_category) {
                skipping_resume = false;
            } else {
                continue;
            }
        }

        // 切换大类顶栏标签（全部走 CoordMapper 锚点）
        const Point tab_pt = album_category_tab_point(*ctx.mapper, cat);
        (void)ctx.touch->click(tab_pt.x, tab_pt.y);
        ctx.clock->sleep_s(0.45);
        ++res.categories_scanned;
        res.scanned_categories.push_back(cat);

        // 始终先回顶，确保断点续扫时按页数快进起点确定（不因上次停留位置叠加翻页导致漏页）
        scroll_category_to_top(ctx);

        Image prev_frame;
        int stable_streak = 0;

        for (int page = 0; page < cfg.max_pages_per_category; ++page) {
            if (ctx.should_stop()) {
                res.stopped = true;
                break;
            }

            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                res.message = "截屏失败";
                return res;
            }
            const ImageView fv = cap.value.view();
            const Rect grid_roi = album_grid_ocr_roi(*ctx.mapper);
            const auto hits = ctx.ocr->recognize(fv, grid_roi);

            // 若遇到收藏奖励弹窗，自动安全关闭并重扫本页
            if (has_reward_popup_text(hits)) {
                const Point dismiss_pt = album_reward_dismiss_point(*ctx.mapper);
                (void)ctx.touch->click(dismiss_pt.x, dismiss_pt.y);
                ++res.popups_dismissed;
                ctx.clock->sleep_s(0.35);
                continue;
            }

            // 断点续扫：如果指定了 resume_page，跳过前置页的 OCR 上报仅推进翻页
            std::vector<std::string> page_names;
            const bool should_record = !(cat == cfg.resume_category && page < cfg.resume_page);
            if (should_record) {
                for (const auto& h : hits) {
                    if (h.text.empty() || h.score < kMinNameOcrScore) continue;
                    std::string resolved;
                    if (catalog != nullptr && !catalog->empty()) {
                        const auto m = catalog->match(h.text, cat);
                        if (m.matched) {
                            resolved = m.canonical_name;
                        }
                    } else {
                        resolved = h.text;
                    }
                    if (!resolved.empty() && seen_names.insert(resolved).second) {
                        page_names.push_back(resolved);
                        res.collected_names.push_back(resolved);
                    }
                }
                emit_album_progress(ctx, cat, page, page_names);
                ++res.pages_scanned;
            }

            // 相邻帧变化极小视为已触底
            if (!prev_frame.empty()) {
                const double delta = album_grid_frame_delta(prev_frame.view(), fv);
                if (delta < kStableDeltaThreshold) {
                    ++stable_streak;
                    if (stable_streak >= cfg.boundary_repeats) {
                        break;
                    }
                } else {
                    stable_streak = 0;
                }
            }
            prev_frame = std::move(cap.value);

            // 右侧面板向下翻页（手势向上滑）+ 惯性静止轮询（不稳自动降速）
            const auto& prof = kSpeedProfiles[static_cast<std::size_t>(std::clamp(current_speed, 0, 3))];
            const auto [p_from, p_to] = album_swipe_down_points(*ctx.mapper, prof.swipe_dist_720);
            (void)ctx.touch->swipe(p_from.x, p_from.y, p_to.x, p_to.y, prof.swipe_ms);
            (void)wait_until_grid_settled(ctx, prof.settle_s, current_speed);
        }
    }

    if (!res.stopped) {
        emit_album_done(ctx, res.collected_names, res.scanned_categories, cfg.overwrite);
        res.ok = true;
        res.message = "图鉴同步完成（大类 " + std::to_string(res.categories_scanned) +
                      "，翻页 " + std::to_string(res.pages_scanned) +
                      "，识别已收集 " + std::to_string(res.collected_names.size()) + " 种）";
    } else {
        res.ok = false;
        res.message = "图鉴同步已手动停止（已保存断点进度，累计 " +
                      std::to_string(res.collected_names.size()) + " 种）";
    }
    return res;
}

} // namespace petit
