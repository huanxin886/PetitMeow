#include "petit/glen_sell.hpp"
#include "../task_internal.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/number_parse.hpp"
#include "petit/common/vision/color.hpp"
#include "petit/network_recovery.hpp"
#include "petit/perception/onnx/backpack_item_recognizer.hpp"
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
    for (char ch : t) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
    }
    const auto val = common::parse_int(t);
    return (val.has_value() && *val > 0) ? val : std::nullopt;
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

Rect map_rect720(const CoordMapper& mapper, const common::Rect720& r) {
    return detail::map_720(mapper, static_cast<double>(r.x), static_cast<double>(r.y),
                           static_cast<double>(r.w), static_cast<double>(r.h));
}

} // namespace

// ============================================================================
// GlenSellProfile & GlenSellVision
// ============================================================================

const GlenSellProfile& GlenSellProfile::defaults() {
    static const GlenSellProfile kDefaults{};
    return kDefaults;
}

GlenSellProfile GlenSellProfile::from_view(common::TaskProfileView view) {
    GlenSellProfile p{};
    p.forbidden_sell_rect_hardguard = view.read_rect720("forbidden_sell_rect_hardguard", 620, 625, 250, 90);
    p.grid_roi = view.read_rect720("grid_roi", 880, 35, 315, 610);
    p.undonated_badge_roi = view.read_rect720("undonated_badge_roi", 545, 80, 105, 45);
    p.stars_roi = view.read_rect720("stars_roi", 555, 115, 60, 75);
    p.slider_qty_roi = view.read_rect720("slider_qty_roi", 625, 424, 220, 48);
    p.bubble_name_roi = view.read_rect720("bubble_name_roi", 540, 120, 310, 120);
    p.overworld_hud_roi = view.read_rect720("overworld_hud_roi", 820, 0, 460, 140);
    p.slider_minus_pt = view.read_point720("slider_minus_pt", 623.0, 455.0);
    p.slider_plus_pt = view.read_point720("slider_plus_pt", 845.0, 455.0);
    p.slider_min_pt = view.read_point720("slider_min_pt", 658.0, 480.0);
    p.undonated_keyword = view.read_string("undonated_keyword", p.undonated_keyword, /*allow_empty=*/true);
    p.radiant_keyword = view.read_string("radiant_keyword", p.radiant_keyword, /*allow_empty=*/true);
    p.click_sleep_s = view.read_double("click_sleep_s", p.click_sleep_s, 0.0, 5.0);
    p.adj_sleep_s = view.read_double("adj_sleep_s", p.adj_sleep_s, 0.0, 5.0);
    p.deselect_sleep_s = view.read_double("deselect_sleep_s", p.deselect_sleep_s, 0.0, 5.0);
    return p;
}

GlenSellProfile GlenSellProfile::load(const ResourceResolver* resolver) {
    const auto profile = common::TaskProfile::load(resolver, "task_profiles/craft_shop.json");
    return from_view(profile.root().section("glen_sell"));
}

Rect GlenSellVision::forbidden_sell_button_roi(const CoordMapper& mapper, const GlenSellProfile* profile) {
    const auto& p = (profile != nullptr) ? *profile : GlenSellProfile::defaults();
    return map_rect720(mapper, p.forbidden_sell_rect_hardguard);
}

Rect GlenSellVision::bag_grid_roi(const CoordMapper& mapper, const GlenSellProfile* profile) {
    const auto& p = (profile != nullptr) ? *profile : GlenSellProfile::defaults();
    return map_rect720(mapper, p.grid_roi);
}

Rect GlenSellVision::undonated_badge_roi(const CoordMapper& mapper, const GlenSellProfile* profile) {
    const auto& p = (profile != nullptr) ? *profile : GlenSellProfile::defaults();
    return map_rect720(mapper, p.undonated_badge_roi);
}

Rect GlenSellVision::stars_roi(const CoordMapper& mapper, const GlenSellProfile* profile) {
    const auto& p = (profile != nullptr) ? *profile : GlenSellProfile::defaults();
    return map_rect720(mapper, p.stars_roi);
}

Rect GlenSellVision::slider_qty_roi(const CoordMapper& mapper, const GlenSellProfile* profile) {
    const auto& p = (profile != nullptr) ? *profile : GlenSellProfile::defaults();
    return map_rect720(mapper, p.slider_qty_roi);
}

Rect GlenSellVision::bubble_name_roi(const CoordMapper& mapper, const GlenSellProfile* profile) {
    const auto& p = (profile != nullptr) ? *profile : GlenSellProfile::defaults();
    return map_rect720(mapper, p.bubble_name_roi);
}

Rect GlenSellVision::overworld_hud_roi(const CoordMapper& mapper, const GlenSellProfile* profile) {
    const auto& p = (profile != nullptr) ? *profile : GlenSellProfile::defaults();
    return map_rect720(mapper, p.overworld_hud_roi);
}

Point GlenSellVision::slider_minus_point(const CoordMapper& mapper, const GlenSellProfile* profile) {
    const auto& pt = (profile != nullptr ? *profile : GlenSellProfile::defaults()).slider_minus_pt;
    return detail::map_pt_720(mapper, pt.x, pt.y);
}

Point GlenSellVision::slider_plus_point(const CoordMapper& mapper, const GlenSellProfile* profile) {
    const auto& pt = (profile != nullptr ? *profile : GlenSellProfile::defaults()).slider_plus_pt;
    return detail::map_pt_720(mapper, pt.x, pt.y);
}

Point GlenSellVision::slider_min_point(const CoordMapper& mapper, const GlenSellProfile* profile) {
    const auto& pt = (profile != nullptr ? *profile : GlenSellProfile::defaults()).slider_min_pt;
    return detail::map_pt_720(mapper, pt.x, pt.y);
}

std::vector<Rect> GlenSellVision::compute_grid_slot_rects(const CoordMapper& mapper, const GlenSellProfile* profile) {
    const Rect g = bag_grid_roi(mapper, profile);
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

Rect GlenSellVision::compute_slot_icon_crop(const Rect& tile_box) noexcept {
    // 格连网格为 79x122 高矩形，底部 40% 为堆叠数角标，center_y_bias=0.40 精准包络上方圆形鱼图标。
    return BackpackItemRecognizer::make_square_icon_crop(tile_box, /*center_y_bias=*/0.40, /*scale=*/0.90);
}

bool GlenSellVision::is_point_in_forbidden_sell_zone(Point pt,
                                                     const CoordMapper& mapper,
                                                     const GlenSellProfile* profile) {
    return rect_contains_pt(forbidden_sell_button_roi(mapper, profile), pt);
}

bool GlenSellVision::safe_glen_click(TaskContext& ctx, Point pt, const GlenSellProfile* profile) {
    if (!ctx.touch || !ctx.mapper) return false;
    if (is_point_in_forbidden_sell_zone(pt, *ctx.mapper, profile)) {
        detail::emit_err(ctx, "安全拦截：禁止点击格连「出售」确认按钮禁区");
        return false;
    }
    return ctx.touch->click(pt.x, pt.y);
}

bool GlenSellVision::safe_glen_swipe(TaskContext& ctx,
                                     Point from,
                                     Point to,
                                     int duration_ms,
                                     const GlenSellProfile* profile) {
    if (!ctx.touch || !ctx.mapper) return false;
    const Rect f = forbidden_sell_button_roi(*ctx.mapper, profile);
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

Image GlenSellVision::compute_bag_grid_signature(const ImageView& frame_bgr,
                                                 const CoordMapper& mapper,
                                                 const GlenSellProfile* profile) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return Image{};
    const Rect r = bag_grid_roi(mapper, profile).clamped(frame_bgr.width(), frame_bgr.height());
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
            dst_row[sx] = common::luma_rec601_u8(p[0], p[1], p[2]);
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
                                            const CoordMapper& mapper,
                                            const GlenSellProfile* profile) {
    const auto& p = (profile != nullptr) ? *profile : GlenSellProfile::defaults();
    if (!p.undonated_keyword.empty()) {
        for (const auto& h : bubble_ocr_hits) {
            if (zh_text_matches(h.text, p.undonated_keyword)) {
                return true;
            }
        }
    }
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const Rect r = undonated_badge_roi(mapper, profile).clamped(frame_bgr.width(), frame_bgr.height());
    if (r.empty()) return false;

    int green_px = 0;
    for (int y = r.y; y < r.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = r.x; x < r.right(); ++x) {
            const std::uint8_t* px = row + x * frame_bgr.channels();
            const int b = px[0], g = px[1], red = px[2];
            if (g >= 145 && (g - red) >= 35 && (g - b) >= 25) {
                ++green_px;
            }
        }
    }
    return static_cast<double>(green_px) / static_cast<double>(r.w * r.h) >= 0.10;
}

int GlenSellVision::detect_golden_stars(const ImageView& frame_bgr,
                                        const CoordMapper& mapper,
                                        const GlenSellProfile* profile) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return 0;
    const Rect r = stars_roi(mapper, profile).clamped(frame_bgr.width(), frame_bgr.height());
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
                                                                   const CoordMapper& mapper,
                                                                   const GlenSellProfile* profile) {
    const Rect roi = slider_qty_roi(mapper, profile);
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
                                                    const CoordMapper& mapper,
                                                    const GlenSellProfile* profile) {
    const auto pair = parse_slider_qty_pair(ocr_hits, mapper, profile);
    return pair.has_value() ? std::optional<int>(pair->selected) : std::nullopt;
}

bool GlenSellVision::detect_radiant_text(const std::vector<OcrHit>& ocr_hits,
                                         const GlenSellProfile* profile) {
    const auto& p = (profile != nullptr) ? *profile : GlenSellProfile::defaults();
    if (p.radiant_keyword.empty()) return false;
    for (const auto& h : ocr_hits) {
        if (zh_text_matches(h.text, p.radiant_keyword)) {
            return true;
        }
    }
    return false;
}

GlenSkipReason prefilter_glen_slot_prediction(const BackpackSlotPrediction& pred,
                                              const GlenSellConfig& cfg,
                                              const GlenSellPlanner& planner,
                                              const TodayFishingRecord& today_record,
                                              const BackpackPrototypeBank* bank) {
    if (!pred.is_high_confidence()) {
        return GlenSkipReason::None;
    }
    // 高置信炫彩鱼零点击硬跳过（含概率阈值 0.25 兜底，防止炫彩与金品边界漏放）。
    if (cfg.exclude_radiant &&
        (pred.rarity == BackpackItemRarity::Radiant || pred.rarity_probs[4] >= 0.25f)) {
        return GlenSkipReason::Radiant;
    }

    std::string canonical;
    GlenSkipReason species_rc = planner.canonicalize_known_fish(pred.canonical_name, canonical);
    if (species_rc == GlenSkipReason::UnknownSpecies && bank != nullptr) {
        const std::string resolved = bank->resolve_alias(pred.canonical_name);
        if (!resolved.empty() && resolved != pred.canonical_name) {
            species_rc = planner.canonicalize_known_fish(resolved, canonical);
        }
    }
    if (species_rc != GlenSkipReason::None) {
        return species_rc;
    }

    if (cfg.quota_mode != GlenQuotaMode::AllSpecies) {
        if (today_record.count_for(canonical) <= 0) {
            return GlenSkipReason::NotCaughtToday;
        }
        if (cfg.quota_mode == GlenQuotaMode::TodayQuota &&
            planner.remaining_quota_for(canonical) <= 0) {
            return GlenSkipReason::QuotaExhausted;
        }
    }
    return GlenSkipReason::None;
}

// ============================================================================
// run_glen_sell_daily_fish
// ============================================================================

GlenSellResult run_glen_sell_daily_fish(TaskContext& ctx,
                                        const GlenSellConfig& cfg,
                                        const HarvestCatalog* injected_catalog,
                                        const TodayFishingRecord* injected_record,
                                        const BackpackItemRecognizer* injected_recognizer) {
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

    const GlenSellProfile profile = GlenSellProfile::load(ctx.resolver);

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

    GlenSellPlanner planner(cfg, *catalog, record);
    const BackpackItemRecognizer* recognizer = injected_recognizer;
    if (recognizer == nullptr && ctx.coastal_ai != nullptr) {
        recognizer = ctx.coastal_ai->resolve_backpack_item_recognizer(ctx.resolver);
    }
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
        const Rect hud_roi = GlenSellVision::overworld_hud_roi(*ctx.mapper, &profile)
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

    const auto slot_rects = GlenSellVision::compute_grid_slot_rects(*ctx.mapper, &profile);
    for (int page = 0; page < cfg.max_scroll_pages && !ctx.should_stop(); ++page) {
        PETIT_OP_ROUND(ctx);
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

        const Image prev_sig = GlenSellVision::compute_bag_grid_signature(cur_frame.view(), *ctx.mapper, &profile);

        // 本页批量预扫：单次前向过滤非目标鱼与炫彩鱼，避免对无关槽位逐格点击弹气泡；
        // 模型未就绪、已熔断或返回 nullopt 时无缝退回原逐格点击 + OCR 路径。
        std::vector<std::optional<BackpackSlotPrediction>> page_preds(slot_rects.size());
        if (recognizer != nullptr && recognizer->ready() && !recognizer->circuit_open()) {
            std::vector<std::size_t> batch_indices;
            std::vector<Rect> batch_rois;
            batch_indices.reserve(slot_rects.size());
            batch_rois.reserve(slot_rects.size());
            for (std::size_t i = 0; i < slot_rects.size(); ++i) {
                const Rect& tile = slot_rects[i];
                if (!GlenSellVision::is_tile_occupied(cur_frame.view(), tile)) continue;
                if (GlenSellVision::is_tile_selected(cur_frame.view(), tile, *ctx.mapper)) continue;
                batch_indices.push_back(i);
                batch_rois.push_back(GlenSellVision::compute_slot_icon_crop(tile));
            }
            if (!batch_rois.empty()) {
                BackpackScanOptions scan_opts{};
                scan_opts.tab = "Creatures";
                scan_opts.exclude_cards = true;
                // 前置已用 is_tile_occupied 滤除空格，关闭内部空格预检防止浅色银白鱼类被误判 Empty。
                scan_opts.skip_empty_check = true;
                if (auto preds = recognizer->scan_slots(cur_frame.view(), batch_rois, scan_opts);
                    preds.has_value() && preds->size() == batch_indices.size()) {
                    for (std::size_t k = 0; k < batch_indices.size(); ++k) {
                        page_preds[batch_indices[k]] = std::move((*preds)[k]);
                    }
                }
            }
        }

        for (std::size_t slot_idx = 0; slot_idx < slot_rects.size(); ++slot_idx) {
            const Rect& tile = slot_rects[slot_idx];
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
            if (page_preds[slot_idx].has_value() && recognizer != nullptr) {
                const GlenSkipReason pre_skip = prefilter_glen_slot_prediction(
                    *page_preds[slot_idx], cfg, planner, record, &recognizer->bank());
                if (pre_skip != GlenSkipReason::None) {
                    planner.record_skip(pre_skip);
                    continue;
                }
            }

            // 读取格子右下角堆叠数字（紧致单行数字框：优先 only_rec 跳过 DBNet 提速 ~5x，未解析出正整数时自动回退 det+rec）
            PETIT_OP_SPAN(common::OpCategory::Action, "sell");
            const Rect tile_num_roi = Rect{tile.x + tile.w / 2, tile.y + tile.h * 60 / 100,
                                           tile.w / 2, tile.h * 40 / 100}
                                          .clamped(cur_frame.width(), cur_frame.height());
            auto parse_tile_stock_hits = [](const std::vector<OcrHit>& hits) -> std::optional<int> {
                for (const auto& h : hits) {
                    if (auto n = parse_strict_positive_int(h.text); n.has_value() && *n > 0) {
                        return n;
                    }
                }
                return std::nullopt;
            };
            std::optional<int> tile_stock = parse_tile_stock_hits(
                detail::ocr_roi(ctx, cur_frame.view(), tile_num_roi, OcrOptions{.only_rec = true}));
            if (!tile_stock.has_value()) {
                tile_stock = parse_tile_stock_hits(detail::ocr_roi(ctx, cur_frame.view(), tile_num_roi));
            }

            // 点击格子弹出详情与滑块（走安全禁区拦截）
            if (!GlenSellVision::safe_glen_click(ctx, tile.center(), &profile)) {
                res.ok = false;
                res.stop_reason = "forbidden_sell_zone_blocked";
                res.message = "触控落点命中出售按钮禁区，已中止";
                res.summary = planner.summary();
                return res;
            }
            ctx.clock->sleep_s(profile.click_sleep_s);

            auto cap_b = ctx.frames->capture();
            if (!cap_b.ok()) {
                res.ok = false;
                res.stop_reason = "capture_failed";
                res.message = "截屏失败: " + cap_b.error;
                res.summary = planner.summary();
                return res;
            }
            cur_frame = std::move(cap_b.value);

            auto read_slider_qty_pair_fast = [&](const ImageView& frame_view) {
                const Rect qty_roi = GlenSellVision::slider_qty_roi(*ctx.mapper, &profile);
                const auto fast_hits = detail::ocr_roi(ctx, frame_view, qty_roi, OcrOptions{.only_rec = true});
                if (auto pair = GlenSellVision::parse_slider_qty_pair(fast_hits, *ctx.mapper, &profile);
                    pair.has_value()) {
                    return pair;
                }
                const auto fallback_hits = detail::ocr_roi(ctx, frame_view, qty_roi);
                return GlenSellVision::parse_slider_qty_pair(fallback_hits, *ctx.mapper, &profile);
            };
            const auto name_hits = detail::ocr_roi(ctx, cur_frame.view(), GlenSellVision::bubble_name_roi(*ctx.mapper, &profile));
            const auto slider_pair = read_slider_qty_pair_fast(cur_frame.view());

            GlenSlotObservation obs{};
            obs.already_selected = false;
            obs.is_undonated = GlenSellVision::detect_undonated_badge(cur_frame.view(), name_hits, *ctx.mapper, &profile);
            obs.is_radiant = GlenSellVision::detect_radiant_text(name_hits, &profile);
            obs.star_count = GlenSellVision::detect_golden_stars(cur_frame.view(), *ctx.mapper, &profile);
            obs.tile_stock = tile_stock;
            if (slider_pair.has_value()) {
                obs.bubble_stock = slider_pair->total.value_or(slider_pair->selected);
            }

            for (const auto& h : name_hits) {
                const std::string t = common::trim_ascii(h.text);
                if (t.empty() || (!profile.undonated_keyword.empty() && zh_text_matches(t, profile.undonated_keyword))) continue;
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
                    (void)GlenSellVision::safe_glen_click(ctx, deselect_pt, &profile);
                    ctx.clock->sleep_s(profile.deselect_sleep_s);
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
                                         ? GlenSellVision::slider_minus_point(*ctx.mapper, &profile)
                                         : GlenSellVision::slider_plus_point(*ctx.mapper, &profile);
                (void)GlenSellVision::safe_glen_click(ctx, adj_pt, &profile);
                ctx.clock->sleep_s(profile.adj_sleep_s);
                auto cap_q = ctx.frames->capture();
                if (!cap_q.ok()) break;
                cur_frame = std::move(cap_q.value);
                const auto qpair = read_slider_qty_pair_fast(cur_frame.view());
                cur_qty = qpair.has_value() ? std::optional<int>(qpair->selected) : std::nullopt;
            }

            if (!cur_qty.has_value() || *cur_qty != dec.target_qty) {
                const Point deselect_pt{tile.x + tile.w * 84 / 100, tile.y + tile.h * 16 / 100};
                (void)GlenSellVision::safe_glen_click(ctx, deselect_pt, &profile);
                ctx.clock->sleep_s(profile.deselect_sleep_s);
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
        const Rect groi = GlenSellVision::bag_grid_roi(*ctx.mapper, &profile);
        const int sx = groi.x + groi.w / 2;
        const int y_low = groi.y + static_cast<int>(std::lround(groi.h * 0.78));
        const int y_high = groi.y + static_cast<int>(std::lround(groi.h * 0.24));
        if (!GlenSellVision::safe_glen_swipe(ctx, Point{sx, y_low}, Point{sx, y_high}, 320, &profile)) {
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
        const Image next_sig = GlenSellVision::compute_bag_grid_signature(cur_frame.view(), *ctx.mapper, &profile);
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
