#include "petit/cooking_task.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "petit/common/text/ascii_str.hpp"
#include "petit/cooking_plan_runner.hpp"

namespace petit {

namespace {

// 相似变种（瘦小/普通/奇异/丰硕）导致 margin < 0.08 落入 Uncertain 时的保守防漏报余弦门限：
// - top1 命中禁用且 top1_cos >= 0.80f 时忽略 margin 立即拦截；
// - top1 与 top2 均命中禁用且 top1_cos >= 0.78f 时立即拦截。
constexpr float kExcludedTop1CosThreshold = 0.80f;
constexpr float kExcludedDualTopCosThreshold = 0.78f;

double dist3_bgr(const std::array<double, 3>& a, const std::array<double, 3>& b) {
    const double d0 = a[0] - b[0];
    const double d1 = a[1] - b[1];
    const double d2 = a[2] - b[2];
    return std::sqrt(d0 * d0 + d1 * d1 + d2 * d2);
}

bool is_crab_bank_match(const BackpackPrototypeBank& bank, const BackpackBankMatch& m) {
    if (m.confidence != BackpackMatchConfidence::High) {
        return false;
    }
    if (m.item_id > 0 && is_crab_material_token(std::to_string(m.item_id))) {
        return true;
    }
    if (!m.canonical_name.empty()) {
        if (is_crab_material_token(m.canonical_name)) {
            return true;
        }
        const std::string resolved = bank.resolve_alias(m.canonical_name);
        if (!resolved.empty() && is_crab_material_token(resolved)) {
            return true;
        }
        const std::string& token_query = resolved.empty() ? m.canonical_name : resolved;
        for (const auto& tok : bank.resolve_ingredient_tokens(token_query)) {
            if (is_crab_material_token(tok)) {
                return true;
            }
        }
    }
    return false;
}

bool match_catalog_entry_against_excluded(const BackpackPrototypeBank& bank,
                                          const BackpackCatalogEntry& entry,
                                          const std::vector<std::string>& excluded_items,
                                          std::string& matched_rule_out) {
    const std::string id_str = (entry.item_id > 0) ? std::to_string(entry.item_id) : std::string();
    const std::string resolved_name =
        entry.canonical_name.empty() ? std::string() : bank.resolve_alias(entry.canonical_name);
    const std::string& token_query = resolved_name.empty() ? entry.canonical_name : resolved_name;
    const std::vector<std::string> item_tokens =
        token_query.empty() ? std::vector<std::string>{} : bank.resolve_ingredient_tokens(token_query);

    for (const auto& raw_rule : excluded_items) {
        const std::string rule = common::trim_ascii(raw_rule);
        if (rule.empty()) continue;

        // 1. 精确 item_id 匹配（规范烹饪食材主键，如 "30161" / "41001"）
        if (!id_str.empty() && rule == id_str) {
            matched_rule_out = rule;
            return true;
        }

        // 2. 标准中文名 / 别名 / 繁简归一等价匹配
        if (!entry.canonical_name.empty()) {
            if (rule == entry.canonical_name || bank.names_match(entry.canonical_name, rule)) {
                matched_rule_out = rule;
                return true;
            }
            const std::string rule_alias = bank.resolve_alias(rule);
            if (!rule_alias.empty() &&
                (rule_alias == entry.canonical_name ||
                 (!resolved_name.empty() && rule_alias == resolved_name))) {
                matched_rule_out = rule;
                return true;
            }
        }

        // 3. 食材词元（ingredient_tokens，如 any_fish / crab / apple）匹配
        if (!item_tokens.empty()) {
            const std::string rule_lower = common::to_lower_ascii(rule);
            for (const auto& tok : item_tokens) {
                if (common::to_lower_ascii(common::trim_ascii_view(tok)) == rule_lower) {
                    matched_rule_out = rule;
                    return true;
                }
            }
        }
    }
    return false;
}

bool is_excluded_bank_match(const BackpackPrototypeBank& bank,
                            const BackpackBankMatch& m,
                            const std::vector<std::string>& excluded_items,
                            BackpackCatalogEntry& top1_out,
                            std::string& matched_rule_out) {
    if (m.top1_index < 0 || excluded_items.empty()) {
        return false;
    }
    BackpackCatalogEntry fallback_top1{};
    const BackpackCatalogEntry* top1_ptr = bank.entry(m.top1_index);
    if (top1_ptr == nullptr) {
        fallback_top1.class_index = m.top1_index;
        fallback_top1.item_id = m.item_id;
        fallback_top1.template_id = m.template_id;
        fallback_top1.canonical_name = m.canonical_name;
        fallback_top1.bpp_tab = m.bpp_tab;
        fallback_top1.is_card = m.is_card;
        top1_ptr = &fallback_top1;
    }

    std::string top1_rule;
    if (!match_catalog_entry_against_excluded(bank, *top1_ptr, excluded_items, top1_rule)) {
        return false;
    }

    // 常规高置信命中，或低 margin 相似变种保守防漏报（top1_cos >= 0.80 忽略 margin）。
    if (m.confidence == BackpackMatchConfidence::High || m.top1_cos >= kExcludedTop1CosThreshold) {
        top1_out = *top1_ptr;
        matched_rule_out = std::move(top1_rule);
        return true;
    }

    // top1 与 top2 均属于禁用集合且 top1_cos >= 0.78f（例如同大类或双相似变种均被禁用）时立即拦停。
    if (m.top1_cos >= kExcludedDualTopCosThreshold && m.top2_index >= 0) {
        if (const BackpackCatalogEntry* top2_ptr = bank.entry(m.top2_index); top2_ptr != nullptr) {
            std::string top2_rule;
            if (match_catalog_entry_against_excluded(bank, *top2_ptr, excluded_items, top2_rule)) {
                top1_out = *top1_ptr;
                matched_rule_out = std::move(top1_rule);
                return true;
            }
        }
    }
    return false;
}

} // namespace

// ---- MobileCookingVision 份数「+」几何检测与右侧食材槽品质安全检测 ----

double MobileCookingVision::compute_right_hud_shift_px(
    const CoordMapper& mapper,
    const std::optional<CookStartButtonHit>& cook_btn) noexcept {
    if (!cook_btn.has_value() || cook_btn->box.w <= 0) return 0.0;
    const double s = std::max(0.25, mapper.scale());
    const double expected_center =
        static_cast<double>(mapper.map_point({Anchor::BottomRight, kStartBtnRefCenterX720, -60.0}).x);
    const double actual_center =
        static_cast<double>(cook_btn->box.x) + 0.5 * static_cast<double>(cook_btn->box.w);
    const double shift = actual_center - expected_center;
    return std::clamp(shift, kRightHudShiftMin720 * s, kRightHudShiftMax720 * s);
}

std::optional<QuantityPlusButtonHit> MobileCookingVision::detect_quantity_plus_button(
    const ImageView& frame,
    const CoordMapper& mapper,
    const std::optional<CookStartButtonHit>& cook_btn,
    double horizontal_scale) const {
    if (frame.empty() || frame.channels() < 3) return std::nullopt;
    const auto btn = cook_btn.has_value() ? cook_btn : detect_cook_button(frame, mapper);
    if (!btn.has_value() || !btn->enabled) return std::nullopt;

    const double s = std::max(0.25, mapper.scale());
    const double h_scale = (std::isfinite(horizontal_scale) && horizontal_scale > 0.0)
                               ? std::clamp(horizontal_scale, 0.35, 1.0)
                               : 1.0;
    const bool need_desquash = (h_scale < 0.999);
    const int bx = btn->box.x;
    const int bcy = btn->click_pt.y;
    // #759/#1311/#423：不同语言开始烹饪按钮模板裁切宽度不同，x 范围同时覆盖按钮左偏与 HUD 固定锚点；
    // 叠加同帧按钮限幅水平平移量以对齐折叠屏安全区右 HUD 整体左移；
    // 超宽屏横向压缩帧（h_scale < 1.0）按 h_scale 收缩横向 ROI 并在反拉伸（desquash）后保持圆形与十字对比度校验。
    const double hud_shift = compute_right_hud_shift_px(mapper, btn);
    const Point hud_plus = mapper.map_point(kQuantityPlusPoint720);
    const double shifted_hud_plus_x = static_cast<double>(hud_plus.x) + hud_shift * h_scale;
    const int rel_x0 = static_cast<int>(std::lround(bx - 148.0 * s * h_scale));
    const int rel_x1 = static_cast<int>(std::lround(bx - 74.0 * s * h_scale));
    const int hud_x0 = static_cast<int>(std::lround(shifted_hud_plus_x - 32.0 * s * h_scale));
    const int hud_x1 = static_cast<int>(std::lround(shifted_hud_plus_x + 32.0 * s * h_scale));
    const int x0 = std::clamp(std::min(rel_x0, hud_x0), 0, frame.width());
    const int x1 = std::clamp(std::max(rel_x1, hud_x1), 0, frame.width());
    const int y0 = std::clamp(static_cast<int>(std::lround(bcy - 26.0 * s)), 0, frame.height());
    const int y1 = std::clamp(static_cast<int>(std::lround(bcy + 42.0 * s)), 0, frame.height());
    const int raw_w = x1 - x0;
    const int raw_h = y1 - y0;
    const int min_w = std::max(10, static_cast<int>(std::lround(22.0 * s)));
    const int max_w = std::max(min_w + 4, static_cast<int>(std::lround(48.0 * s)));
    const int min_h = std::max(10, static_cast<int>(std::lround(20.0 * s)));
    const int max_h = std::max(min_h + 4, static_cast<int>(std::lround(48.0 * s)));
    const int min_area = std::max(60, static_cast<int>(std::lround(240.0 * s * s)));
    if (raw_w < std::max(6, static_cast<int>(std::lround(min_w * h_scale))) || raw_h < min_h) {
        return std::nullopt;
    }

    Image desquashed_roi;
    ImageView roi_view = frame.subview({x0, y0, raw_w, raw_h});
    if (need_desquash) {
        const int target_w = std::max(raw_w, static_cast<int>(std::lround(static_cast<double>(raw_w) / h_scale)));
        desquashed_roi = resize(roi_view, target_w, raw_h, InterpMode::Bilinear);
        if (desquashed_roi.empty()) return std::nullopt;
        roi_view = desquashed_roi.view();
    }
    const int roi_w = roi_view.width();
    const int roi_h = roi_view.height();
    if (roi_w < min_w || roi_h < min_h) return std::nullopt;
    const double x_ratio = static_cast<double>(raw_w) / static_cast<double>(std::max(1, roi_w));

    Image white_mask(roi_w, roi_h, 1, 0);
    for (int y = 0; y < roi_h; ++y) {
        std::uint8_t* mr = white_mask.row(y);
        for (int x = 0; x < roi_w; ++x) {
            const std::uint8_t* p = roi_view.ptr(x, y);
            std::uint8_t h = 0, sat = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, v);
            if (sat <= kQuantityPlusWhiteMaxSat && v >= kQuantityPlusWhiteMinVal) {
                mr[x] = 255;
            }
        }
    }

    const auto comps = connected_components(white_mask.view());
    if (comps.empty()) return std::nullopt;

    const int rad = std::max(6, static_cast<int>(std::lround(12.0 * s)));
    const double expected_cx = static_cast<double>(bx) - kQuantityPlusRelDx720 * s * h_scale;
    const double expected_cy = static_cast<double>(bcy) + kQuantityPlusRelDy720 * s;

    bool has_best = false;
    double best_dist = 1e9;
    QuantityPlusButtonHit best_hit{};

    for (const auto& c : comps) {
        if (c.area < min_area || c.w < min_w || c.w > max_w || c.h < min_h || c.h > max_h) {
            continue;
        }
        const double aspect = static_cast<double>(c.w) / static_cast<double>(std::max(1, c.h));
        const double fill = static_cast<double>(c.area) / static_cast<double>(std::max(1, c.w * c.h));
        if (aspect < 0.65 || aspect > 1.45 || fill < 0.40 || fill > 0.88) {
            continue;
        }

        // 计算白色圆盘像素质心，保证与实机标定圆心一致。
        double sum_x = 0.0;
        double sum_y = 0.0;
        int cnt = 0;
        for (int yy = c.y; yy < c.y + c.h; ++yy) {
            const std::uint8_t* mr = white_mask.row(yy);
            for (int xx = c.x; xx < c.x + c.w; ++xx) {
                if (mr[xx] != 0) {
                    sum_x += static_cast<double>(xx);
                    sum_y += static_cast<double>(yy);
                    ++cnt;
                }
            }
        }
        if (cnt <= 0) continue;
        const double cx_roi = sum_x / static_cast<double>(cnt);
        const double cy_roi = sum_y / static_cast<double>(cnt);
        const int icx_roi = static_cast<int>(std::lround(cx_roi));
        const int icy_roi = static_cast<int>(std::lround(cy_roi));
        if (icx_roi - rad < 0 || icx_roi + rad >= roi_w ||
            icy_roi - rad < 0 || icy_roi + rad >= roi_h) {
            continue;
        }

        double diag_sum = 0.0;
        double cross_sum = 0.0;
        int diag_cnt = 0;
        int cross_cnt = 0;
        for (int dy = -rad; dy <= rad; ++dy) {
            for (int dx = -rad; dx <= rad; ++dx) {
                const double rx = static_cast<double>(dx) / s;
                const double ry = static_cast<double>(dy) / s;
                const double adx = std::abs(rx);
                const double ady = std::abs(ry);
                const double d = std::hypot(rx, ry);
                const bool is_cross = (adx <= 2.0 && ady <= 6.0) || (ady <= 2.0 && adx <= 6.0);
                const bool is_diag = (d >= 6.0 && d <= 11.0 && adx >= 4.0 && ady >= 4.0);
                if (!is_cross && !is_diag) continue;
                const std::uint8_t* p = roi_view.ptr(icx_roi + dx, icy_roi + dy);
                const double v = static_cast<double>(std::max({p[0], p[1], p[2]}));
                if (is_cross) {
                    cross_sum += v;
                    ++cross_cnt;
                } else {
                    diag_sum += v;
                    ++diag_cnt;
                }
            }
        }
        if (diag_cnt <= 0 || cross_cnt <= 0) continue;
        const double diag_v = diag_sum / static_cast<double>(diag_cnt);
        const double cross_v = cross_sum / static_cast<double>(cross_cnt);
        const double contrast = diag_v - cross_v;
        if (diag_v < kQuantityPlusDiagMinVal || cross_v > kQuantityPlusCrossMaxVal ||
            contrast < kQuantityPlusContrastMin) {
            continue;
        }

        const int abs_cx = x0 + static_cast<int>(std::lround(cx_roi * x_ratio));
        const int abs_cy = y0 + icy_roi;
        const double dist = std::hypot(static_cast<double>(abs_cx) - expected_cx,
                                       static_cast<double>(abs_cy) - expected_cy);
        QuantityPlusButtonHit cand{
            {abs_cx, abs_cy},
            {
                x0 + static_cast<int>(std::lround(static_cast<double>(c.x) * x_ratio)),
                y0 + c.y,
                std::max(1, static_cast<int>(std::lround(static_cast<double>(c.w) * x_ratio))),
                c.h,
            },
            contrast,
            diag_v,
            cross_v,
        };
        if (!has_best || dist < best_dist || (std::abs(dist - best_dist) < 1.0 && contrast > best_hit.contrast)) {
            has_best = true;
            best_dist = dist;
            best_hit = cand;
        }
    }
    return has_best ? std::optional<QuantityPlusButtonHit>(best_hit) : std::nullopt;
}

std::optional<int> MobileCookingVision::parse_quantity_bubble_ocr_text(std::string_view text) noexcept {
    // 严格提取气泡内单一有效份数 [1..5]：排除 0、>=6 或多位数串读。
    int found = -1;
    int digits = 0;
    for (unsigned char ch : text) {
        if (ch >= '0' && ch <= '9') {
            if (++digits > 1) return std::nullopt;
            found = static_cast<int>(ch - '0');
        }
    }
    if (digits == 1 && found >= 1 && found <= kCookMaxBatch) {
        return found;
    }
    return std::nullopt;
}

std::optional<QuantityBubbleHit> MobileCookingVision::detect_quantity_bubble(
    const ImageView& frame,
    const CoordMapper& mapper,
    const std::optional<CookStartButtonHit>& cook_btn) const {
    if (frame.empty() || frame.channels() < 3) return std::nullopt;
    const auto btn = cook_btn.has_value() ? cook_btn : detect_cook_button(frame, mapper);
    if (!btn.has_value()) return std::nullopt;

    const double s = std::max(0.25, mapper.scale());
    const int cy = btn->click_pt.y;
    const int hud_shift_px = static_cast<int>(std::lround(compute_right_hud_shift_px(mapper, btn)));
    const Point minus_pt = mapper.map_point(kQuantityMinusPoint720);
    const Point plus_pt = mapper.map_point(kQuantityPlusPoint720);
    const int shifted_minus_x = minus_pt.x + hud_shift_px;
    const int shifted_plus_x = plus_pt.x + hud_shift_px;
    const int pad_x = static_cast<int>(std::lround(16.0 * s));
    const int x0 = std::clamp(std::min(shifted_minus_x, shifted_plus_x) - pad_x, 0, frame.width());
    const int x1 = std::clamp(std::min(btn->box.x, std::max(shifted_minus_x, shifted_plus_x) + pad_x), x0, frame.width());
    const int y0 = std::clamp(cy - static_cast<int>(std::lround(50.0 * s)), 0, frame.height());
    const int y1 = std::clamp(cy - static_cast<int>(std::lround(10.0 * s)), y0, frame.height());
    const int band_w = x1 - x0;
    const int band_h = y1 - y0;
    if (band_w < 8 || band_h < 6) return std::nullopt;

    const ImageView band = frame.subview({x0, y0, band_w, band_h});
    const Image hsv = bgr_to_hsv(band);
    if (hsv.empty()) return std::nullopt;

    // #1687：滑块处于低份数位置时，黄棕色背景会与暗黄阈值连通至带区左缘导致超宽漏读。
    // 先筛选高饱和高亮核心填充 (S>=120, V>=210)，确认可读气泡即早停；否则回落 (S>=90, V>=170) 保留暗淡条存在证据。
    struct SvTier {
        std::uint8_t min_sat;
        std::uint8_t min_val;
    };
    static constexpr std::array<SvTier, 2> kTiers = {{{120, 210}, {90, 170}}};
    const double inv_s = 1.0 / s;
    const double inv_s2 = inv_s * inv_s;

    std::optional<QuantityBubbleHit> bubble;
    Image yellow_mask(band_w, band_h, PixelFormat::Gray8, 0);
    for (const auto& tier : kTiers) {
        for (int y = 0; y < band_h; ++y) {
            const std::uint8_t* hrow = hsv.row(y);
            std::uint8_t* mrow = yellow_mask.row(y);
            for (int x = 0; x < band_w; ++x) {
                const std::uint8_t h = hrow[x * 3 + 0];
                const std::uint8_t sat = hrow[x * 3 + 1];
                const std::uint8_t val = hrow[x * 3 + 2];
                mrow[x] = (h >= 15 && h <= 35 && sat >= tier.min_sat && val >= tier.min_val) ? 255u : 0u;
            }
        }
        const auto comps = connected_components(yellow_mask.view());
        if (comps.empty()) continue;
        const auto best_it = std::max_element(
            comps.begin(), comps.end(), [](const auto& a, const auto& b) { return a.area < b.area; });
        const int bx = x0 + best_it->x;
        const int by = y0 + best_it->y;
        const int bw = best_it->w;
        const int bh = best_it->h;
        const double area_720 = static_cast<double>(best_it->area) * inv_s2;
        const double width_720 = static_cast<double>(bw) * inv_s;
        const bool readable = (area_720 >= kCountBubbleReadArea720 && width_720 <= kCountBubbleMaxWidth720);

        const int ix = bx + static_cast<int>(std::lround(6.0 * s));
        const int iy = by + static_cast<int>(std::lround(2.0 * s));
        const int iw = std::max(static_cast<int>(std::lround(8.0 * s)), bw - static_cast<int>(std::lround(12.0 * s)));
        const int ih = std::max(static_cast<int>(std::lround(8.0 * s)), bh - static_cast<int>(std::lround(9.0 * s)));

        QuantityBubbleHit hit{};
        hit.box = Rect{bx, by, bw, bh}.clamped(frame.width(), frame.height());
        hit.inner_ocr_box = Rect{ix, iy, iw, ih}.clamped(frame.width(), frame.height());
        hit.area_px = best_it->area;
        hit.area_720 = area_720;
        hit.width_720 = width_720;
        hit.readable = readable;
        bubble = hit;
        if (readable) {
            break;
        }
    }
    return bubble;
}

std::optional<int> MobileCookingVision::read_batch_quantity(
    const ImageView& frame,
    const CoordMapper& mapper,
    IOcrProvider* ocr,
    const std::optional<CookStartButtonHit>& cook_btn) const {
    if (ocr == nullptr) return std::nullopt;
    const auto bubble = detect_quantity_bubble(frame, mapper, cook_btn);
    if (!bubble.has_value() || !bubble->readable || bubble->inner_ocr_box.empty()) {
        return std::nullopt;
    }
    auto parse_bubble_hits = [](const std::vector<OcrHit>& hits) -> std::optional<int> {
        for (const auto& h : hits) {
            if (const auto parsed = parse_quantity_bubble_ocr_text(h.text); parsed.has_value()) {
                return parsed;
            }
        }
        std::string joined;
        for (const auto& h : hits) {
            joined += h.text;
        }
        return parse_quantity_bubble_ocr_text(joined);
    };
    // 紧致内缩气泡单行数字：优先 only_rec=true 跳过 DBNet 检测，未解析出合法份数时自动回退 det+rec 保零退化。
    if (const auto fast = parse_bubble_hits(
            ocr->recognize(frame, bubble->inner_ocr_box, OcrOptions{.only_rec = true}));
        fast.has_value()) {
        return fast;
    }
    return parse_bubble_hits(ocr->recognize(frame, bubble->inner_ocr_box));
}

MobileIngredientSlot MobileCookingVision::classify_slot_bg_pixels(
    const std::vector<std::array<double, 3>>& bgr_pixels) {
    MobileIngredientSlot out{};
    if (bgr_pixels.empty()) return out;

    int n_purple = 0;
    int n_gold = 0;
    int n_blue = 0;
    int n_normal = 0;
    int n_chromatic_other = 0;

    for (const auto& px : bgr_pixels) {
        const double b = px[0], g = px[1], r = px[2];
        const double max_c = std::max({b, g, r});
        const double min_c = std::min({b, g, r});

        const bool is_purple =
            (dist3_bgr(px, CookingDetector::kSlotSwatchPurpleBgr) <= 24.0) ||
            ((b - g) >= 16.0 && (r - g) >= 14.0 && max_c >= 100.0 && max_c <= 215.0);
        const bool is_gold =
            (dist3_bgr(px, CookingDetector::kSlotSwatchGoldBgr) <= 28.0) ||
            ((r - b) >= 90.0 && (g - b) >= 65.0 && r >= 155.0 && g >= 120.0 && b <= 115.0);
        const bool is_blue =
            !is_purple && !is_gold &&
            ((dist3_bgr(px, CookingDetector::kSlotSwatchBlueBgr) <= 24.0) ||
             ((b - r) >= 35.0 && (g - r) >= 30.0 && std::abs(b - g) <= 22.0 && b >= 145.0 && b <= 220.0));
        const bool is_normal =
            !is_purple && !is_gold && !is_blue &&
            ((dist3_bgr(px, CookingDetector::kSlotSwatchNormalBgr) <= 22.0) ||
             ((max_c - min_c) <= 18.0 && max_c >= 172.0 && max_c <= 228.0));

        if (is_purple) ++n_purple;
        if (is_gold) ++n_gold;
        if (is_blue) ++n_blue;
        if (is_normal) ++n_normal;

        const auto cb = static_cast<std::uint8_t>(std::clamp(std::lround(b), 0L, 255L));
        const auto cg = static_cast<std::uint8_t>(std::clamp(std::lround(g), 0L, 255L));
        const auto cr = static_cast<std::uint8_t>(std::clamp(std::lround(r), 0L, 255L));
        std::uint8_t h = 0, sat = 0, v = 0;
        bgr_to_hsv_pixel(cb, cg, cr, h, sat, v);
        if (!is_purple && !is_gold && !is_blue && !is_normal && sat >= 55 && v >= 85) {
            ++n_chromatic_other;
        }
    }

    const double inv = 1.0 / static_cast<double>(bgr_pixels.size());
    out.purple_ratio = static_cast<double>(n_purple) * inv;
    out.gold_ratio = static_cast<double>(n_gold) * inv;
    out.blue_ratio = static_cast<double>(n_blue) * inv;
    out.normal_ratio = static_cast<double>(n_normal) * inv;
    out.chromatic_other_ratio = static_cast<double>(n_chromatic_other) * inv;
    // 防焕彩已改为普适的「原生焕彩确认弹窗 + OCR/角标 Fail-Closed 拦截」，
    // 实机右侧槽位中的焕彩生物底盘为普通品质纯色，不再依赖槽位多色相/颜色变化猜测 Radiant。
    out.distinct_hue_buckets = 0;

    if (out.gold_ratio >= CookingDetector::kSlotNormalMinRatio &&
        out.purple_ratio < CookingDetector::kSlotRareContaminationMax &&
        out.blue_ratio < 0.12 && out.chromatic_other_ratio < 0.15) {
        out.rarity = MobileCookSlotRarity::Gold;
    } else if (out.purple_ratio >= CookingDetector::kSlotNormalMinRatio &&
               out.gold_ratio < CookingDetector::kSlotRareContaminationMax &&
               out.blue_ratio < 0.12 && out.chromatic_other_ratio < 0.15) {
        out.rarity = MobileCookSlotRarity::Purple;
    } else if (out.blue_ratio >= CookingDetector::kSlotNormalMinRatio &&
               out.purple_ratio < CookingDetector::kSlotRareContaminationMax &&
               out.gold_ratio < CookingDetector::kSlotRareContaminationMax &&
               out.chromatic_other_ratio < 0.15) {
        out.rarity = MobileCookSlotRarity::Blue;
    } else if (out.normal_ratio >= CookingDetector::kSlotNormalMinRatio &&
               out.purple_ratio < CookingDetector::kSlotRareContaminationMax &&
               out.gold_ratio < CookingDetector::kSlotRareContaminationMax &&
               out.blue_ratio < CookingDetector::kSlotRareContaminationMax &&
               out.chromatic_other_ratio < 0.15) {
        out.rarity = MobileCookSlotRarity::Normal;
    } else {
        out.rarity = MobileCookSlotRarity::Unknown;
    }
    return out;
}

MobileCookSlotRarity MobileCookingVision::fuse_slot_rarity_fail_closed(
    MobileCookSlotRarity pixel_rarity,
    const BackpackSlotEmbedding& neural,
    bool* neural_vetoed_out) noexcept {
    if (neural_vetoed_out != nullptr) {
        *neural_vetoed_out = false;
    }
    for (float p : neural.rarity_probs) {
        if (!std::isfinite(p)) {
            return pixel_rarity;
        }
    }

    // 1) 若显式传入 Radiant 仍维持拦截红线；烹饪槽位中焕彩生物与普通生物共享品质底色，
    //    不再以背包神经模型 P(Radiant) 猜测槽位焕彩，统一由开火后原生焕彩确认弹窗权威拦截。
    if (pixel_rarity == MobileCookSlotRarity::Radiant) {
        return MobileCookSlotRarity::Radiant;
    }

    auto index_to_rarity = [](int idx) noexcept -> MobileCookSlotRarity {
        switch (idx) {
        case 0: return MobileCookSlotRarity::Normal;
        case 1: return MobileCookSlotRarity::Blue;
        case 2: return MobileCookSlotRarity::Purple;
        case 3: return MobileCookSlotRarity::Gold;
        default: return MobileCookSlotRarity::Unknown;
        }
    };
    auto rarity_to_index = [](MobileCookSlotRarity r) noexcept -> int {
        switch (r) {
        case MobileCookSlotRarity::Normal: return 0;
        case MobileCookSlotRarity::Blue: return 1;
        case MobileCookSlotRarity::Purple: return 2;
        case MobileCookSlotRarity::Gold: return 3;
        default: return -1;
        }
    };

    int best_idx = 0;
    float best_prob = neural.rarity_probs[0];
    for (int i = 1; i < 4; ++i) {
        if (neural.rarity_probs[static_cast<std::size_t>(i)] > best_prob) {
            best_prob = neural.rarity_probs[static_cast<std::size_t>(i)];
            best_idx = i;
        }
    }

    // 2) 像素 Unknown 救援（外圈遮挡或重色偏）：仅在四档品质置信度 P >= 0.90 时放行救援。
    if (pixel_rarity == MobileCookSlotRarity::Unknown) {
        if (best_prob >= 0.90f) {
            return index_to_rarity(best_idx);
        }
        return MobileCookSlotRarity::Unknown;
    }

    // 3) 双方已知（Normal/Blue/Purple/Gold）：仅允许神经以 P >= 0.75 上调至更严格品质，绝不放宽像素拦截。
    const int pixel_idx = rarity_to_index(pixel_rarity);
    if (pixel_idx >= 0 && best_prob >= 0.75f && best_idx > pixel_idx) {
        if (neural_vetoed_out != nullptr) {
            *neural_vetoed_out = true;
        }
        return index_to_rarity(best_idx);
    }
    return pixel_rarity;
}

MobileSlotSafetyReport MobileCookingVision::inspect_slots(
    const ImageView& frame_bgr,
    const CoordMapper& mapper,
    CookMaxQuality max_quality,
    const std::optional<CookStartButtonHit>& cook_btn,
    const BackpackItemRecognizer* recognizer,
    bool crab_guard_enabled,
    const std::vector<std::string>& excluded_items) {
    MobileSlotSafetyReport rep{};
    rep.max_quality = max_quality;

    const std::vector<std::string> clean_excluded = sanitize_excluded_items(excluded_items);
    const bool has_excluded_items = !clean_excluded.empty();
    const bool use_neural =
        (recognizer != nullptr) && recognizer->ready() && !recognizer->circuit_open();
    // Fail-Closed 红线：配置了非空禁用物品清单但模型/原型库/目录未就绪或已熔断时，严禁静默放行。
    const bool excluded_model_ready =
        use_neural && recognizer->bank_ready() && recognizer->bank().has_catalog();
    if (has_excluded_items && !excluded_model_ready) {
        rep.blocked_reason = "excluded_item_model_unavailable";
        return rep;
    }

    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        rep.blocked_reason = "no_slots";
        return rep;
    }

    const double s = std::max(0.25, mapper.scale());
    const double vs = std::max(0.50, mapper.vertical_scale());
    const int rad = std::max(10, static_cast<int>(std::lround(kSlotPatchRadius720 * s)));
    const int nms_dy = std::max(14, static_cast<int>(std::lround(kSlotNmsMinDy720 * s * vs)));
    const int probe_dx = std::max(6, static_cast<int>(std::lround(kSlotProbeDx720 * s)));
    constexpr double kRimMinRatio = 0.62;
    constexpr double kRimMinContrast = 24.0;
    constexpr double kRadToDeg = 180.0 / 3.14159265358979323846;

    // 移动端实机标定左弧采样环：r_rim = 38..41, r_bg = 29..33（非 16:9 窄屏按 vs 适配椭圆纵轴）。
    std::vector<std::pair<int, int>> rim_offs;
    std::vector<std::pair<int, int>> bg_offs;
    const double r_rim_lo = kSlotRimRadiusLo720 * s;
    const double r_rim_hi = kSlotRimRadiusHi720 * s;
    const double r_bg_lo = kSlotBgRadiusLo720 * s;
    const double r_bg_hi = kSlotBgRadiusHi720 * s;
    for (int dy = -rad; dy <= rad; ++dy) {
        for (int dx = -rad; dx <= rad; ++dx) {
            const double ang = std::atan2(static_cast<double>(dy), static_cast<double>(dx)) * kRadToDeg;
            if (ang < 100.0 && ang > -90.0) continue;
            const double d = std::hypot(static_cast<double>(dx), static_cast<double>(dy) / vs);
            if (d >= r_rim_lo && d <= r_rim_hi) rim_offs.emplace_back(dx, dy);
            if (d >= r_bg_lo && d <= r_bg_hi) bg_offs.emplace_back(dx, dy);
        }
    }
    if (rim_offs.empty() || bg_offs.empty()) {
        rep.blocked_reason = "no_slots";
        return rep;
    }

    // 构造 x 候选列：始终保留 0dbfbf43 标定 9 点扫描带 [-95, -79]；
    // 仅当同帧已命中真实「开始烹饪」按钮时，叠加基于按钮水平位置与右缘的限幅紧凑候选带，兼容折叠屏安全区右 HUD 整体左移且大世界零误报。
    std::vector<int> scan_xs;
    scan_xs.reserve(24);
    auto push_scan_x = [&](int x) {
        if (x - rad < 0 || x + rad >= frame_bgr.width()) return;
        if (std::find(scan_xs.begin(), scan_xs.end(), x) == scan_xs.end()) {
            scan_xs.push_back(x);
        }
    };
    for (double rdx : kSlotRightDxCandidates720) {
        push_scan_x(mapper.map_point({Anchor::TopRight, rdx, 317.0}).x);
    }

    const double hud_shift = compute_right_hud_shift_px(mapper, cook_btn);
    if (cook_btn.has_value() && cook_btn->box.w > 0) {
        const double nominal_x = static_cast<double>(mapper.map_point({Anchor::TopRight, -87.0, 317.0}).x);
        const double min_dyn_x = nominal_x + kRightHudShiftMin720 * s;
        const double max_dyn_x = nominal_x + kRightHudShiftMax720 * s;
        static constexpr std::array<double, 7> kDynBandOffsets720{0.0, -2.0, 2.0, -4.0, 4.0, -6.0, 6.0};

        const std::array<double, 3> anchors = {
            static_cast<double>(cook_btn->box.x) + kSlotFromBtnLeftDx720 * s,
            static_cast<double>(cook_btn->box.x + cook_btn->box.w) + kSlotFromBtnRightDx720 * s,
            nominal_x + hud_shift,
        };
        for (double anchor_x : anchors) {
            if (anchor_x < min_dyn_x || anchor_x > max_dyn_x) continue;
            for (double off720 : kDynBandOffsets720) {
                push_scan_x(static_cast<int>(std::lround(anchor_x + off720 * s)));
            }
        }
    }

    // 在实测首槽参考点 (-87 + shift, 317) 采样 p0 原始 BGR，供 no_slots 时快速判别亮度淡入/通道序/偏移问题。
    {
        const Point base_ref = mapper.map_point({Anchor::TopRight, -87.0, 317.0});
        const int ref_x = std::clamp(
            base_ref.x + static_cast<int>(std::lround(hud_shift)), 0, std::max(0, frame_bgr.width() - 1));
        const int ref_px = ref_x - probe_dx;
        if (ref_px >= 0 && ref_px < frame_bgr.width() && base_ref.y >= 0 && base_ref.y < frame_bgr.height()) {
            const std::uint8_t* rp0 = frame_bgr.ptr(ref_px, base_ref.y);
            rep.sample_p0_bgr = {static_cast<int>(rp0[0]), static_cast<int>(rp0[1]), static_cast<int>(rp0[2])};
        }
    }

    struct SlotCand { double score; int cx; int cy; };
    std::vector<SlotCand> cands;
    for (int y720 = kSlotScanYMin720; y720 <= kSlotScanYMax720; y720 += 2) {
        const int cy = mapper.map_point({Anchor::TopRight, -87.0, static_cast<double>(y720)}).y;
        if (cy - rad < 0 || cy + rad >= frame_bgr.height()) continue;
        double best_sc = 0.0;
        int best_cx = 0;
        int best_cy = 0;
        for (int cx : scan_xs) {
            const Point c{cx, cy};
            // 3 点抗抖探针（probe_dx 及 ±1px 任一点命中高白奶油描边即进入完整左弧校验），消除 1~2px 圆心抖动漏检。
            bool p0_ok = false;
            for (int jitter : {0, 1, -1}) {
                const int px = c.x - probe_dx + jitter;
                if (px < 0 || px >= frame_bgr.width()) continue;
                const std::uint8_t* p0 = frame_bgr.ptr(px, c.y);
                if (p0[0] > 195 && p0[1] > 215 && p0[2] > 220) {
                    p0_ok = true;
                    break;
                }
            }
            if (!p0_ok) continue;
            ++rep.p0_pass_count;

            int rim_ok = 0;
            double rim_mean[3] = {0.0, 0.0, 0.0};
            for (const auto& [ox, oy] : rim_offs) {
                const std::uint8_t* p = frame_bgr.ptr(c.x + ox, c.y + oy);
                if (p[0] > 200 && p[1] > 220 && p[2] > 225) ++rim_ok;
                rim_mean[0] += p[0];
                rim_mean[1] += p[1];
                rim_mean[2] += p[2];
            }
            const double rim_ratio = static_cast<double>(rim_ok) / static_cast<double>(rim_offs.size());

            double bg_mean[3] = {0.0, 0.0, 0.0};
            for (const auto& [ox, oy] : bg_offs) {
                const std::uint8_t* p = frame_bgr.ptr(c.x + ox, c.y + oy);
                bg_mean[0] += p[0];
                bg_mean[1] += p[1];
                bg_mean[2] += p[2];
            }
            const double inv_rim = 1.0 / static_cast<double>(rim_offs.size());
            const double inv_bg = 1.0 / static_cast<double>(bg_offs.size());
            const double d0 = rim_mean[0] * inv_rim - bg_mean[0] * inv_bg;
            const double d1 = rim_mean[1] * inv_rim - bg_mean[1] * inv_bg;
            const double d2 = rim_mean[2] * inv_rim - bg_mean[2] * inv_bg;
            const double contrast = std::sqrt(d0 * d0 + d1 * d1 + d2 * d2);

            if (rim_ratio > rep.best_probe_rim_ratio ||
                (std::abs(rim_ratio - rep.best_probe_rim_ratio) <= 1e-6 && contrast > rep.best_probe_contrast)) {
                rep.best_probe_rim_ratio = rim_ratio;
                rep.best_probe_contrast = contrast;
                rep.best_probe_center = c;
            }
            if (rim_ratio < kRimMinRatio) continue;
            if (contrast < kRimMinContrast) continue;

            if (rim_ratio > best_sc) {
                best_sc = rim_ratio;
                best_cx = c.x;
                best_cy = c.y;
            }
        }
        if (best_sc >= kRimMinRatio) {
            cands.push_back({best_sc, best_cx, best_cy});
        }
    }

    std::sort(cands.begin(), cands.end(), [](const SlotCand& a, const SlotCand& b) {
        return a.score > b.score;
    });
    std::vector<SlotCand> picked;
    for (const auto& c : cands) {
        bool clash = false;
        for (const auto& p : picked) {
            if (std::abs(c.cy - p.cy) < nms_dy) {
                clash = true;
                break;
            }
        }
        if (!clash) picked.push_back(c);
    }
    std::sort(picked.begin(), picked.end(), [](const SlotCand& a, const SlotCand& b) {
        return a.cy < b.cy;
    });

    // 720P 标定 64x64（半径 32 < r_rim=38），完整覆盖食材图标与内背景底盘且避开白色外圈。
    const int neural_crop_side = std::max(8, static_cast<int>(std::lround(64.0 * s)));
    bool excluded_infer_failed = false;

    std::vector<std::array<double, 3>> bg_px;
    bg_px.reserve(bg_offs.size());
    for (const auto& c : picked) {
        bg_px.clear();
        for (const auto& [ox, oy] : bg_offs) {
            const std::uint8_t* p = frame_bgr.ptr(c.cx + ox, c.cy + oy);
            bg_px.push_back({static_cast<double>(p[0]), static_cast<double>(p[1]), static_cast<double>(p[2])});
        }
        MobileIngredientSlot ins = classify_slot_bg_pixels(bg_px);
        ins.center = {c.cx, c.cy};
        ins.rim_score = c.score;

        if (use_neural) {
            const Rect slot_crop = Rect{
                c.cx - neural_crop_side / 2,
                c.cy - neural_crop_side / 2,
                neural_crop_side,
                neural_crop_side,
            }.clamped(frame_bgr.width(), frame_bgr.height());
            if (!slot_crop.empty()) {
                if (const auto emb = recognizer->extract_embedding(frame_bgr, slot_crop); emb.has_value()) {
                    bool neural_vetoed = false;
                    ins.rarity = fuse_slot_rarity_fail_closed(ins.rarity, *emb, &neural_vetoed);
                    ins.neural_vetoed = neural_vetoed;

                    // 复用同一次 extract_embedding 产出的 128-D 特征执行螃蟹护栏与禁用清单检索（0 额外模型推理）。
                    if ((crab_guard_enabled || has_excluded_items) && recognizer->bank_ready()) {
                        BackpackScanOptions scan_opts{};
                        scan_opts.tabs = {"Creatures", "Consumables", "Planting"};
                        scan_opts.exclude_cards = true;
                        const BackpackBankMatch m = recognizer->bank().match(emb->emb.data(), scan_opts);
                        if (crab_guard_enabled && is_crab_bank_match(recognizer->bank(), m)) {
                            ins.crab_blocked = true;
                        }
                        if (has_excluded_items) {
                            BackpackCatalogEntry top1_entry{};
                            std::string matched_rule;
                            if (is_excluded_bank_match(
                                    recognizer->bank(), m, clean_excluded, top1_entry, matched_rule)) {
                                ins.excluded_blocked = true;
                                ins.matched_item_id = top1_entry.item_id;
                                ins.matched_item_name = std::move(top1_entry.canonical_name);
                                ins.matched_item_cos = m.top1_cos;
                                ins.matched_excluded_rule = std::move(matched_rule);
                            }
                        }
                    }
                } else if (has_excluded_items) {
                    excluded_infer_failed = true;
                }
            } else if (has_excluded_items) {
                excluded_infer_failed = true;
            }
        }
        rep.slots.push_back(std::move(ins));
    }

    if (rep.slots.empty()) {
        rep.blocked_reason = "no_slots";
        return rep;
    }
    for (const auto& sl : rep.slots) {
        if (sl.rarity == MobileCookSlotRarity::Radiant) {
            rep.blocked_reason = "radiant_slot";
            return rep;
        }
    }
    // 禁用物品一票否决（优先级高于 max_quality，White/Blue/Purple/Gold 任意档位均绝对拦截且无显式菜谱豁免）。
    if (has_excluded_items) {
        for (std::size_t i = 0; i < rep.slots.size(); ++i) {
            const auto& sl = rep.slots[i];
            if (sl.excluded_blocked) {
                rep.blocked_reason = "excluded_item_slot";
                rep.excluded_slot_index = static_cast<int>(i) + 1;
                rep.excluded_item_id = sl.matched_item_id;
                rep.excluded_item_name = sl.matched_item_name;
                rep.excluded_item_cos = sl.matched_item_cos;
                rep.excluded_rule = sl.matched_excluded_rule;
                return rep;
            }
        }
        if (excluded_infer_failed || recognizer->circuit_open()) {
            rep.blocked_reason = "excluded_item_model_unavailable";
            return rep;
        }
    }
    if (!is_slot_rarity_allowed(MobileCookSlotRarity::Gold, max_quality)) {
        for (const auto& sl : rep.slots) {
            if (sl.rarity == MobileCookSlotRarity::Gold || sl.gold_ratio >= CookingDetector::kSlotRareBlockRatio) {
                rep.blocked_reason = "gold_slot";
                return rep;
            }
        }
    }
    if (!is_slot_rarity_allowed(MobileCookSlotRarity::Purple, max_quality)) {
        for (const auto& sl : rep.slots) {
            if (sl.rarity == MobileCookSlotRarity::Purple || sl.purple_ratio >= CookingDetector::kSlotRareBlockRatio) {
                rep.blocked_reason = "purple_slot";
                return rep;
            }
        }
    }
    if (!is_slot_rarity_allowed(MobileCookSlotRarity::Blue, max_quality)) {
        for (const auto& sl : rep.slots) {
            if (sl.rarity == MobileCookSlotRarity::Blue || sl.blue_ratio >= CookingDetector::kSlotRareBlockRatio) {
                rep.blocked_reason = "blue_slot";
                return rep;
            }
        }
    }
    for (const auto& sl : rep.slots) {
        if (!is_slot_rarity_allowed(sl.rarity, max_quality)) {
            rep.blocked_reason = "unknown_slot";
            return rep;
        }
    }
    if (crab_guard_enabled) {
        for (const auto& sl : rep.slots) {
            if (sl.crab_blocked) {
                rep.blocked_reason = "crab_slot";
                return rep;
            }
        }
    }
    rep.allowed = true;
    return rep;
}

} // namespace petit
