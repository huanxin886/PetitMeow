#include "petit/task_album_sync.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <unordered_set>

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

std::string join_pipe(const std::vector<std::string>& items) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out.push_back('|');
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

void emit_album_progress(TaskContext& ctx,
                         std::string_view category,
                         int page_index,
                         const std::vector<std::string>& page_names) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string("album_sync_progress"));
    obj.set("category", std::string(category));
    obj.set("page", std::to_string(page_index));
    obj.set("names", join_pipe(page_names));
    ctx.emit_log(std::string("@@PETIT:METRIC@@ ") + obj.dump());
}

void emit_album_done(TaskContext& ctx,
                     const std::vector<std::string>& all_names,
                     bool overwrite) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string("album_sync_done"));
    obj.set("names", join_pipe(all_names));
    obj.set("overwrite", overwrite);
    obj.set("total_matched", static_cast<double>(all_names.size()));
    ctx.emit_log(std::string("@@PETIT:METRIC@@ ") + obj.dump());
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

    const auto& prof = kSpeedProfiles[static_cast<std::size_t>(std::clamp(cfg.speed, 0, 3))];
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

            // 向下翻页（手势向上滑）
            const double half_d = prof.swipe_dist_720 * 0.5;
            const Point p_from = ctx.mapper->map_point(PointSpec{Anchor::Center, 0.0, half_d});
            const Point p_to = ctx.mapper->map_point(PointSpec{Anchor::Center, 0.0, -half_d});
            (void)ctx.touch->swipe(p_from.x, p_from.y, p_to.x, p_to.y, prof.swipe_ms);
            ctx.clock->sleep_s(prof.settle_s);
        }
    }

    if (!res.stopped) {
        emit_album_done(ctx, res.collected_names, cfg.overwrite);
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
