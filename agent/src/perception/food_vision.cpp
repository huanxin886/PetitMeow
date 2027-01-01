#include "petit/food_vision.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

#include "petit/common/math/angle.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/vision/color.hpp"
#include "petit/common/vision/connected_components.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/png_loader.hpp"
#include "petit/zh_text.hpp"

namespace petit {

namespace {

std::string join_trimmed(const std::vector<std::string>& texts) {
    std::string out;
    for (const auto& t : texts) {
        const std::string_view trimmed = common::trim_ascii_view(t);
        if (!trimmed.empty()) {
            out.append(trimmed);
        }
    }
    return out;
}

template <perception::LexiconCategory... Cats>
const std::vector<std::string_view>& cached_lexicon_views() {
    static const std::vector<std::string_view> kViews = [] {
        std::vector<std::string_view> out;
        const auto& lex = perception::default_ui_lexicon();
        auto append_cat = [&](perception::LexiconCategory cat) {
            for (const auto& w : lex.keywords(cat)) {
                out.emplace_back(w);
            }
        };
        (append_cat(Cats), ...);
        return out;
    }();
    return kViews;
}

} // namespace

const std::vector<std::string_view>& no_stamina_keywords() {
    return cached_lexicon_views<perception::LexiconCategory::NoStamina>();
}

const std::vector<std::string_view>& bag_full_keywords() {
    return cached_lexicon_views<perception::LexiconCategory::BagFull,
                                perception::LexiconCategory::ToolBroken,
                                perception::LexiconCategory::NoBait>();
}

const std::vector<std::string_view>& reject_cast_keywords() {
    return cached_lexicon_views<perception::LexiconCategory::RejectCast>();
}

const std::vector<std::string_view>& line_snap_keywords() {
    return cached_lexicon_views<perception::LexiconCategory::LineSnap>();
}

const std::vector<std::string_view>& overeat_confirm_keywords() {
    return cached_lexicon_views<perception::LexiconCategory::OvereatConfirm>();
}

const std::vector<std::string_view>& overeat_continue_keywords() {
    return cached_lexicon_views<perception::LexiconCategory::OvereatContinue>();
}

const std::vector<std::string_view>& overeat_cancel_keywords() {
    return cached_lexicon_views<perception::LexiconCategory::OvereatCancel>();
}

const std::vector<std::string_view>& blocking_overlay_prompt_keywords() {
    return cached_lexicon_views<perception::LexiconCategory::BlockingOverlayPrompt>();
}

const std::vector<std::string_view>& blocking_overlay_title_keywords() {
    return cached_lexicon_views<perception::LexiconCategory::BlockingOverlayTitle>();
}

const std::vector<std::string_view>& blocking_overlay_forbid_keywords() {
    return cached_lexicon_views<perception::LexiconCategory::BlockingOverlayForbid>();
}

const std::vector<std::string_view>& blocking_exit_forbid_keywords() {
    return cached_lexicon_views<perception::LexiconCategory::BlockingExitForbid>();
}

const std::vector<std::string_view>& friend_summary_keywords() {
    return cached_lexicon_views<perception::LexiconCategory::FriendSummary>();
}

bool contains_any_keyword(const std::vector<std::string>& texts,
                          const std::vector<std::string_view>& keywords) {
    const std::string joined = common::to_lower_ascii(normalize_zh_ocr(join_trimmed(texts)));
    if (joined.empty()) {
        return false;
    }
    for (std::string_view kw : keywords) {
        if (kw.empty()) {
            continue;
        }
        const std::string kw_lower = common::to_lower_ascii(normalize_zh_ocr(kw));
        if (joined.find(kw_lower) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool is_no_stamina_texts(const std::vector<std::string>& texts) {
    return perception::default_ui_lexicon().is_no_stamina(texts);
}

bool is_bag_full_texts(const std::vector<std::string>& texts) {
    return perception::default_ui_lexicon().is_bag_or_tool_stop(texts);
}

bool is_reject_cast_texts(const std::vector<std::string>& texts) {
    return perception::default_ui_lexicon().is_reject_cast(texts);
}

bool is_line_snap_texts(const std::vector<std::string>& texts) {
    return perception::default_ui_lexicon().is_line_snap(texts);
}

bool is_overeat_confirm_texts(const std::vector<std::string>& texts) {
    return perception::default_ui_lexicon().is_overeat_confirm(texts);
}

bool is_overeat_continue_texts(const std::vector<std::string>& texts) {
    return perception::default_ui_lexicon().is_overeat_continue(texts);
}

bool is_overeat_cancel_text(std::string_view text) {
    return perception::default_ui_lexicon().is_overeat_cancel(text);
}

bool FoodBagBackoff::record_opening() noexcept {
    ++openings_;
    recovered_streak_ = 0;
    if (openings_ >= limit_ && !tripped_reported_) {
        tripped_reported_ = true;
        return true;
    }
    return false;
}

bool FoodBagBackoff::observe_recovery(bool recovered) noexcept {
    if (!recovered) {
        recovered_streak_ = 0;
        return false;
    }
    if (openings_ <= 0) {
        recovered_streak_ = 0;
        return false;
    }
    ++recovered_streak_;
    if (recovered_streak_ >= kResetRecoveredPolls) {
        reset();
        return true;
    }
    return false;
}

void FoodBagBackoff::reset() noexcept {
    openings_ = 0;
    recovered_streak_ = 0;
    tripped_reported_ = false;
}

void FoodBagGuard::begin_close_sequence() noexcept {
    // 仅重置单次关窗序列的尝试配额与节流时钟，保留 opening_credited_ 确保单轮最多计 1 次误开。
    close_attempts_ = 0;
    next_retry_at_s_ = -1e9;
}

bool FoodBagGuard::should_attempt_close(bool bag_visible, double now_s) noexcept {
    if (!bag_visible) {
        return false;
    }
    saw_bag_ = true;
    if (close_attempts_ >= kMaxCloseAttempts || now_s < next_retry_at_s_) {
        return false;
    }
    ++close_attempts_;
    next_retry_at_s_ = now_s + kCloseRetryGapS;
    return true;
}

bool FoodBagGuard::consume_opening_credit() noexcept {
    if (opening_credited_) {
        return false;
    }
    opening_credited_ = true;
    return true;
}

void FoodBagGuard::reset() noexcept {
    close_attempts_ = 0;
    next_retry_at_s_ = -1e9;
    saw_bag_ = false;
    opening_credited_ = false;
}

Result<bool> FoodVision::load_from_resolver(const ResourceResolver& resolver) {
    // 严禁加载 exploration/food_z_key.png（含 PC [Z] 键帽，移动端不存在）。
    bool loaded_any = false;
    if (const auto p = resolver.resolve_image("exploration/food_zero_mask.png"); p.has_value()) {
        auto img = load_png_file(*p);
        if (!img.ok()) {
            return Result<bool>::failure("加载 food_zero_mask.png 失败: " + img.error);
        }
        set_zero_mask_template(img.value);
        zero_tpl_scale_ = resolver.resolve_image_scale_factor("exploration/food_zero_mask.png");
        loaded_any = true;
    }
    if (const auto p = resolver.resolve_image("exploration/food_empty.png"); p.has_value()) {
        auto img = load_png_file(*p);
        if (!img.ok()) {
            return Result<bool>::failure("加载 food_empty.png 失败: " + img.error);
        }
        set_empty_slot_template(img.value);
        empty_tpl_scale_ = resolver.resolve_image_scale_factor("exploration/food_empty.png");
        loaded_any = true;
    }
    if (const auto p = resolver.resolve_image("exploration/food_no_stamina.png"); p.has_value()) {
        auto img = load_png_file(*p);
        if (!img.ok()) {
            return Result<bool>::failure("加载 food_no_stamina.png 失败: " + img.error);
        }
        set_no_stamina_template(img.value);
        no_stamina_tpl_scale_ = resolver.resolve_image_scale_factor("exploration/food_no_stamina.png");
        loaded_any = true;
    }
    if (const auto p = resolver.resolve_image("exploration/food_bag_tab.png"); p.has_value()) {
        auto img = load_png_file(*p);
        if (!img.ok()) {
            return Result<bool>::failure("加载 food_bag_tab.png 失败: " + img.error);
        }
        set_food_bag_tab_template(img.value);
        bag_tab_tpl_scale_ = resolver.resolve_image_scale_factor("exploration/food_bag_tab.png");
        loaded_any = true;
    }
    if (const auto p = resolver.resolve_image("exploration/food_bag_slot.png"); p.has_value()) {
        auto img = load_png_file(*p);
        if (!img.ok()) {
            return Result<bool>::failure("加载 food_bag_slot.png 失败: " + img.error);
        }
        set_food_bag_slot_template(img.value);
        bag_slot_tpl_scale_ = resolver.resolve_image_scale_factor("exploration/food_bag_slot.png");
        loaded_any = true;
    }
    if (const auto p = resolver.resolve_image("exploration/food_bag_remove.png"); p.has_value()) {
        auto img = load_png_file(*p);
        if (!img.ok()) {
            return Result<bool>::failure("加载 food_bag_remove.png 失败: " + img.error);
        }
        set_food_bag_remove_template(img.value);
        bag_remove_tpl_scale_ = resolver.resolve_image_scale_factor("exploration/food_bag_remove.png");
        loaded_any = true;
    }
    if (const auto p = resolver.resolve_image("exploration/food_portable_entry.png"); p.has_value()) {
        auto img = load_png_file(*p);
        if (!img.ok()) {
            return Result<bool>::failure("加载 food_portable_entry.png 失败: " + img.error);
        }
        set_food_portable_entry_template(img.value);
        portable_entry_tpl_scale_ = resolver.resolve_image_scale_factor("exploration/food_portable_entry.png");
        loaded_any = true;
    }
    return Result<bool>::success(loaded_any);
}

void FoodVision::set_zero_mask_template(const Image& gray_mask) {
    zero_mask_ = to_gray8(gray_mask.view());
    zero_tpl_scale_ = 1.0;
}

void FoodVision::set_empty_slot_template(const Image& image) {
    empty_gray_ = to_gray8(image.view());
    empty_tpl_scale_ = 1.0;
}

void FoodVision::set_no_stamina_template(const Image& image) {
    no_stamina_gray_ = to_gray8(image.view());
    no_stamina_tpl_scale_ = 1.0;
}

void FoodVision::set_food_bag_tab_template(const Image& image) {
    bag_tab_gray_ = to_gray8(image.view());
    bag_tab_tpl_scale_ = 1.0;
}

void FoodVision::set_food_bag_slot_template(const Image& image) {
    bag_slot_gray_ = to_gray8(image.view());
    bag_slot_tpl_scale_ = 1.0;
}

void FoodVision::set_food_bag_remove_template(const Image& image) {
    bag_remove_gray_ = to_gray8(image.view());
    bag_remove_tpl_scale_ = 1.0;
}

void FoodVision::set_food_portable_entry_template(const Image& image) {
    portable_entry_gray_ = to_gray8(image.view());
    portable_entry_tpl_scale_ = 1.0;
}

Image FoodVision::scaled_template(const Image& base_gray, double ui_scale) {
    if (base_gray.empty()) {
        return {};
    }
    if (std::abs(ui_scale - 1.0) < 1e-3) {
        return base_gray;
    }
    const int tw = std::max(4, static_cast<int>(std::lround(base_gray.width() * ui_scale)));
    const int th = std::max(4, static_cast<int>(std::lround(base_gray.height() * ui_scale)));
    return resize(base_gray.view(), tw, th, ui_scale < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
}

double FoodVision::match_hunger_zero_in_roi(const ImageView& frame,
                                            const CoordMapper& mapper,
                                            const Rect& raw_roi,
                                            bool* out_geometry_ok,
                                            bool pre_eat,
                                            Point* out_zero_center) const {
    if (out_geometry_ok != nullptr) {
        *out_geometry_ok = false;
    }
    if (frame.empty() || frame.channels() < 3) {
        return 0.0;
    }
    const Rect roi = raw_roi.clamped(frame.width(), frame.height());
    if (roi.empty()) {
        return 0.0;
    }
    const double s = std::max(0.25, mapper.scale());
    const ImageView crop = frame.subview(roi);
    const int w = crop.width();
    const int h = crop.height();
    const int sc = crop.channels();

    // 1280x720 下移动端实测单个橙色空心 "0" 约 137..153 像素（桌面端约 85 像素），范围放宽至 45..190。
    const int min_px = std::max(12, static_cast<int>(std::lround(45.0 * s * s)));
    const int max_px = std::max(min_px + 1, static_cast<int>(std::lround(190.0 * s * s)));
    const int min_bw = std::max(4, static_cast<int>(std::lround(7.0 * s)));
    const int max_bw = std::max(min_bw, static_cast<int>(std::lround(16.0 * s)));
    const int min_bh = std::max(6, static_cast<int>(std::lround(11.0 * s)));
    const int max_bh = std::max(min_bh, static_cast<int>(std::lround(21.0 * s)));

    auto eval_pass = [&](int max_hue, int min_sat, int min_val, int min_rg_diff,
                         bool& geom_ok, Point& local_center) -> double {
        geom_ok = false;
        Image mask(w, h, 1, 0);
        int px_count = 0;
        int min_x = w;
        int max_x = -1;
        int min_y = h;
        int max_y = -1;
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* row = crop.row(y);
            std::uint8_t* mrow = mask.row(y);
            for (int x = 0; x < w; ++x) {
                const std::uint8_t* p = row + x * sc;
                const int g = static_cast<int>(p[1]);
                const int r = static_cast<int>(p[2]);
                if (min_rg_diff > 0 && (r - g) < min_rg_diff) {
                    continue;
                }
                std::uint8_t hv = 0, sv = 0, vv = 0;
                bgr_to_hsv_pixel(p[0], p[1], p[2], hv, sv, vv);
                if (hv >= 4 && hv <= max_hue && sv >= min_sat && vv >= min_val) {
                    mrow[x] = 255;
                    ++px_count;
                    min_x = std::min(min_x, x);
                    max_x = std::max(max_x, x);
                    min_y = std::min(min_y, y);
                    max_y = std::max(max_y, y);
                }
            }
        }
        if (px_count < min_px || px_count > max_px || max_x < min_x || max_y < min_y) {
            return 0.0;
        }
        const int bw = max_x - min_x + 1;
        const int bh = max_y - min_y + 1;
        // 拒绝两位数（如 "10" / "20" 宽 >= 18px）或扁长噪点。
        if (bw < min_bw || bw > max_bw || bh < min_bh || bh > max_bh) {
            return 0.0;
        }
        // 校验 "0" 中心空心，拒绝实心橙色色块或非零数字。
        const int cx0 = min_x + std::max(1, bw / 3);
        const int cx1 = max_x - std::max(1, bw / 3) + 1;
        const int cy0 = min_y + std::max(2, bh / 3);
        const int cy1 = max_y - std::max(2, bh / 3) + 1;
        if (cx1 > cx0 && cy1 > cy0) {
            const int inner_area = (cx1 - cx0) * (cy1 - cy0);
            const int inner_orange = count_nonzero(mask.view(), {cx0, cy0, cx1 - cx0, cy1 - cy0});
            if (static_cast<double>(inner_orange) / static_cast<double>(inner_area) > 0.35) {
                return 0.0;
            }
        }
        geom_ok = true;
        local_center = Point{roi.x + (min_x + max_x) / 2, roi.y + (min_y + max_y) / 2};
        if (zero_mask_.empty()) {
            // 未提供模板文件时，仅凭橙色空心几何通过给出 0.85 兜底分（高于 0.76）。
            return 0.85;
        }
        const Image tpl = scaled_template(zero_mask_, s * zero_tpl_scale_);
        if (mask.width() < tpl.width() || mask.height() < tpl.height()) {
            return 0.0;
        }
        const MatchResult res = match_template_best(mask.view(), tpl.view(), MatchMethod::CCoeffNormed);
        return (res.valid && std::isfinite(res.score) && res.score <= 1.01) ? std::max(0.0, res.score) : 0.0;
    };

    bool best_geom_ok = false;
    Point best_center{};
    double best_score = eval_pass(/*max_hue=*/22, /*min_sat=*/135, /*min_val=*/135, /*min_rg_diff=*/0,
                                  best_geom_ok, best_center);
    // PR #1025：已确认归零后的进食前复核（pre_eat=true）在默认阈值未命中时，
    // 依次以 R-G >= 58 / 50 的暗色阴影橙核阈值复核，避免鱼塘暗水面下发暗的 "0" 被误判为已恢复。
    if (pre_eat && best_score < kZeroMaskCcThreshold) {
        struct DimPass { int min_sat; int min_val; int min_rg; };
        constexpr DimPass kDimPasses[] = {
            {105, 105, 58},
            {90, 90, 50},
        };
        for (const auto& dp : kDimPasses) {
            bool gok = false;
            Point lc{};
            const double sc_val = eval_pass(/*max_hue=*/24, dp.min_sat, dp.min_val, dp.min_rg, gok, lc);
            if (sc_val > best_score) {
                best_score = sc_val;
                best_geom_ok = gok;
                best_center = lc;
            }
            if (best_score >= kZeroMaskCcThreshold) {
                break;
            }
        }
    }
    if (out_geometry_ok != nullptr) {
        *out_geometry_ok = best_geom_ok;
    }
    if (out_zero_center != nullptr && best_geom_ok) {
        *out_zero_center = best_center;
    }
    return best_score;
}

double FoodVision::match_hunger_zero(const ImageView& frame,
                                     const CoordMapper& mapper,
                                     bool* out_geometry_ok,
                                     bool pre_eat) const {
    const Rect roi = mapper.bottom_anchored_roi("hunger_zero", 0).clamped(frame.width(), frame.height());
    return match_hunger_zero_in_roi(frame, mapper, roi, out_geometry_ok, pre_eat, nullptr);
}

HungerZeroOffsetHit FoodVision::locate_shifted_hunger_zero(const ImageView& frame,
                                                           const CoordMapper& mapper,
                                                           bool pre_eat) const {
    HungerZeroOffsetHit out{};
    if (frame.empty() || frame.channels() < 3) {
        return out;
    }
    // 正常未偏移用户防护：若默认 hunger_zero ROI 已命中，绝不触发偏移重定位！
    bool def_geom = false;
    if (match_hunger_zero(frame, mapper, &def_geom, pre_eat) >= kZeroMaskCcThreshold) {
        return out;
    }
    const double s = std::max(0.25, mapper.scale());
    const Rect def_roi = mapper.bottom_anchored_roi("hunger_zero", 0).clamped(frame.width(), frame.height());
    const Rect def_slot = mapper.bottom_anchored_roi("food_slot", 0).clamped(frame.width(), frame.height());
    if (def_roi.empty() || def_slot.empty()) {
        return out;
    }
    const int def_cx = def_roi.x + def_roi.w / 2;
    const int def_cy = def_roi.y + def_roi.h / 2;
    const int min_shift_x = std::max(10, static_cast<int>(std::lround(18.0 * s)));
    const int step_x = std::max(4, static_cast<int>(std::lround(10.0 * s)));
    const int step_y = std::max(4, static_cast<int>(std::lround(10.0 * s)));
    const int dx_lo = std::max(min_shift_x, static_cast<int>(std::lround(24.0 * s)));
    const int dx_hi = static_cast<int>(std::lround(84.0 * s));
    const int dy_lo = -static_cast<int>(std::lround(28.0 * s));
    const int dy_hi = static_cast<int>(std::lround(20.0 * s));

    double best_score = 0.0;
    Point best_center{};
    for (int dy = dy_lo; dy <= dy_hi; dy += step_y) {
        for (int dx = dx_lo; dx <= dx_hi; dx += step_x) {
            const Rect cand{def_roi.x + dx, def_roi.y + dy, def_roi.w, def_roi.h};
            if (cand.x < 0 || cand.y < 0 || cand.right() > frame.width() || cand.bottom() > frame.height()) {
                continue;
            }
            bool gok = false;
            Point zc{};
            const double sc = match_hunger_zero_in_roi(frame, mapper, cand, &gok, pre_eat, &zc);
            if (gok && sc > best_score) {
                best_score = sc;
                best_center = zc;
            }
        }
    }
    if (best_score < kZeroMaskCcThreshold) {
        return out;
    }
    const int actual_dx = best_center.x - def_cx;
    const int actual_dy = best_center.y - def_cy;
    // 严格显著偏移门槛：偏移 <=18px 视为正常误差，绝不偏离默认坐标。
    if (std::abs(actual_dx) < min_shift_x) {
        return out;
    }
    const Point derived_eat{
        best_center.x + static_cast<int>(std::lround(68.0 * s)),
        best_center.y,
    };
    // 安全区护栏：推导出的茶杯圆盘中心必须严格位于右侧安全内区（远离顶栏背包与底部抛竿大圆）。
    const int min_safe_x = static_cast<int>(std::lround(frame.width() * 0.78));
    const int max_safe_x = frame.width() - std::max(10, static_cast<int>(std::lround(16.0 * s)));
    const int min_safe_y = static_cast<int>(std::lround(145.0 * s));
    const int max_safe_y = static_cast<int>(std::lround(400.0 * s));
    if (derived_eat.x < min_safe_x || derived_eat.x > max_safe_x ||
        derived_eat.y < min_safe_y || derived_eat.y > max_safe_y) {
        return out;
    }
    out.found = true;
    out.score = best_score;
    out.zero_center = best_center;
    out.derived_eat_point = derived_eat;
    out.zero_roi = Rect{best_center.x - def_roi.w / 2, best_center.y - def_roi.h / 2, def_roi.w, def_roi.h}
                       .clamped(frame.width(), frame.height());
    out.slot_roi = Rect{derived_eat.x - def_slot.w / 2, derived_eat.y - def_slot.h / 2, def_slot.w, def_slot.h}
                       .clamped(frame.width(), frame.height());
    out.dx_px = actual_dx;
    out.dy_px = actual_dy;
    return out;
}

double FoodVision::match_low_stamina_toast(const ImageView& frame, const CoordMapper& mapper) const {
    if (no_stamina_gray_.empty() || frame.empty() || frame.channels() < 3) {
        return 0.0;
    }
    const Rect strip_roi = mapper.roi("low_stamina_strip").clamped(frame.width(), frame.height());
    if (strip_roi.empty()) {
        return 0.0;
    }
    const ImageView strip = frame.subview(strip_roi);
    const int sc = strip.channels();
    int dark_cnt = 0;
    const int total = strip.width() * strip.height();
    for (int y = 0; y < strip.height(); ++y) {
        const std::uint8_t* row = strip.row(y);
        for (int x = 0; x < strip.width(); ++x) {
            const int b = row[x * sc + 0];
            const int g = row[x * sc + 1];
            const int r = row[x * sc + 2];
            if (b < 118 && g < 118 && r < 122 && std::abs(r - b) < 35) {
                ++dark_cnt;
            }
        }
    }
    if (total == 0 || static_cast<double>(dark_cnt) / static_cast<double>(total) < 0.45) {
        return 0.0;
    }

    const Rect toast_roi = mapper.roi("low_stamina_toast").clamped(frame.width(), frame.height());
    if (toast_roi.empty()) {
        return 0.0;
    }
    const double s = std::max(0.25, mapper.scale());
    const Image crop_gray = to_gray8(frame.subview(toast_roi));
    const Image tpl = scaled_template(no_stamina_gray_, s * no_stamina_tpl_scale_);
    if (crop_gray.width() < tpl.width() || crop_gray.height() < tpl.height()) {
        return 0.0;
    }

    const MatchResult res = match_template_best(crop_gray.view(), tpl.view(), MatchMethod::CCoeffNormed);
    if (!res.valid || !std::isfinite(res.score) || res.score < kLowStaminaToastCcThreshold) {
        return res.valid ? std::max(0.0, res.score) : 0.0;
    }

    const ImageView patch = crop_gray.subview({res.location.x, res.location.y, tpl.width(), tpl.height()});
    const int margin_rows = std::min(std::max(1, static_cast<int>(std::lround(3.0 * s))), patch.height());
    std::vector<double> margin_vals;
    std::vector<double> all_vals;
    all_vals.reserve(static_cast<std::size_t>(patch.width() * patch.height()));
    for (int y = 0; y < patch.height(); ++y) {
        const std::uint8_t* row = patch.row(y);
        const bool is_margin = (y < margin_rows) || (y >= patch.height() - margin_rows);
        for (int x = 0; x < patch.width(); ++x) {
            const double gv = static_cast<double>(row[x]);
            all_vals.push_back(gv);
            if (is_margin) {
                margin_vals.push_back(gv);
            }
        }
    }
    if (median(std::move(margin_vals)) > 115.0) {
        return 0.0;
    }
    if ((percentile(all_vals, 96.0) - percentile(all_vals, 15.0)) < 65.0) {
        return 0.0;
    }
    return res.score;
}

double FoodVision::match_empty_slot(const ImageView& frame, const CoordMapper& mapper) const {
    if (empty_gray_.empty() || frame.empty() || frame.channels() < 3) {
        return 0.0;
    }
    const Rect slot_roi = mapper.bottom_anchored_roi("food_slot", 0).clamped(frame.width(), frame.height());
    if (slot_roi.empty()) {
        return 0.0;
    }
    const double s = std::max(0.25, mapper.scale());
    const Image crop_gray = to_gray8(frame.subview(slot_roi));
    const Image tpl = scaled_template(empty_gray_, s * empty_tpl_scale_);
    if (crop_gray.width() < tpl.width() || crop_gray.height() < tpl.height()) {
        return 0.0;
    }
    const MatchResult res = match_template_best(crop_gray.view(), tpl.view(), MatchMethod::CCoeffNormed);
    return (res.valid && std::isfinite(res.score) && res.score <= 1.01) ? std::max(0.0, res.score) : 0.0;
}

FoodBagHit FoodVision::detect_food_bag_open(const ImageView& frame, const CoordMapper& mapper) const {
    FoodBagHit hit{};
    if (frame.empty() || frame.channels() < 3 || bag_tab_gray_.empty()) {
        return hit;
    }

    const int fw = frame.width();
    const int fh = frame.height();
    const double s = std::max(0.25, mapper.scale());
    hit.close_pt = mapper.point("close_button");
    hit.portable_entry_pt = mapper.map_point({Anchor::BottomLeft, 68.0, -74.0});

    auto match_in_roi = [&](const Image& base_tpl, double tpl_scale, const RoiSpec& spec,
                            Rect* out_match_rect = nullptr) -> double {
        if (base_tpl.empty()) {
            return 0.0;
        }
        const Rect roi = mapper.map_roi(spec).clamped(fw, fh);
        if (roi.empty()) {
            return 0.0;
        }
        const Image tpl = scaled_template(base_tpl, s * tpl_scale);
        if (tpl.empty() || roi.w < tpl.width() || roi.h < tpl.height()) {
            return 0.0;
        }
        const Image crop_gray = to_gray8(frame.subview(roi));
        const MatchResult res = match_template_best(crop_gray.view(), tpl.view(), MatchMethod::CCoeffNormed);
        if (!res.valid || !std::isfinite(res.score) || res.score > 1.01) {
            return 0.0;
        }
        if (out_match_rect != nullptr) {
            *out_match_rect = {roi.x + res.location.x, roi.y + res.location.y, tpl.width(), tpl.height()};
        }
        return std::max(0.0, res.score);
    };

    // 1. 右侧消耗品页签选中图标（1280x720 位于 [1186,166,56,56]）。
    static constexpr RoiSpec kBagTabRoi{Anchor::TopRight, -130.0, 140.0, 120.0, 130.0};
    static constexpr double kBagTabSoftThreshold = 0.62;
    hit.tab_score = match_in_roi(bag_tab_gray_, bag_tab_tpl_scale_, kBagTabRoi);
    if (hit.tab_score < kBagTabSoftThreshold) {
        return hit;
    }

    // 2. 便携餐食包左下 3 格餐食槽与橙色移除钮（严格区别于普通背包）。
    static constexpr RoiSpec kBagSlotRoi{Anchor::BottomLeft, 90.0, -200.0, 320.0, 150.0};
    static constexpr RoiSpec kBagRemoveRoi{Anchor::BottomLeft, 110.0, -205.0, 290.0, 135.0};
    hit.slot_score = match_in_roi(bag_slot_gray_, bag_slot_tpl_scale_, kBagSlotRoi);

    Rect remove_rect{};
    hit.remove_score = match_in_roi(bag_remove_gray_, bag_remove_tpl_scale_, kBagRemoveRoi, &remove_rect);
    if (hit.remove_score >= kFoodBagCcThreshold && !remove_rect.empty()) {
        const Rect clamped = remove_rect.clamped(fw, fh);
        if (!clamped.empty()) {
            const ImageView badge = frame.subview(clamped);
            const int sc = badge.channels();
            int orange_cnt = 0;
            const int total = badge.width() * badge.height();
            for (int y = 0; y < badge.height(); ++y) {
                const std::uint8_t* row = badge.row(y);
                for (int x = 0; x < badge.width(); ++x) {
                    const std::uint8_t* p = row + x * sc;
                    std::uint8_t hv = 0, sv = 0, vv = 0;
                    bgr_to_hsv_pixel(p[0], p[1], p[2], hv, sv, vv);
                    if (hv >= 3 && hv <= 26 && sv >= 115 && vv >= 160) {
                        ++orange_cnt;
                    }
                }
            }
            if (total > 0) {
                hit.remove_orange_ratio = static_cast<double>(orange_cnt) / static_cast<double>(total);
            }
        }
    }

    const bool tab_strong = (hit.tab_score >= kFoodBagCcThreshold);
    const bool slot_ok = (hit.slot_score >= kFoodBagCcThreshold);
    const bool remove_ok = (hit.remove_score >= kFoodBagCcThreshold &&
                            hit.remove_orange_ratio >= kFoodBagRemoveOrangeMinRatio);
    // 高温抽帧/缩放偶发拉低右侧页签得分时，若仍高于软阈值且左下橙色移除钮高置信命中，仍判为便携餐食包。
    if ((tab_strong && (slot_ok || remove_ok)) || remove_ok) {
        hit.kind = FoodBagKind::PortableFoodBag;
        return hit;
    }

    if (!tab_strong) {
        return hit;
    }

    // 3. 普通背包兜底识别：右侧消耗品页签 + 左下 (68,646)「便携餐食包」圆钮入口。
    static constexpr RoiSpec kPortableEntryRoi{Anchor::BottomLeft, 15.0, -130.0, 120.0, 115.0};
    hit.portable_entry_score = match_in_roi(portable_entry_gray_, portable_entry_tpl_scale_, kPortableEntryRoi);
    if (hit.portable_entry_score >= kFoodBagCcThreshold) {
        hit.kind = FoodBagKind::RegularBagWithPortableEntry;
    }
    return hit;
}

namespace {

struct FoodSlotDiscMetrics {
    bool computed = false;
    bool visible = false;
    int darker_sectors = 0;
    int color_diff_sectors = 0;
    double ring_diff = 0.0;
    double dark_in_ratio = 0.0;
    double ring_in_mean = 0.0;
    Rect slot_roi{};
};

FoodSlotDiscMetrics measure_quick_food_slot_disc(const ImageView& frame, const CoordMapper& mapper) {
    FoodSlotDiscMetrics out{};
    if (frame.empty() || frame.channels() < 3) {
        return out;
    }
    // 移动端实机标定（45 帧正负全覆盖）：快捷食物槽可见时为半透明暗圆形底盘（r≈34px），
    // 挥斧/精准种植/自动淡出隐藏期该位置露出 3D 场景，无暗盘轮廓。
    const Rect slot_roi = mapper.bottom_anchored_roi("food_slot", 0).clamped(frame.width(), frame.height());
    out.slot_roi = slot_roi;
    if (slot_roi.w < 16 || slot_roi.h < 16) {
        return out;
    }
    const double s = std::max(0.25, mapper.scale());
    const double cx = static_cast<double>(slot_roi.x) + static_cast<double>(slot_roi.w) * 0.5;
    const double cy = static_cast<double>(slot_roi.y) + static_cast<double>(slot_roi.h) * 0.5;
    const double r_disc = 34.0 * s;
    const double r_in_lo = 26.0 * s;
    const double r_in_hi = 34.0 * s;
    const double r_out_lo = 39.0 * s;
    const double r_out_hi = 46.0 * s;

    const int x0 = std::max(0, static_cast<int>(std::floor(cx - r_out_hi)));
    const int x1 = std::min(frame.width() - 1, static_cast<int>(std::ceil(cx + r_out_hi)));
    const int y0 = std::max(0, static_cast<int>(std::floor(cy - r_out_hi)));
    const int y1 = std::min(frame.height() - 1, static_cast<int>(std::ceil(cy + r_out_hi)));
    if (x1 <= x0 || y1 <= y0) {
        return out;
    }

    constexpr int kSectors = 16;
    double in_luma_sum[kSectors]{};
    double out_luma_sum[kSectors]{};
    double in_bgr_sum[kSectors][3]{};
    double out_bgr_sum[kSectors][3]{};
    int in_cnt[kSectors]{};
    int out_cnt[kSectors]{};
    int disc_total = 0;
    int disc_dark = 0;
    double ring_in_total = 0.0;
    double ring_out_total = 0.0;
    int ring_in_n = 0;
    int ring_out_n = 0;

    const int sc = frame.channels();
    for (int y = y0; y <= y1; ++y) {
        const double dy = static_cast<double>(y) - cy;
        const std::uint8_t* row = frame.row(y);
        for (int x = x0; x <= x1; ++x) {
            const double dx = static_cast<double>(x) - cx;
            const double d = std::hypot(dx, dy);
            if (d > r_out_hi) {
                continue;
            }
            const std::uint8_t* p = row + x * sc;
            const double luma = common::luma_rec601(p[0], p[1], p[2]);
            if (d <= r_disc) {
                ++disc_total;
                if (luma < 115.0) {
                    ++disc_dark;
                }
            }
            const bool is_in = (d >= r_in_lo && d <= r_in_hi);
            const bool is_out = (d >= r_out_lo && d <= r_out_hi);
            if (!is_in && !is_out) {
                continue;
            }
            const double ang = std::atan2(dy, dx); // [-pi, pi]
            int sec = static_cast<int>(std::floor((ang + common::kPi) / common::kTwoPi * kSectors));
            sec = std::clamp(sec, 0, kSectors - 1);
            if (is_in) {
                in_luma_sum[sec] += luma;
                in_bgr_sum[sec][0] += static_cast<double>(p[0]);
                in_bgr_sum[sec][1] += static_cast<double>(p[1]);
                in_bgr_sum[sec][2] += static_cast<double>(p[2]);
                ++in_cnt[sec];
                ring_in_total += luma;
                ++ring_in_n;
            } else {
                out_luma_sum[sec] += luma;
                out_bgr_sum[sec][0] += static_cast<double>(p[0]);
                out_bgr_sum[sec][1] += static_cast<double>(p[1]);
                out_bgr_sum[sec][2] += static_cast<double>(p[2]);
                ++out_cnt[sec];
                ring_out_total += luma;
                ++ring_out_n;
            }
        }
    }
    if (disc_total <= 0 || ring_in_n <= 0 || ring_out_n <= 0) {
        return out;
    }

    int darker_sec = 0;
    int color_diff_sec = 0;
    for (int k = 0; k < kSectors; ++k) {
        if (in_cnt[k] <= 0 || out_cnt[k] <= 0) {
            continue;
        }
        const double inv_i = 1.0 / static_cast<double>(in_cnt[k]);
        const double inv_o = 1.0 / static_cast<double>(out_cnt[k]);
        const double li = in_luma_sum[k] * inv_i;
        const double lo = out_luma_sum[k] * inv_o;
        if ((lo - li) >= 6.0) {
            ++darker_sec;
        }
        const double db = std::abs(in_bgr_sum[k][0] * inv_i - out_bgr_sum[k][0] * inv_o);
        const double dg = std::abs(in_bgr_sum[k][1] * inv_i - out_bgr_sum[k][1] * inv_o);
        const double dr = std::abs(in_bgr_sum[k][2] * inv_i - out_bgr_sum[k][2] * inv_o);
        if (std::max({db, dg, dr}) >= 35.0) {
            ++color_diff_sec;
        }
    }

    const double dark_in_ratio = static_cast<double>(disc_dark) / static_cast<double>(disc_total);
    const double ring_in_mean = ring_in_total / static_cast<double>(ring_in_n);
    const double ring_out_mean = ring_out_total / static_cast<double>(ring_out_n);
    const double ring_diff = ring_out_mean - ring_in_mean;
    // 1. 常规场景深色底盘；
    // 2. 晴天亮海面/亮沙滩半透明底盘叠加亮食物图标时，中心像素偏亮会拉低 dark_in_ratio，
    //    改以 >=10/16 扇区一致的同心环外亮内暗阶跃兜底，均匀背景与单向渐变均无法满足；
    // 3. 高对比彩色食物图标（全周色差 >=12 扇区，或 >=8 扇区色差且伴随暗环轮廓）。
    const bool dark_disc_visible = (darker_sec >= 8 && ring_diff >= 10.0 && dark_in_ratio >= 0.65);
    const bool sunlit_disc_visible =
        (darker_sec >= 10 && ring_diff >= 12.0 && (dark_in_ratio >= 0.25 || ring_in_mean <= 165.0));
    const bool bright_icon_visible =
        (color_diff_sec >= 12) || (color_diff_sec >= 8 && (darker_sec >= 6 || ring_diff >= 8.0));

    out.computed = true;
    out.darker_sectors = darker_sec;
    out.color_diff_sectors = color_diff_sec;
    out.ring_diff = ring_diff;
    out.dark_in_ratio = dark_in_ratio;
    out.ring_in_mean = ring_in_mean;
    out.visible = dark_disc_visible || sunlit_disc_visible || bright_icon_visible;
    return out;
}

// PR #1742：复用调用方已计算的 bag_open（及可选已判定的 hunger_zero=false），
// 避免 FoodVision::inspect() 在低体力吐司路径下对同一帧二次执行 detect_food_bag_open() 与重复模板匹配。
bool is_quick_food_slot_visible_with_bag(const FoodVision& fv,
                                         const ImageView& frame,
                                         const CoordMapper& mapper,
                                         bool bag_open,
                                         bool hunger_zero_already_false,
                                         double* out_empty_score = nullptr) {
    if (frame.empty() || frame.channels() < 3 || bag_open) {
        return false;
    }
    if (!hunger_zero_already_false &&
        fv.match_hunger_zero(frame, mapper) >= FoodVision::kZeroMaskCcThreshold) {
        return true;
    }
    if (fv.has_empty_template()) {
        const double empty_score = fv.match_empty_slot(frame, mapper);
        if (out_empty_score != nullptr) {
            *out_empty_score = empty_score;
        }
        if (empty_score >= FoodVision::kEmptySlotGrayCcThreshold) {
            return true;
        }
    }
    return measure_quick_food_slot_disc(frame, mapper).visible;
}

} // namespace

std::string FoodSlotHudProbe::format_summary() const {
    auto safe_d = [](double v) noexcept -> double {
        return std::isfinite(v) ? v : 0.0;
    };
    char buf[256];
    std::snprintf(
        buf, sizeof(buf),
        "hud_probe(ready=%d,valid=%d,bag=%d,vis=%d,zero=%.2f/g%d,toast=%.2f,empty=%.2f,"
        "sec=%d/%d,rdiff=%.1f,dark=%.2f,rin=%.0f,roi=[%d,%d,%d,%d])",
        ready ? 1 : 0,
        frame_valid ? 1 : 0,
        bag_open ? 1 : 0,
        slot_visible ? 1 : 0,
        safe_d(zero_score),
        zero_geom_ok ? 1 : 0,
        safe_d(toast_score),
        safe_d(empty_score),
        darker_sectors,
        color_diff_sectors,
        safe_d(ring_diff),
        safe_d(dark_in_ratio),
        safe_d(ring_in_mean),
        slot_roi.x, slot_roi.y, slot_roi.w, slot_roi.h);
    return std::string(buf);
}

bool FoodVision::is_quick_food_slot_visible(const ImageView& frame, const CoordMapper& mapper) const {
    if (frame.empty() || frame.channels() < 3) {
        return false;
    }
    const bool bag_open = detect_food_bag_open(frame, mapper).is_any_bag_open();
    return is_quick_food_slot_visible_with_bag(
        *this, frame, mapper, bag_open, /*hunger_zero_already_false=*/false);
}

FoodSlotHudProbe FoodVision::diagnose_food_slot(const ImageView& frame, const CoordMapper& mapper) const {
    FoodSlotHudProbe probe{};
    probe.ready = has_zero_mask() || has_empty_template() || has_no_stamina_template();
    if (frame.empty() || frame.channels() < 3 || frame.width() < 64 || frame.height() < 64) {
        return probe;
    }
    probe.frame_valid = true;
    probe.bag_open = detect_food_bag_open(frame, mapper).is_any_bag_open();
    probe.zero_score = match_hunger_zero(frame, mapper, &probe.zero_geom_ok);
    probe.toast_score = match_low_stamina_toast(frame, mapper);
    probe.empty_score = empty_gray_.empty() ? 0.0 : match_empty_slot(frame, mapper);
    const FoodSlotDiscMetrics disc = measure_quick_food_slot_disc(frame, mapper);
    probe.slot_roi = disc.slot_roi;
    probe.darker_sectors = disc.darker_sectors;
    probe.color_diff_sectors = disc.color_diff_sectors;
    probe.ring_diff = disc.ring_diff;
    probe.dark_in_ratio = disc.dark_in_ratio;
    probe.ring_in_mean = disc.ring_in_mean;
    probe.slot_visible =
        !probe.bag_open &&
        (probe.zero_score >= kZeroMaskCcThreshold ||
         (!empty_gray_.empty() && probe.empty_score >= kEmptySlotGrayCcThreshold) ||
         disc.visible);
    return probe;
}

FoodStatus FoodVision::inspect(const ImageView& frame, const CoordMapper& mapper) const {
    FoodStatus st{};
    if (frame.empty() || frame.channels() < 3) {
        return st;
    }

    // 若已误开便携餐食包或普通背包，直接返回避免把背包界面当成大世界进食态。
    const bool bag_open = detect_food_bag_open(frame, mapper).is_any_bag_open();
    if (bag_open) {
        st.food_bag_open = true;
        return st;
    }

    // 双轨检测：先橙色空心 "0"，再顶部暗条 "没有力气" 吐司。
    st.zero_score = match_hunger_zero(frame, mapper, &st.zero_geometry_ok);
    st.hunger_zero = (st.zero_score >= kZeroMaskCcThreshold);
    if (!st.hunger_zero) {
        st.toast_score = match_low_stamina_toast(frame, mapper);
        st.low_stamina_toast = (st.toast_score >= kLowStaminaToastCcThreshold);
    }
    if (!st.hunger_zero && !st.low_stamina_toast) {
        return st;
    }

    // 兼容移动端挥斧/挥工具隐藏快捷食物槽特性：仅命中顶部低体力吐司时，复用已计算的 bag_open
    // 复核食物槽可见性（PR #1742，杜绝同帧二次调用 detect_food_bag_open()）；
    // 短暂隐藏期间不误判为食物耗尽（food_configured 保持 true，hud_visible=false 交由上层等待槽位显现）。
    bool empty_precomputed = false;
    double precomputed_empty_score = 0.0;
    if (st.hunger_zero) {
        st.food_slot_visible = true;
    } else {
        empty_precomputed = has_empty_template();
        st.food_slot_visible = is_quick_food_slot_visible_with_bag(
            *this, frame, mapper, bag_open, /*hunger_zero_already_false=*/true,
            empty_precomputed ? &precomputed_empty_score : nullptr);
    }
    if (!st.food_slot_visible) {
        st.hud_visible = false;
        st.food_configured = true;
        return st;
    }

    st.hud_visible = true;
    st.empty_score = empty_precomputed ? precomputed_empty_score : match_empty_slot(frame, mapper);
    st.food_configured = empty_gray_.empty() ? true : (st.empty_score < kEmptySlotGrayCcThreshold);
    return st;
}

std::optional<IncomingCallHit> detect_incoming_call_popup(const ImageView& frame_bgr,
                                                          const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
        frame_bgr.width() < 160 || frame_bgr.height() < 120) {
        return std::nullopt;
    }

    const Rect roi = mapper.map_roi(kIncomingCallRoiSpec).clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.w < 40 || roi.h < 20) {
        return std::nullopt;
    }

    Image norm_bgr;
    ImageView norm_view = frame_bgr.subview(roi);
    if (roi.w != kIncomingCallNormW || roi.h != kIncomingCallNormH || norm_view.channels() != 3) {
        if (norm_view.channels() != 3) {
            Image bgr_crop = to_bgr24(norm_view);
            norm_bgr = (roi.w == kIncomingCallNormW && roi.h == kIncomingCallNormH)
                           ? std::move(bgr_crop)
                           : resize(bgr_crop.view(), kIncomingCallNormW, kIncomingCallNormH, InterpMode::Area);
        } else {
            norm_bgr = resize(norm_view, kIncomingCallNormW, kIncomingCallNormH, InterpMode::Area);
        }
        norm_view = norm_bgr.view();
    }
    if (norm_view.empty()) {
        return std::nullopt;
    }

    const Image hsv = bgr_to_hsv(norm_view);
    Image red_mask(kIncomingCallNormW, kIncomingCallNormH, 1, 0);
    Image green_mask(kIncomingCallNormW, kIncomingCallNormH, 1, 0);
    Image cream_mask(kIncomingCallNormW, kIncomingCallNormH, 1, 0);

    for (int y = 0; y < kIncomingCallNormH; ++y) {
        const std::uint8_t* hrow = hsv.row(y);
        std::uint8_t* rrow = red_mask.row(y);
        std::uint8_t* grow = green_mask.row(y);
        std::uint8_t* crow = cream_mask.row(y);
        for (int x = 0; x < kIncomingCallNormW; ++x) {
            const int h = hrow[x * 3 + 0];
            const int s = hrow[x * 3 + 1];
            const int v = hrow[x * 3 + 2];
            if ((h <= 12 || h >= 172) && s >= 115 && v >= 175) {
                rrow[x] = 255;
            } else if (h >= 28 && h <= 58 && s >= 115 && v >= 130) {
                grow[x] = 255;
            } else if (s <= 48 && v >= 205) {
                crow[x] = 255;
            }
        }
    }

    struct ButtonCand {
        ComponentStat stat;
        double cx = 0.0;
        double cy = 0.0;
    };

    auto collect_buttons = [](const Image& mask) -> std::vector<ButtonCand> {
        std::vector<ButtonCand> cands;
        for (const auto& st : connected_components(mask.view())) {
            // 按钮中心含白色电话听筒镂空，实测填充率约 0.46/0.50，允许 [0.36, 0.90]。
            if (st.area < 320 || st.area > 2400) continue;
            if (st.w < 20 || st.w > 66 || st.h < 20 || st.h > 66) continue;
            const int long_side = std::max(st.w, st.h);
            const int short_side = std::min(st.w, st.h);
            if (static_cast<double>(long_side) / static_cast<double>(short_side) > 1.35) continue;
            const double fill = static_cast<double>(st.area) / static_cast<double>(st.w * st.h);
            if (fill < 0.36 || fill > 0.90) continue;

            double sum_x = 0.0;
            double sum_y = 0.0;
            int cnt = 0;
            for (int y = st.y; y < st.y + st.h; ++y) {
                const std::uint8_t* mrow = mask.row(y);
                for (int x = st.x; x < st.x + st.w; ++x) {
                    if (mrow[x] != 0) {
                        sum_x += static_cast<double>(x);
                        sum_y += static_cast<double>(y);
                        ++cnt;
                    }
                }
            }
            const double cx = (cnt > 0) ? (sum_x / cnt) : (st.x + st.w * 0.5);
            const double cy = (cnt > 0) ? (sum_y / cnt) : (st.y + st.h * 0.5);
            cands.push_back({st, cx, cy});
        }
        return cands;
    };

    const auto reds = collect_buttons(red_mask);
    if (reds.empty()) {
        return std::nullopt;
    }
    const auto greens = collect_buttons(green_mask);
    if (greens.empty()) {
        return std::nullopt;
    }

    auto mask_ratio = [](const Image& mask, int x0, int y0, int x1, int y1) -> double {
        x0 = std::clamp(x0, 0, kIncomingCallNormW);
        y0 = std::clamp(y0, 0, kIncomingCallNormH);
        x1 = std::clamp(x1, 0, kIncomingCallNormW);
        y1 = std::clamp(y1, 0, kIncomingCallNormH);
        if (x1 <= x0 || y1 <= y0) return 0.0;
        const int area = (x1 - x0) * (y1 - y0);
        return static_cast<double>(count_nonzero(mask.view(), {x0, y0, x1 - x0, y1 - y0})) /
               static_cast<double>(area);
    };

    const double sx = static_cast<double>(roi.w) / static_cast<double>(kIncomingCallNormW);
    const double sy = static_cast<double>(roi.h) / static_cast<double>(kIncomingCallNormH);
    const double ui_s = std::max(0.25, mapper.scale());
    const Rect safe = mapper.safe_rect();

    std::optional<IncomingCallHit> best;
    double best_score = -1.0;

    for (const auto& rc : reds) {
        for (const auto& gc : greens) {
            const double dx = gc.cx - rc.cx;
            if (dx < 38.0 || dx > 88.0) continue;
            if (std::abs(gc.cy - rc.cy) > 12.0) continue;
            const double area_ratio =
                static_cast<double>(std::max(rc.stat.area, gc.stat.area)) /
                static_cast<double>(std::min(rc.stat.area, gc.stat.area));
            if (area_ratio > 1.7) continue;

            // 红绿钮间隙奶油白校验（防止两块恰好相邻的红绿场景色块误报）。
            const int gap_x0 = rc.stat.x + rc.stat.w;
            const int gap_x1 = gc.stat.x;
            if (gap_x1 - gap_x0 < 2) continue;
            const int gap_y0 = std::min(rc.stat.y, gc.stat.y);
            const int gap_y1 = std::max(rc.stat.y + rc.stat.h, gc.stat.y + gc.stat.h);
            const double gap_cream = mask_ratio(cream_mask, gap_x0, gap_y0, gap_x1, gap_y1);
            if (gap_cream < 0.45) continue;

            // 以红绿钮间距 dx 推导胶囊奶油白主体框，保持 0.90x~1.22x 缩放不变性。
            const double mid_y = 0.5 * (rc.cy + gc.cy);
            const int cap_x0 = static_cast<int>(std::lround(rc.cx - 3.9 * dx));
            const int cap_x1 = static_cast<int>(std::lround(gc.cx + 0.55 * dx));
            const int cap_y0 = static_cast<int>(std::lround(mid_y - 0.65 * dx));
            const int cap_y1 = static_cast<int>(std::lround(mid_y + 0.65 * dx));
            const double cream_ratio = mask_ratio(cream_mask, cap_x0, cap_y0, cap_x1, cap_y1);
            if (cream_ratio < 0.35) continue;

            const double pair_score = cream_ratio + gap_cream;
            if (pair_score <= best_score) continue;
            best_score = pair_score;

            const double hx = static_cast<double>(roi.x) + rc.cx * sx;
            const double hy = static_cast<double>(roi.y) + rc.cy * sy;
            const double ax = static_cast<double>(roi.x) + gc.cx * sx;
            const double ay = static_cast<double>(roi.y) + gc.cy * sy;

            IncomingCallHit hit{};
            hit.hangup = {
                std::clamp(static_cast<int>(std::lround(hx)), 0, frame_bgr.width() - 1),
                std::clamp(static_cast<int>(std::lround(hy)), 0, frame_bgr.height() - 1),
            };
            hit.answer = {
                std::clamp(static_cast<int>(std::lround(ax)), 0, frame_bgr.width() - 1),
                std::clamp(static_cast<int>(std::lround(ay)), 0, frame_bgr.height() - 1),
            };
            // 反算 TopRight 锚点 1280x720 归一化坐标（16:9 零安全区下与 820+cx, 95+cy 一致）。
            hit.hangup_720 = {
                static_cast<int>(std::lround(1280.0 + (hx - static_cast<double>(safe.right())) / ui_s)),
                static_cast<int>(std::lround((hy - static_cast<double>(safe.y)) / ui_s)),
            };
            hit.answer_720 = {
                static_cast<int>(std::lround(1280.0 + (ax - static_cast<double>(safe.right())) / ui_s)),
                static_cast<int>(std::lround((ay - static_cast<double>(safe.y)) / ui_s)),
            };
            hit.cream_ratio = cream_ratio;
            hit.gap_cream = gap_cream;
            hit.red_px = rc.stat.area;
            hit.green_px = gc.stat.area;
            best = hit;
        }
    }
    return best;
}

std::optional<IncomingCallHit> detect_incoming_call_popup(const ImageView& frame_bgr) {
    if (frame_bgr.empty()) {
        return std::nullopt;
    }
    CoordMapper mapper(frame_bgr.width(), frame_bgr.height());
    return detect_incoming_call_popup(frame_bgr, mapper);
}

namespace {

double percentile_u8(std::vector<std::uint8_t>& vals, double q) {
    if (vals.empty()) return 0.0;
    std::sort(vals.begin(), vals.end());
    const double pos = std::clamp(q, 0.0, 1.0) * static_cast<double>(vals.size() - 1);
    const std::size_t lo = static_cast<std::size_t>(std::floor(pos));
    const std::size_t hi = std::min(vals.size() - 1, lo + 1);
    const double frac = pos - static_cast<double>(lo);
    return static_cast<double>(vals[lo]) * (1.0 - frac) + static_cast<double>(vals[hi]) * frac;
}

// 内部复用：同时返回关闭按钮的物理像素中心与对比度评分。
std::optional<FriendSummaryHit> locate_friend_summary_close_impl(const ImageView& frame_bgr,
                                                                 const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
        frame_bgr.width() < 160 || frame_bgr.height() < 120) {
        return std::nullopt;
    }
    constexpr int kNormW = 160;
    constexpr int kNormH = 145;
    const Rect roi = mapper.map_roi(kFriendSummaryCloseRoiSpec).clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.w < 12 || roi.h < 20) {
        return std::nullopt;
    }

    const Image sub_bgr = to_bgr24(frame_bgr.subview(roi));
    const Image norm_bgr = (roi.w == kNormW && roi.h == kNormH)
                               ? sub_bgr.clone()
                               : resize(sub_bgr.view(), kNormW, kNormH,
                                        (roi.w >= kNormW && roi.h >= kNormH) ? InterpMode::Area
                                                                             : InterpMode::Bilinear);
    const Image hsv = bgr_to_hsv(norm_bgr.view());

    std::vector<std::uint8_t> white(static_cast<std::size_t>(kNormW * kNormH), 0);
    for (int y = 0; y < kNormH; ++y) {
        const std::uint8_t* hrow = hsv.row(y);
        for (int x = 0; x < kNormW; ++x) {
            const int s = hrow[x * 3 + 1];
            const int v = hrow[x * 3 + 2];
            if (s <= 85 && v >= 155) {
                white[static_cast<std::size_t>(y * kNormW + x)] = 1;
            }
        }
    }

    // 复用 L0 8-连通域 BFS 枚举白色 X 字形候选并校验周围深色圆形底盘。
    const common::GrayView white_view{white.data(), kNormW, kNormH, kNormW};
    std::vector<std::int32_t> labels;
    const auto comps = common::find_connected_components(
        white_view, common::Connectivity::Eight, &labels);

    std::vector<std::uint8_t> ring_v;
    std::vector<std::uint8_t> glyph_v;
    ring_v.reserve(512);
    glyph_v.reserve(256);

    std::optional<FriendSummaryHit> best;
    const double sx = static_cast<double>(roi.w) / static_cast<double>(kNormW);
    const double sy = static_cast<double>(roi.h) / static_cast<double>(kNormH);

    for (std::size_t ci = 0; ci < comps.size(); ++ci) {
        const auto& comp = comps[ci];
        const std::int32_t cur_label = static_cast<std::int32_t>(ci) + 1;
        const int min_x = comp.x;
        const int min_y = comp.y;
        const int bw = comp.w;
        const int bh = comp.h;
        const int area = comp.area;
        if (bw < 10 || bw > 38 || bh < 10 || bh > 38 || area < 60 || area > 850) continue;
        const double aspect = static_cast<double>(bw) / static_cast<double>(std::max(1, bh));
        if (aspect < 0.58 || aspect > 1.72) continue;

        // 对齐 PR #828：5x5 X 字形几何校验（四对角白臂 + 四轴向凹口，过滤实心白圆/高亮图标误报），
        // 同时收集当前连通域像素的 HSV V 值供前景/底盘亮度差复核。
        double grid[5][5] = {};
        int gcnt[5][5] = {};
        glyph_v.clear();
        for (int gy = 0; gy < bh; ++gy) {
            const int cy5 = std::min(4, (gy * 5) / bh);
            const std::uint8_t* hrow = hsv.row(min_y + gy);
            for (int gx = 0; gx < bw; ++gx) {
                const int cx5 = std::min(4, (gx * 5) / bw);
                ++gcnt[cy5][cx5];
                const std::size_t gidx = static_cast<std::size_t>((min_y + gy) * kNormW + (min_x + gx));
                if (labels[gidx] == cur_label) {
                    grid[cy5][cx5] += 1.0;
                    glyph_v.push_back(hrow[(min_x + gx) * 3 + 2]);
                }
            }
        }
        for (int r5 = 0; r5 < 5; ++r5) {
            for (int c5 = 0; c5 < 5; ++c5) {
                if (gcnt[r5][c5] > 0) {
                    grid[r5][c5] /= static_cast<double>(gcnt[r5][c5]);
                }
            }
        }
        const double c_min = std::min({grid[0][0], grid[0][4], grid[4][0], grid[4][4]});
        const double c_mean = 0.25 * (grid[0][0] + grid[0][4] + grid[4][0] + grid[4][4]);
        const double n_mean = 0.25 * (grid[0][2] + grid[4][2] + grid[2][0] + grid[2][4]);
        if (grid[2][2] < 0.60 || c_min < 0.22 || (c_mean - n_mean) < 0.15) {
            continue;
        }

        const double cx = comp.cx;
        const double cy = comp.cy;
        const double span = static_cast<double>(std::max(bw, bh));
        const double r_in = std::max(7.5, span * 0.52);
        const double r_out = std::max(r_in + 3.5, span * 0.78);
        if (cx - r_out < -2.0 || cx + r_out > static_cast<double>(kNormW) + 2.0 ||
            cy - r_out < -2.0 || cy + r_out > static_cast<double>(kNormH) + 2.0) {
            continue;
        }

        ring_v.clear();
        const int rx0 = std::max(0, static_cast<int>(std::floor(cx - r_out)));
        const int rx1 = std::min(kNormW - 1, static_cast<int>(std::ceil(cx + r_out)));
        const int ry0 = std::max(0, static_cast<int>(std::floor(cy - r_out)));
        const int ry1 = std::min(kNormH - 1, static_cast<int>(std::ceil(cy + r_out)));
        for (int ry = ry0; ry <= ry1; ++ry) {
            const std::uint8_t* hrow = hsv.row(ry);
            for (int rx = rx0; rx <= rx1; ++rx) {
                const double dist = std::hypot(static_cast<double>(rx) - cx, static_cast<double>(ry) - cy);
                if (dist >= r_in && dist <= r_out) {
                    ring_v.push_back(hrow[rx * 3 + 2]);
                }
            }
        }
        if (ring_v.size() < 40u) continue;
        const double ring_med = percentile_u8(ring_v, 0.50);
        const double ring_p75 = percentile_u8(ring_v, 0.75);
        const double glyph_med = percentile_u8(glyph_v, 0.50);
        if (ring_med > 120.0 || ring_p75 > 138.0 || (glyph_med - ring_med) < 75.0) continue;

        const double score = glyph_med - ring_med;
        if (!best.has_value() || score > best->score) {
            FriendSummaryHit hit{};
            hit.score = score;
            hit.close_pt = {
                std::clamp(static_cast<int>(std::lround(static_cast<double>(roi.x) + cx * sx)),
                           0, frame_bgr.width() - 1),
                std::clamp(static_cast<int>(std::lround(static_cast<double>(roi.y) + cy * sy)),
                           0, frame_bgr.height() - 1),
            };
            hit.close_pt_720 = {
                static_cast<int>(std::lround(1020.0 + cx)),
                static_cast<int>(std::lround(45.0 + cy)),
            };
            best = hit;
        }
    }
    return best;
}

} // namespace

std::optional<Point> locate_friend_summary_close_button(const ImageView& frame_bgr,
                                                        const CoordMapper& mapper) {
    const auto hit = locate_friend_summary_close_impl(frame_bgr, mapper);
    return hit.has_value() ? std::optional<Point>(hit->close_pt) : std::nullopt;
}

std::optional<FriendSummaryHit> detect_friend_summary_popup(const ImageView& frame_bgr,
                                                            const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
        frame_bgr.width() < 160 || frame_bgr.height() < 120) {
        return std::nullopt;
    }
    const int sc = frame_bgr.channels();
    const double ui_s = std::max(0.25, mapper.scale());
    const auto map_center_roi = [&](double x720, double y720, double w720, double h720) -> Rect {
        return mapper.map_roi({Anchor::Center, x720 - 640.0, y720 - 360.0, w720, h720})
            .clamped(frame_bgr.width(), frame_bgr.height());
    };
    const auto bgr_sv = [](int b, int g, int r, int& out_s, int& out_v) {
        const int mx = std::max({b, g, r});
        const int mn = std::min({b, g, r});
        out_v = mx;
        out_s = (mx > 0) ? ((mx - mn) * 255 / mx) : 0;
    };

    // 1. 右侧暖米白总结卡片内区 (500, 245, 515, 250)：S<=75 & V>=150 占比 >= 0.62。
    {
        const Rect card = map_center_roi(500.0, 245.0, 515.0, 250.0);
        if (card.empty()) return std::nullopt;
        const int step = std::max(1, static_cast<int>(std::lround(4.0 * ui_s)));
        int tot = 0, hit = 0;
        for (int y = card.y; y < card.bottom(); y += step) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = card.x; x < card.right(); x += step) {
                const std::uint8_t* p = row + x * sc;
                int s = 0, v = 0;
                bgr_sv(p[0], p[1], p[2], s, v);
                ++tot;
                if (s <= 75 && v >= 150) ++hit;
            }
        }
        if (tot <= 0 || static_cast<double>(hit) / static_cast<double>(tot) < 0.62) {
            return std::nullopt;
        }
    }

    // 2. 卡片上方深海蓝书册顶栏 (460, 125, 490, 65)：B-R>=12 & S>=60 & 20<=V<=170 占比 >= 0.55。
    {
        const Rect hdr = map_center_roi(460.0, 125.0, 490.0, 65.0);
        if (hdr.empty()) return std::nullopt;
        const int step = std::max(1, static_cast<int>(std::lround(3.0 * ui_s)));
        int tot = 0, hit = 0;
        for (int y = hdr.y; y < hdr.bottom(); y += step) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = hdr.x; x < hdr.right(); x += step) {
                const std::uint8_t* p = row + x * sc;
                const int b = p[0], g = p[1], r = p[2];
                int s = 0, v = 0;
                bgr_sv(b, g, r, s, v);
                ++tot;
                if ((b - r) >= 12 && s >= 60 && v >= 20 && v <= 170) ++hit;
            }
        }
        if (tot <= 0 || static_cast<double>(hit) / static_cast<double>(tot) < 0.55) {
            return std::nullopt;
        }
    }

    // 3. 卡片右侧深海蓝书边：对齐 PR #828 以检测到的 X 按钮中心锚定 (close_x - 6)，兼容裁剪/宽屏偏移。
    const auto close_hit = locate_friend_summary_close_impl(frame_bgr, mapper);
    if (!close_hit.has_value()) {
        return std::nullopt;
    }
    {
        const double border_x = static_cast<double>(close_hit->close_pt_720.x) - 6.0;
        const Rect rb = map_center_roi(border_x, 245.0, 38.0, 250.0);
        if (rb.empty()) return std::nullopt;
        const int step = std::max(1, static_cast<int>(std::lround(3.0 * ui_s)));
        int tot = 0, hit = 0;
        for (int y = rb.y; y < rb.bottom(); y += step) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = rb.x; x < rb.right(); x += step) {
                const std::uint8_t* p = row + x * sc;
                const int b = p[0], g = p[1], r = p[2];
                const int v = std::max({b, g, r});
                ++tot;
                if ((b - r) >= 10 && v >= 18 && v <= 190) ++hit;
            }
        }
        if (tot <= 0 || static_cast<double>(hit) / static_cast<double>(tot) < 0.55) {
            return std::nullopt;
        }
    }

    return close_hit;
}

std::optional<FriendSummaryHit> detect_friend_summary_popup(const ImageView& frame_bgr) {
    if (frame_bgr.empty()) {
        return std::nullopt;
    }
    CoordMapper mapper(frame_bgr.width(), frame_bgr.height());
    return detect_friend_summary_popup(frame_bgr, mapper);
}

} // namespace petit
