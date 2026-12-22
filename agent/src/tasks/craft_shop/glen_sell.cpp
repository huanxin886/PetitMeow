#include "petit/glen_sell.hpp"
#include "../task_internal.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "petit/common/text/ascii_str.hpp"
#include "petit/common/vision/color.hpp"
#include "petit/network_recovery.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/shop_craft.hpp"
#include "petit/zh_text.hpp"

namespace petit {

namespace {

constexpr int kMinSliderAdjustSteps = 12;
constexpr int kMaxSliderAdjustStepsCap = 100;

// 严格解析正整数：仅允许可选前导 x/X/× 与空白，随后必须是纯 ASCII [0-9]{1,7}，夹杂任意杂字一律 fail-closed。
std::optional<int> parse_strict_positive_int(std::string_view raw) {
    std::string t = common::trim_ascii(raw);
    if (t.empty()) return std::nullopt;
    if (t[0] == 'x' || t[0] == 'X') {
        t = common::trim_ascii(std::string_view(t).substr(1));
    } else if (t.size() >= 2 && static_cast<unsigned char>(t[0]) == 0xC3u &&
               static_cast<unsigned char>(t[1]) == 0x97u) {
        // UTF-8 乘号 '×'
        t = common::trim_ascii(std::string_view(t).substr(2));
    }
    if (t.empty() || t.size() > 7) return std::nullopt;
    int val = 0;
    for (char ch : t) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        val = val * 10 + (ch - '0');
    }
    return (val > 0) ? std::optional<int>(val) : std::nullopt;
}

// 严格解析滑块数量文案：支持 "selected/total"（如 "1/5"）或纯整数（如 "5"）。
std::optional<GlenSliderQty> parse_slider_fraction_text(std::string_view raw) {
    const std::string t = common::trim_ascii(raw);
    if (t.empty()) return std::nullopt;
    const std::size_t slash = t.find('/');
    if (slash != std::string::npos) {
        if (t.find('/', slash + 1) != std::string::npos) {
            return std::nullopt; // 多个斜杠，拒绝
        }
        const auto left = parse_strict_positive_int(std::string_view(t).substr(0, slash));
        const auto right = parse_strict_positive_int(std::string_view(t).substr(slash + 1));
        if (!left.has_value() || !right.has_value() || *left > *right) {
            return std::nullopt;
        }
        return GlenSliderQty{*left, *right};
    }
    const auto single = parse_strict_positive_int(t);
    if (!single.has_value()) return std::nullopt;
    return GlenSliderQty{*single, *single};
}

bool rect_contains_pt(const Rect& r, Point pt) noexcept {
    return pt.x >= r.x && pt.x < r.right() && pt.y >= r.y && pt.y < r.bottom();
}

Point map_pt_720(const CoordMapper& mapper, double x720, double y720) {
    const Rect r = detail::map_720(mapper, x720, y720, 1.0, 1.0);
    return {r.x, r.y};
}

} // namespace

// ============================================================================
// GlenSellVision
// ============================================================================

Rect GlenSellVision::forbidden_sell_button_roi(const CoordMapper& mapper) {
    return detail::map_720(mapper, kForbiddenSellX720, kForbiddenSellY720,
                           kForbiddenSellW720, kForbiddenSellH720);
}

Rect GlenSellVision::bag_grid_roi(const CoordMapper& mapper) {
    return detail::map_720(mapper, 880.0, 35.0, 315.0, 610.0);
}

Rect GlenSellVision::undonated_badge_roi(const CoordMapper& mapper) {
    return detail::map_720(mapper, 545.0, 80.0, 105.0, 45.0);
}

Rect GlenSellVision::stars_roi(const CoordMapper& mapper) {
    return detail::map_720(mapper, 555.0, 115.0, 60.0, 75.0);
}

Rect GlenSellVision::slider_qty_roi(const CoordMapper& mapper) {
    return detail::map_720(mapper, 625.0, 424.0, 220.0, 48.0);
}

Rect GlenSellVision::bubble_name_roi(const CoordMapper& mapper) {
    return detail::map_720(mapper, 540.0, 120.0, 310.0, 120.0);
}

Point GlenSellVision::slider_minus_point(const CoordMapper& mapper) {
    return map_pt_720(mapper, 623.0, 455.0);
}

Point GlenSellVision::slider_plus_point(const CoordMapper& mapper) {
    return map_pt_720(mapper, 845.0, 455.0);
}

Point GlenSellVision::slider_min_point(const CoordMapper& mapper) {
    return map_pt_720(mapper, 658.0, 480.0);
}

std::vector<Rect> GlenSellVision::compute_grid_slot_rects(const CoordMapper& mapper) {
    const Rect g = bag_grid_roi(mapper);
    std::vector<Rect> rects;
    rects.reserve(kGridCols * kGridVisibleRows);
    const double cell_w = static_cast<double>(g.w) / static_cast<double>(kGridCols);
    const double cell_h = static_cast<double>(g.h) / static_cast<double>(kGridVisibleRows);
    for (int r = 0; r < kGridVisibleRows; ++r) {
        for (int c = 0; c < kGridCols; ++c) {
            Rect cell{};
            cell.x = g.x + static_cast<int>(std::lround(c * cell_w));
            cell.y = g.y + static_cast<int>(std::lround(r * cell_h));
            cell.w = std::max(8, static_cast<int>(std::lround(cell_w)));
            cell.h = std::max(8, static_cast<int>(std::lround(cell_h)));
            rects.push_back(cell);
        }
    }
    return rects;
}

bool GlenSellVision::is_point_in_forbidden_sell_zone(Point pt, const CoordMapper& mapper) {
    return rect_contains_pt(forbidden_sell_button_roi(mapper), pt);
}

bool GlenSellVision::safe_glen_click(TaskContext& ctx, Point pt) {
    if (!ctx.touch || !ctx.mapper) return false;
    if (is_point_in_forbidden_sell_zone(pt, *ctx.mapper)) {
        detail::emit_err(ctx, "安全拦截：禁止点击格连「出售」确认按钮禁区");
        return false;
    }
    return ctx.touch->click(pt.x, pt.y);
}

bool GlenSellVision::safe_glen_swipe(TaskContext& ctx, Point from, Point to, int duration_ms) {
    if (!ctx.touch || !ctx.mapper) return false;
    const Rect f = forbidden_sell_button_roi(*ctx.mapper);
    const Rect padded{f.x - 8, f.y - 8, f.w + 16, f.h + 16};
    for (int i = 0; i <= 16; ++i) {
        const double t = static_cast<double>(i) / 16.0;
        const Point p{
            static_cast<int>(std::lround(from.x + (to.x - from.x) * t)),
            static_cast<int>(std::lround(from.y + (to.y - from.y) * t)),
        };
        if (rect_contains_pt(padded, p)) {
            detail::emit_err(ctx, "安全拦截：滑动轨迹穿越格连「出售」确认按钮禁区");
            return false;
        }
    }
    return ctx.touch->swipe(from.x, from.y, to.x, to.y, duration_ms);
}

Image GlenSellVision::compute_bag_grid_signature(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return Image{};
    const Rect r = bag_grid_roi(mapper).clamped(frame_bgr.width(), frame_bgr.height());
    if (r.w < 8 || r.h < 8) return Image{};
    constexpr int kSigW = 32;
    constexpr int kSigH = 32;
    Image sig(kSigW, kSigH, PixelFormat::Gray8);
    for (int sy = 0; sy < kSigH; ++sy) {
        const int y = r.y + (sy * r.h) / kSigH;
        const std::uint8_t* src_row = frame_bgr.row(y);
        std::uint8_t* dst_row = sig.row(sy);
        for (int sx = 0; sx < kSigW; ++sx) {
            const int x = r.x + (sx * r.w) / kSigW;
            const std::uint8_t* p = src_row + x * frame_bgr.channels();
            const int luma = (29 * p[0] + 150 * p[1] + 77 * p[2]) >> 8;
            dst_row[sx] = static_cast<std::uint8_t>(std::clamp(luma, 0, 255));
        }
    }
    return sig;
}

bool GlenSellVision::is_tile_selected(const ImageView& frame_bgr,
                                      const Rect& tile_box,
                                      const CoordMapper&) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || tile_box.empty()) {
        return false;
    }
    const Rect tb = tile_box.clamped(frame_bgr.width(), frame_bgr.height());
    if (tb.w < 12 || tb.h < 12) return false;

    // 右上角橙色 '-' 徽章 + 左上角深色选中角标双重核验
    const Rect tr = Rect{tb.x + tb.w * 68 / 100, tb.y, tb.w * 32 / 100, tb.h * 32 / 100}
                        .clamped(frame_bgr.width(), frame_bgr.height());
    const Rect tl = Rect{tb.x, tb.y, tb.w * 36 / 100, tb.h * 32 / 100}
                        .clamped(frame_bgr.width(), frame_bgr.height());
    if (tr.empty() || tl.empty()) return false;

    int orange_px = 0;
    for (int y = tr.y; y < tr.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = tr.x; x < tr.right(); ++x) {
            const std::uint8_t* p = row + x * frame_bgr.channels();
            const int b = p[0], g = p[1], r = p[2];
            if (r >= 200 && g >= 90 && g <= 190 && b <= 90 && (r - b) >= 120) {
                ++orange_px;
            }
        }
    }
    const double orange_ratio = static_cast<double>(orange_px) / static_cast<double>(tr.w * tr.h);

    int dark_px = 0;
    for (int y = tl.y; y < tl.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = tl.x; x < tl.right(); ++x) {
            const std::uint8_t* p = row + x * frame_bgr.channels();
            if (p[0] < 90 && p[1] < 90 && p[2] < 90) {
                ++dark_px;
            }
        }
    }
    const double dark_ratio = static_cast<double>(dark_px) / static_cast<double>(tl.w * tl.h);
    return orange_ratio >= 0.12 && dark_ratio >= 0.15;
}

bool GlenSellVision::is_tile_occupied(const ImageView& frame_bgr, const Rect& tile_box) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || tile_box.empty()) {
        return false;
    }
    const Rect inner = Rect{tile_box.x + tile_box.w / 5, tile_box.y + tile_box.h / 5,
                            std::max(4, tile_box.w * 3 / 5), std::max(4, tile_box.h * 3 / 5)}
                           .clamped(frame_bgr.width(), frame_bgr.height());
    if (inner.empty()) return false;
    double sum = 0.0;
    double sum_sq = 0.0;
    const int n = inner.w * inner.h;
    for (int y = inner.y; y < inner.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = inner.x; x < inner.right(); ++x) {
            const std::uint8_t* p = row + x * frame_bgr.channels();
            const double luma = common::luma_rec601(p[0], p[1], p[2]);
            sum += luma;
            sum_sq += luma * luma;
        }
    }
    const double mean = sum / static_cast<double>(n);
    const double var = std::max(0.0, sum_sq / static_cast<double>(n) - mean * mean);
    return std::sqrt(var) >= 8.0;
}

bool GlenSellVision::detect_undonated_badge(const ImageView& frame_bgr,
                                            const std::vector<OcrHit>& bubble_ocr_hits,
                                            const CoordMapper& mapper) {
    for (const auto& h : bubble_ocr_hits) {
        if (zh_text_matches(h.text, "未捐赠")) {
            return true;
        }
    }
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const Rect r = undonated_badge_roi(mapper).clamped(frame_bgr.width(), frame_bgr.height());
    if (r.empty()) return false;

    int green_px = 0;
    for (int y = r.y; y < r.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = r.x; x < r.right(); ++x) {
            const std::uint8_t* p = row + x * frame_bgr.channels();
            const int b = p[0], g = p[1], red = p[2];
            if (g >= 145 && (g - red) >= 35 && (g - b) >= 25) {
                ++green_px;
            }
        }
    }
    return static_cast<double>(green_px) / static_cast<double>(r.w * r.h) >= 0.10;
}

int GlenSellVision::detect_golden_stars(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return 0;
    const Rect r = stars_roi(mapper).clamped(frame_bgr.width(), frame_bgr.height());
    if (r.w < 6 || r.h < 9) return 0;

    // 纵切 3 等分带，统计各带金色星标像素占比（支持 1~3 星垂直/斜向排列）
    int stars = 0;
    for (int band = 0; band < 3; ++band) {
        const int y0 = r.y + (r.h * band) / 3;
        const int y1 = r.y + (r.h * (band + 1)) / 3;
        if (y1 <= y0) continue;
        int gold_px = 0;
        const int area = r.w * (y1 - y0);
        for (int y = y0; y < y1; ++y) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = r.x; x < r.right(); ++x) {
                const std::uint8_t* p = row + x * frame_bgr.channels();
                const int b = p[0], g = p[1], red = p[2];
                if (red >= 210 && g >= 170 && b <= 115 && (red - b) >= 100) {
                    ++gold_px;
                }
            }
        }
        if (static_cast<double>(gold_px) / static_cast<double>(area) >= 0.08) {
            ++stars;
        }
    }
    return stars;
}

std::optional<GlenSliderQty> GlenSellVision::parse_slider_qty_pair(const std::vector<OcrHit>& ocr_hits,
                                                                   const CoordMapper& mapper) {
    const Rect roi = slider_qty_roi(mapper);
    std::optional<GlenSliderQty> best;
    double best_score = -1.0;
    for (const auto& h : ocr_hits) {
        if (!rect_contains_pt(roi, h.box.center())) continue;
        if (auto q = parse_slider_fraction_text(h.text); q.has_value() && q->selected > 0) {
            if (h.score > best_score) {
                best_score = h.score;
                best = *q;
            }
        }
    }
    return best;
}

std::optional<int> GlenSellVision::parse_slider_qty(const std::vector<OcrHit>& ocr_hits,
                                                    const CoordMapper& mapper) {
    const auto pair = parse_slider_qty_pair(ocr_hits, mapper);
    return pair.has_value() ? std::optional<int>(pair->selected) : std::nullopt;
}

bool GlenSellVision::detect_radiant_text(const std::vector<OcrHit>& ocr_hits) {
    for (const auto& h : ocr_hits) {
        if (zh_text_matches(h.text, "焕彩")) {
            return true;
        }
    }
    return false;
}

// ============================================================================
// run_glen_sell_daily_fish
// ============================================================================

GlenSellResult run_glen_sell_daily_fish(TaskContext& ctx,
                                        const GlenSellConfig& cfg,
                                        const HarvestCatalog* injected_catalog,
                                        const TodayFishingRecord* injected_record) {
    GlenSellResult res{};
    if (cfg.auto_confirm_sell) {
        res.ok = false;
        res.stop_reason = "auto_confirm_sell_forbidden";
        res.message = "格连每日渔获自动勾选安全拦截：禁止开启 auto_confirm_sell";
        return res;
    }
    if (!cfg.valid) {
        res.ok = false;
        res.stop_reason = cfg.invalid_reason.empty() ? "invalid_config" : cfg.invalid_reason;
        res.message = "格连每日渔获自动勾选配置被安全拦截：" + res.stop_reason;
        return res;
    }
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.stop_reason = "missing_dependencies";
        res.message = "格连每日渔获自动勾选缺少必要运行依赖";
        return res;
    }
    if (ctx.ocr == nullptr) {
        res.ok = false;
        res.stop_reason = "ocr_unavailable";
        res.message = "格连每日渔获自动勾选依赖 PP-OCR，当前未初始化 OCR 引擎";
        return res;
    }

    HarvestCatalog owned_catalog;
    const HarvestCatalog* catalog = injected_catalog;
    if (catalog == nullptr) {
        if (ctx.resolver != nullptr) {
            (void)owned_catalog.load_default(*ctx.resolver);
        }
        catalog = &owned_catalog;
    }
    if (catalog->empty()) {
        res.ok = false;
        res.stop_reason = "catalog_unavailable";
        res.message = "未加载生物图鉴目录（harvest_catalog.json），已安全中止";
        return res;
    }

    const std::int64_t now_epoch =
        (cfg.now_epoch_sec_override > 0)
            ? cfg.now_epoch_sec_override
            : std::chrono::duration_cast<std::chrono::seconds>(
                  std::chrono::system_clock::now().time_since_epoch())
                  .count();
    const std::string day_key = glen_game_day_key_utc8(now_epoch);
    const std::string acct = sanitize_glen_account_hash(cfg.account_hash);

    TodayFishingRecord record{};
    if (injected_record != nullptr) {
        record = *injected_record;
    } else if (!cfg.stats_file.empty()) {
        auto loaded = TodayFishingRecord::load_from_file(cfg.stats_file, acct, day_key);
        if (loaded.ok()) {
            record = std::move(loaded.value);
        }
    }

    if (cfg.quota_mode != GlenQuotaMode::AllSpecies && record.total_caught() <= 0) {
        res.ok = true;
        res.stop_reason = "no_today_catch_record";
        res.message = "今日（" + day_key + "）暂无渔获记录，已安全结束（未勾选任何鱼类）";
        return res;
    }

    GlenSellPlanner planner(cfg, *catalog, std::move(record));
    detail::emit_info(ctx, "格连每日渔获自动勾选启动：模式=" +
                               std::string(glen_quota_mode_to_id(cfg.quota_mode)) +
                               "，每格保留=" + std::to_string(cfg.effective_reserve_count()) +
                               "（仅勾选，不点击出售）");

    auto cap0 = ctx.frames->capture();
    if (!cap0.ok()) {
        res.ok = false;
        res.stop_reason = "capture_failed";
        res.message = "截屏失败: " + cap0.error;
        return res;
    }
    Image cur_frame = std::move(cap0.value);

    NetworkReconnectGuard net_guard;
    auto check_glen_net = [&](Image& frame, bool force_ocr) -> bool {
        const auto nr = force_ocr
                            ? net_guard.check_and_recover(ctx, frame.view(), nullptr, false)
                            : net_guard.check_throttled(ctx, frame.view(), nullptr, 2.0, true, 8.0);
        if (nr.outcome == NetworkRecoveryOutcome::Fatal) {
            res.ok = false;
            res.stop_reason = nr.error_code.empty() ? "network_fatal" : nr.error_code;
            res.message = nr.message.empty() ? "检测到异常弹窗或网络恢复熔断，已安全中止" : nr.message;
            return false;
        }
        if (nr.outcome == NetworkRecoveryOutcome::Stopped) {
            res.ok = false;
            res.stop_reason = "manual_stop";
            res.message = "任务已中止";
            return false;
        }
        if (nr.recovered()) {
            res.ok = false;
            res.stop_reason = "network_reconnected_left_glen";
            res.message = "断线重连后已回到主世界，格连出售页已关闭，安全中止";
            return false;
        }
        return true;
    };

    auto is_on_overworld_hud = [&](const ImageView& frame) -> bool {
        const Rect hud_roi = detail::map_720(*ctx.mapper, 820.0, 0.0, 460.0, 140.0)
                                 .clamped(frame.width(), frame.height());
        const auto hud_hits = detail::ocr_roi(ctx, frame, hud_roi);
        for (const auto& h : hud_hits) {
            if (is_shop_overworld_hud_text(h.text)) {
                return true;
            }
        }
        return false;
    };

    if (!check_glen_net(cur_frame, false)) {
        res.summary = planner.summary();
        return res;
    }
    if (is_on_overworld_hud(cur_frame.view())) {
        res.ok = false;
        res.stop_reason = "not_on_glen_sell_screen";
        res.message = "检测到当前处于 3D 大世界界面而非格连出售页，已安全中止（零点击）";
        res.summary = planner.summary();
        return res;
    }

    const auto slot_rects = GlenSellVision::compute_grid_slot_rects(*ctx.mapper);
    for (int page = 0; page < cfg.max_scroll_pages && !ctx.should_stop(); ++page) {
        if (!check_glen_net(cur_frame, false)) {
            res.summary = planner.summary();
            return res;
        }
        if (is_on_overworld_hud(cur_frame.view())) {
            res.ok = false;
            res.stop_reason = "not_on_glen_sell_screen";
            res.message = "翻页过程中检测到已退回 3D 大世界界面，已安全中止";
            res.summary = planner.summary();
            return res;
        }

        const Image prev_sig = GlenSellVision::compute_bag_grid_signature(cur_frame.view(), *ctx.mapper);

        for (const Rect& tile : slot_rects) {
            if (ctx.should_stop()) break;
            if (!check_glen_net(cur_frame, false)) {
                res.summary = planner.summary();
                return res;
            }
            if (!GlenSellVision::is_tile_occupied(cur_frame.view(), tile)) {
                continue;
            }
            if (GlenSellVision::is_tile_selected(cur_frame.view(), tile, *ctx.mapper)) {
                planner.record_skip(GlenSkipReason::AlreadySelected);
                continue;
            }

            // 读取格子右下角堆叠数字
            const Rect tile_num_roi = Rect{tile.x + tile.w / 2, tile.y + tile.h * 60 / 100,
                                           tile.w / 2, tile.h * 40 / 100}
                                          .clamped(cur_frame.width(), cur_frame.height());
            const auto tile_hits = detail::ocr_roi(ctx, cur_frame.view(), tile_num_roi);
            std::optional<int> tile_stock;
            for (const auto& h : tile_hits) {
                if (auto n = parse_strict_positive_int(h.text); n.has_value() && *n > 0) {
                    tile_stock = *n;
                    break;
                }
            }

            // 点击格子弹出详情与滑块（走安全禁区拦截）
            if (!GlenSellVision::safe_glen_click(ctx, tile.center())) {
                res.ok = false;
                res.stop_reason = "forbidden_sell_zone_blocked";
                res.message = "触控落点命中出售按钮禁区，已中止";
                res.summary = planner.summary();
                return res;
            }
            ctx.clock->sleep_s(0.32);

            auto cap_b = ctx.frames->capture();
            if (!cap_b.ok()) {
                res.ok = false;
                res.stop_reason = "capture_failed";
                res.message = "截屏失败: " + cap_b.error;
                res.summary = planner.summary();
                return res;
            }
            cur_frame = std::move(cap_b.value);

            const auto name_hits = detail::ocr_roi(ctx, cur_frame.view(), GlenSellVision::bubble_name_roi(*ctx.mapper));
            const auto qty_hits = detail::ocr_roi(ctx, cur_frame.view(), GlenSellVision::slider_qty_roi(*ctx.mapper));
            const auto slider_pair = GlenSellVision::parse_slider_qty_pair(qty_hits, *ctx.mapper);

            GlenSlotObservation obs{};
            obs.already_selected = false;
            obs.is_undonated = GlenSellVision::detect_undonated_badge(cur_frame.view(), name_hits, *ctx.mapper);
            obs.is_radiant = GlenSellVision::detect_radiant_text(name_hits);
            obs.star_count = GlenSellVision::detect_golden_stars(cur_frame.view(), *ctx.mapper);
            obs.tile_stock = tile_stock;
            if (slider_pair.has_value()) {
                obs.bubble_stock = slider_pair->total.value_or(slider_pair->selected);
            }

            for (const auto& h : name_hits) {
                const std::string t = common::trim_ascii(h.text);
                if (t.empty() || zh_text_matches(t, "未捐赠")) continue;
                if (obs.raw_name.empty() || h.score > obs.ocr_score) {
                    obs.raw_name = t;
                    obs.ocr_score = h.score;
                }
            }
            if (obs.raw_name.empty()) {
                obs.ocr_score = 0.0;
            }

            const GlenSlotDecision dec = planner.evaluate(obs);
            if (!dec.should_select) {
                // 反选回退：点击右上角橙色 '-' 取消选中
                const Point deselect_pt{tile.x + tile.w * 84 / 100, tile.y + tile.h * 16 / 100};
                if (GlenSellVision::is_tile_selected(cur_frame.view(), tile, *ctx.mapper)) {
                    (void)GlenSellVision::safe_glen_click(ctx, deselect_pt);
                    ctx.clock->sleep_s(0.25);
                    if (auto cap_d = ctx.frames->capture(); cap_d.ok()) {
                        cur_frame = std::move(cap_d.value);
                    }
                    if (GlenSellVision::is_tile_selected(cur_frame.view(), tile, *ctx.mapper)) {
                        planner.record_skip(GlenSkipReason::DeselectFailed);
                        continue;
                    }
                }
                planner.record_skip(dec.skip_reason);
                continue;
            }

            // 按目标数量调整滑块并二次核对（动态步数上限支持大堆叠，上限 100 步防死循环）
            std::optional<int> cur_qty =
                slider_pair.has_value() ? std::optional<int>(slider_pair->selected) : std::nullopt;
            const int max_steps =
                cur_qty.has_value()
                    ? std::clamp(std::abs(*cur_qty - dec.target_qty) + 4,
                                 kMinSliderAdjustSteps, kMaxSliderAdjustStepsCap)
                    : kMinSliderAdjustSteps;
            for (int step = 0; step < max_steps && cur_qty.has_value() && *cur_qty != dec.target_qty && !ctx.should_stop(); ++step) {
                const Point adj_pt = (*cur_qty > dec.target_qty)
                                         ? GlenSellVision::slider_minus_point(*ctx.mapper)
                                         : GlenSellVision::slider_plus_point(*ctx.mapper);
                (void)GlenSellVision::safe_glen_click(ctx, adj_pt);
                ctx.clock->sleep_s(0.16);
                auto cap_q = ctx.frames->capture();
                if (!cap_q.ok()) break;
                cur_frame = std::move(cap_q.value);
                const auto qhits = detail::ocr_roi(ctx, cur_frame.view(), GlenSellVision::slider_qty_roi(*ctx.mapper));
                const auto qpair = GlenSellVision::parse_slider_qty_pair(qhits, *ctx.mapper);
                cur_qty = qpair.has_value() ? std::optional<int>(qpair->selected) : std::nullopt;
            }

            if (!cur_qty.has_value() || *cur_qty != dec.target_qty) {
                const Point deselect_pt{tile.x + tile.w * 84 / 100, tile.y + tile.h * 16 / 100};
                (void)GlenSellVision::safe_glen_click(ctx, deselect_pt);
                ctx.clock->sleep_s(0.25);
                if (auto cap_d = ctx.frames->capture(); cap_d.ok()) {
                    cur_frame = std::move(cap_d.value);
                }
                if (GlenSellVision::is_tile_selected(cur_frame.view(), tile, *ctx.mapper)) {
                    planner.record_skip(GlenSkipReason::DeselectFailed);
                } else {
                    planner.record_skip(GlenSkipReason::QuantityVerifyFailed);
                }
                continue;
            }

            planner.commit_selection(dec);
        }

        if (ctx.should_stop() || page + 1 >= cfg.max_scroll_pages) break;
        const Rect groi = GlenSellVision::bag_grid_roi(*ctx.mapper);
        const int sx = groi.x + groi.w / 2;
        const int y_low = groi.y + static_cast<int>(std::lround(groi.h * 0.78));
        const int y_high = groi.y + static_cast<int>(std::lround(groi.h * 0.24));
        if (!GlenSellVision::safe_glen_swipe(ctx, Point{sx, y_low}, Point{sx, y_high}, 320)) {
            res.ok = false;
            res.stop_reason = "forbidden_sell_zone_blocked";
            res.message = "翻页滑动轨迹穿过出售按钮禁区，已中止";
            res.summary = planner.summary();
            return res;
        }
        ctx.clock->sleep_s(0.45);
        auto next_cap = ctx.frames->capture();
        if (!next_cap.ok()) break;
        cur_frame = std::move(next_cap.value);
        const Image next_sig = GlenSellVision::compute_bag_grid_signature(cur_frame.view(), *ctx.mapper);
        if (ShopVision::is_same_grid_signature(prev_sig.view(), next_sig.view())) {
            break;
        }
    }

    res.summary = planner.summary();
    res.stop_reason = ctx.should_stop() ? "manual_stop" : "";
    res.ok = !ctx.should_stop();
    res.message = "格连每日渔获自动勾选完成（未自动出售，请人工确认后点击出售）：" + res.summary.format_zh();
    return res;
}

} // namespace petit
