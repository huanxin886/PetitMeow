#include "cooking_vision.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "petit/png_loader.hpp"
#include "craft_shop_internal.hpp"
#include "../task_service_bundle.hpp"

namespace petit {

namespace {

using detail::craft_shop::scale_tpl;
using detail::craft_shop::scale_tpl_xy;

double region_color_match_ratio(const ImageView& frame_bgr,
                                const Rect& roi,
                                const std::array<double, 3>& ref_bgr,
                                double max_dist) {
    const Rect r = roi.clamped(frame_bgr.width(), frame_bgr.height());
    if (r.empty() || frame_bgr.channels() < 3) return 0.0;
    int ok = 0;
    const int total = r.w * r.h;
    for (int y = r.y; y < r.y + r.h; ++y) {
        for (int x = r.x; x < r.x + r.w; ++x) {
            const std::uint8_t* p = frame_bgr.ptr(x, y);
            const double d0 = static_cast<double>(p[0]) - ref_bgr[0];
            const double d1 = static_cast<double>(p[1]) - ref_bgr[1];
            const double d2 = static_cast<double>(p[2]) - ref_bgr[2];
            if ((d0 * d0 + d1 * d1 + d2 * d2) <= max_dist * max_dist) {
                ++ok;
            }
        }
    }
    return static_cast<double>(ok) / static_cast<double>(std::max(1, total));
}

bool has_gold_reward_title_ink(const ImageView& patch_bgr) {
    if (patch_bgr.empty() || patch_bgr.channels() < 3) return false;
    int gold = 0;
    const int total = patch_bgr.width() * patch_bgr.height();
    for (int y = 0; y < patch_bgr.height(); ++y) {
        for (int x = 0; x < patch_bgr.width(); ++x) {
            const std::uint8_t* p = patch_bgr.ptr(x, y);
            std::uint8_t h = 0, sat = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, v);
            if (h >= 14 && h <= 38 && sat >= 60 && v >= 150) {
                ++gold;
            }
        }
    }
    return static_cast<double>(gold) / static_cast<double>(std::max(1, total)) >=
           CookingDetector::kRewardTitleGoldMinRatio;
}

} // namespace

namespace detail::cook {

Rect map_cook_roi(const CoordMapper& mapper, const RoiSpec& spec, int pad_y) {
    const Rect base = mapper.map_roi(spec);
    const double vs = mapper.vertical_scale();
    if (base.empty() || vs >= 0.99) return base;
    if (spec.anchor == Anchor::BottomLeft || spec.anchor == Anchor::BottomCenter ||
        spec.anchor == Anchor::BottomRight) {
        const Rect sr = mapper.safe_rect();
        const Rect squeezed = CoordMapper::scale_bottom_anchored_roi(
            base, sr.y + sr.h, mapper.frame_height(), vs, pad_y);
        const int x0 = std::min(base.x, squeezed.x);
        const int y0 = std::min(base.y, squeezed.y);
        const int x1 = std::max(base.x + base.w, squeezed.x + squeezed.w);
        const int y1 = std::max(base.y + base.h, squeezed.y + squeezed.h);
        return Rect{x0, y0, x1 - x0, y1 - y0}.clamped(mapper.frame_width(), mapper.frame_height());
    }
    RoiSpec squeezed_spec = spec;
    squeezed_spec.y *= vs;
    squeezed_spec.h = std::max(4.0, spec.h * vs + static_cast<double>(pad_y));
    const Rect squeezed = mapper.map_roi(squeezed_spec);
    const int x0 = std::min(base.x, squeezed.x);
    const int y0 = std::min(base.y, squeezed.y);
    const int x1 = std::max(base.x + base.w, squeezed.x + squeezed.w);
    const int y1 = std::max(base.y + base.h, squeezed.y + squeezed.h);
    return Rect{x0, y0, x1 - x0, y1 - y0}.clamped(mapper.frame_width(), mapper.frame_height());
}

std::string quality_short_label_cn(CookMaxQuality q) {
    switch (q) {
    case CookMaxQuality::White: return "仅白色（普通）";
    case CookMaxQuality::Blue: return "蓝色及以下";
    case CookMaxQuality::Purple: return "紫色及以下";
    case CookMaxQuality::Gold: return "金色及以下";
    }
    return "蓝色及以下";
}

std::string slot_block_message_cn(std::string_view reason, CookMaxQuality max_quality) {
    const std::string scope = quality_short_label_cn(max_quality);
    if (reason == "radiant_slot") {
        return "检测到炫彩/焕彩食材进入右侧槽位（严禁消耗），已立即拒做并安全停机。";
    }
    if (reason == "blue_slot") {
        return "检测到蓝色（优质）食材进入右侧槽位，超出所选品质上限（" + scope + "），已安全停机。";
    }
    if (reason == "purple_slot") {
        return "检测到紫色（特优）食材进入右侧槽位，超出所选品质上限（" + scope + "），已安全停机。";
    }
    if (reason == "gold_slot") {
        return "检测到金色（顶级）食材进入右侧槽位，超出所选品质上限（" + scope + "），已安全停机。";
    }
    if (reason == "no_slots") {
        return "未检测到右侧食材槽位，已安全停机。";
    }
    if (reason == "unknown_slot") {
        return "右侧食材槽位品质未能确认为允许范围（" + scope + "，可能为未知/炫彩或遮挡），已安全停机。";
    }
    return "右侧食材槽位未通过品质安全校验（" + scope + "），已安全停机。";
}

bool detect_cook_backpack_full(TaskContext& ctx, const ImageView& frame) {
    if (ctx.ocr == nullptr || ctx.mapper == nullptr || frame.empty()) return false;
    const Rect roi = ctx.mapper->map_roi(MobileCookingVision::kBackpackToastRoi720);
    if (roi.empty()) return false;
    const auto hits = ctx.ocr->recognize(frame, roi);
    std::string merged;
    for (const auto& h : hits) {
        merged += h.text;
    }
    return is_cook_backpack_full_text(merged);
}

} // namespace detail::cook

bool CookStartButtonHit::dimmed() const {
    return kind == CookButtonKind::Start && !enabled &&
           (yellow_ratio + dimmed_yellow_ratio) >= MobileCookingVision::kStartBtnYellowMinRatio;
}

// ---- CookProfile & MobileCookingVision 模板视觉与弹窗/结算检测实现 ----

CookProfile CookProfile::from_view(common::TaskProfileView view) {
    CookProfile p{};
    p.settle_s = view.read_double("settle_s", p.settle_s, 0.0, 10.0);
    p.double_check_s = view.read_double("double_check_s", p.double_check_s, 0.0, 5.0);
    p.poll_s = view.read_double("poll_s", p.poll_s, 0.005, 5.0);
    p.stage2_poll_s = view.read_double("stage2_poll_s", p.stage2_poll_s, 0.005, 5.0);
    p.skip_cd_s = view.read_double("skip_cd_s", p.skip_cd_s, 0.05, 10.0);
    p.reward_cd_s = view.read_double("reward_cd_s", p.reward_cd_s, 0.05, 10.0);
    p.post_click_timeout_s = view.read_double("post_click_timeout_s", p.post_click_timeout_s, 0.2, 60.0);
    p.retry_after_s = view.read_double("retry_after_s", p.retry_after_s, 0.1, 30.0);
    p.round_clear_timeout_s = view.read_double("round_clear_timeout_s", p.round_clear_timeout_s, 1.0, 120.0);
    p.qty_click_delay_s = view.read_double("qty_click_delay_s", p.qty_click_delay_s, 0.0, 5.0);
    p.miracle_feast_pause_s = view.read_double("miracle_feast_pause_s", p.miracle_feast_pause_s, 0.0, 15.0);
    p.start_cc = view.read_double("start_cc", MobileCookingVision::kStartBtnCcThreshold, 0.10, 0.99);
    p.reward_cont_cc = view.read_double("reward_cont_cc", CookingDetector::kRewardContinueCcThreshold, 0.10, 0.99);
    p.reward_title_cc = view.read_double("reward_title_cc", CookingDetector::kRewardTitleCcThreshold, 0.10, 0.99);
    return p;
}

CookProfile CookProfile::load(const ResourceResolver* resolver) {
    const auto profile = common::TaskProfile::load(resolver, "task_profiles/craft_shop.json");
    return from_view(profile.root().section("cook"));
}

void CookProfile::apply_defaults_to(AutoCookTaskConfig& cfg) const noexcept {
    const AutoCookTaskConfig def{};
    auto apply_if_default = [](double& field, double def_val, double prof_val) {
        if (std::abs(field - def_val) <= 1e-9) {
            field = prof_val;
        }
    };
    apply_if_default(cfg.settle_s, def.settle_s, settle_s);
    apply_if_default(cfg.double_check_s, def.double_check_s, double_check_s);
    apply_if_default(cfg.poll_s, def.poll_s, poll_s);
    apply_if_default(cfg.stage2_poll_s, def.stage2_poll_s, stage2_poll_s);
    apply_if_default(cfg.skip_cooldown_s, def.skip_cooldown_s, skip_cd_s);
    apply_if_default(cfg.reward_cooldown_s, def.reward_cooldown_s, reward_cd_s);
    apply_if_default(cfg.post_click_timeout_s, def.post_click_timeout_s, post_click_timeout_s);
    apply_if_default(cfg.retry_after_s, def.retry_after_s, retry_after_s);
    apply_if_default(cfg.round_clear_timeout_s, def.round_clear_timeout_s, round_clear_timeout_s);
    apply_if_default(cfg.quantity_click_delay_s, def.quantity_click_delay_s, qty_click_delay_s);
    apply_if_default(cfg.miracle_feast_pause_s, def.miracle_feast_pause_s, miracle_feast_pause_s);
}

void MobileCookingVision::apply_profile(const CookProfile& profile) {
    start_cc_threshold_ = std::clamp(profile.start_cc, 0.10, 0.99);
    reward_cont_cc_threshold_ = std::clamp(profile.reward_cont_cc, 0.10, 0.99);
    reward_title_cc_threshold_ = std::clamp(profile.reward_title_cc, 0.10, 0.99);
}

void MobileCookingVision::set_start_btn(const Image& img, double tpl_scale) {
    start_btn_variants_.clear();
    add_start_btn_variant(img, tpl_scale);
}

void MobileCookingVision::set_insufficient_btn(const Image& img, double tpl_scale) {
    insufficient_btn_variants_.clear();
    add_insufficient_btn_variant(img, tpl_scale);
}

void MobileCookingVision::set_explore_btn(const Image& img, double tpl_scale) {
    explore_btn_variants_.clear();
    add_explore_btn_variant(img, tpl_scale);
}

void MobileCookingVision::set_hq_title(const Image& img, double tpl_scale) {
    hq_title_variants_.clear();
    add_hq_title_variant(img, tpl_scale);
}

void MobileCookingVision::set_hq_cancel(const Image& img, double tpl_scale) {
    hq_cancel_variants_.clear();
    add_hq_cancel_variant(img, tpl_scale);
}

void MobileCookingVision::set_hq_confirm(const Image& img, double tpl_scale) {
    hq_confirm_gray_ = img.empty() ? Image{} : to_gray8(img.view());
    hq_confirm_scale_ = tpl_scale > 0.0 ? tpl_scale : 1.0;
}

void MobileCookingVision::set_skip_icon(const Image& bgra_or_bgr) {
    stage_detector_.set_skip_icon(bgra_or_bgr);
    has_skip_tpl_ = !bgra_or_bgr.empty();
}

void MobileCookingVision::set_reward_title(const Image& img, double tpl_scale) {
    stage_detector_.set_reward_title(img);
    reward_title_variants_.clear();
    add_reward_title_variant(img, tpl_scale);
}

void MobileCookingVision::set_reward_continue(const Image& img, double tpl_scale) {
    stage_detector_.set_reward_continue(img);
    reward_cont_variants_.clear();
    add_reward_continue_variant(img, tpl_scale);
}

void MobileCookingVision::set_showcase_leaves(const Image& img) {
    stage_detector_.set_showcase_leaves(img);
    has_showcase_tpl_ = !img.empty();
}

Result<bool> MobileCookingVision::load_from_resolver(const ResourceResolver& resolver,
                                                     const CookProfile* profile) {
    apply_profile(profile != nullptr ? *profile : CookProfile::load(&resolver));
    int loaded = 0;
    auto load_one = [&](std::string_view rel, auto setter) {
        if (auto p = resolver.resolve_image(rel); p.has_value()) {
            if (auto img = load_png_file(*p); img.ok()) {
                setter(img.value, resolver.resolve_image_scale_factor(rel));
                ++loaded;
            }
        }
    };

    load_one("exploration/cook_start_btn.png", [&](const Image& im, double sc) { set_start_btn(im, sc); });
    load_one("exploration/cook_start_btn_en.png", [&](const Image& im, double sc) { add_start_btn_variant(im, sc); });
    load_one("exploration/cook_insufficient_btn.png", [&](const Image& im, double sc) { set_insufficient_btn(im, sc); });
    load_one("exploration/cook_insufficient_btn_en.png", [&](const Image& im, double sc) { add_insufficient_btn_variant(im, sc); });
    load_one("exploration/cook_explore_btn.png", [&](const Image& im, double sc) { set_explore_btn(im, sc); });
    load_one("exploration/cook_explore_btn_en.png", [&](const Image& im, double sc) { add_explore_btn_variant(im, sc); });
    load_one("exploration/cook_hq_title.png", [&](const Image& im, double sc) { set_hq_title(im, sc); });
    load_one("exploration/cook_hq_title_en.png", [&](const Image& im, double sc) { add_hq_title_variant(im, sc); });
    load_one("exploration/cook_hq_cancel.png", [&](const Image& im, double sc) { set_hq_cancel(im, sc); });
    load_one("exploration/cook_hq_cancel_en.png", [&](const Image& im, double sc) { add_hq_cancel_variant(im, sc); });
    load_one("exploration/cook_hq_confirm.png", [&](const Image& im, double sc) { set_hq_confirm(im, sc); });
    load_one("exploration/cook_miracle_fork.png", [&](const Image& im, double sc) { add_miracle_marker(im, sc); });
    load_one("exploration/cook_miracle_feast_en.png", [&](const Image& im, double sc) { add_miracle_marker(im, sc); });
    load_one("exploration/cook_perfect_en.png", [&](const Image& im, double sc) { set_perfect_marker(im, sc); });

    // stage_detector_ 内部保留 720P/1080P 归一化缩放因子，供 detect_skip / detect_showcase 无损采样。
    if (auto sr = stage_detector_.load_from_resolver(resolver); sr.ok()) {
        has_skip_tpl_ = resolver.resolve_image("exploration/cook_skip_icon.png").has_value();
        has_showcase_tpl_ = resolver.resolve_image("exploration/cook_showcase_leaves.png").has_value();
        ++loaded;
    }
    load_one("exploration/cook_reward_title.png", [&](const Image& im, double sc) { add_reward_title_variant(im, sc); });
    load_one("exploration/cook_reward_title_en.png", [&](const Image& im, double sc) { add_reward_title_variant(im, sc); });
    load_one("exploration/cook_reward_continue.png", [&](const Image& im, double sc) { add_reward_continue_variant(im, sc); });
    load_one("exploration/cook_reward_continue_en.png", [&](const Image& im, double sc) { add_reward_continue_variant(im, sc); });

    if (loaded == 0) {
        return Result<bool>::failure("未加载到自动烹饪识别模板");
    }
    return Result<bool>::success(true);
}

bool MobileCookingVision::auto_cook_ready() const {
    return !start_btn_variants_.empty() && !hq_title_variants_.empty() && !hq_cancel_variants_.empty() &&
           has_skip_tpl_ && has_reward_title_tpl_ && has_reward_cont_tpl_;
}

bool MobileCookingVision::assist_ready() const {
    return has_skip_tpl_ || has_reward_title_tpl_ || has_reward_cont_tpl_ || has_showcase_tpl_;
}

std::optional<CookStartButtonHit> MobileCookingVision::detect_cook_button(const ImageView& frame,
                                                                          const CoordMapper& mapper) const {
    if (frame.empty() || frame.channels() < 3) return std::nullopt;
    if (start_btn_variants_.empty() && insufficient_btn_variants_.empty()) return std::nullopt;

    const Rect roi = detail::cook::map_cook_roi(mapper, kStartBtnRoi720).clamped(frame.width(), frame.height());
    if (roi.empty()) return std::nullopt;
    const Image crop_bgr = to_bgr24(frame.subview(roi));
    const Image crop_gray = to_gray8(crop_bgr.view());
    const double s = std::max(0.25, mapper.scale());
    const double vs = mapper.vertical_scale();

    std::optional<CookStartButtonHit> best_start;
    for (const auto& v : start_btn_variants_) {
        const double eff_s = s * v.scale;
        const auto m = detail::match_template_in_roi_xy(
            frame, roi, v.gray, eff_s, eff_s * vs, start_cc_threshold_,
            MatchMethod::CCoeffNormed, &crop_gray);
        if (!m.has_value() || (best_start.has_value() && m->score <= best_start->score)) continue;

        const ImageView patch = crop_bgr.subview(m->local_box);
        int yellow = 0, dimmed_yellow = 0, teal = 0;
        const int total = std::max(1, patch.width() * patch.height());
        for (int y = 0; y < patch.height(); ++y) {
            for (int x = 0; x < patch.width(); ++x) {
                const std::uint8_t* p = patch.ptr(x, y);
                std::uint8_t h = 0, sat = 0, val = 0;
                bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, val);
                if (h >= 15 && h <= 32) {
                    if (sat >= kStartBtnYellowMinSat && val >= kStartBtnBrightMinVal) {
                        ++yellow;
                    } else if (sat >= kStartBtnDimmedMinSat && val >= kStartBtnDimmedMinVal &&
                               val < kStartBtnBrightMinVal) {
                        ++dimmed_yellow;
                    }
                } else if (h >= 80 && h <= 105 && sat >= 80 && val >= 120) {
                    ++teal;
                }
            }
        }
        const double y_ratio = static_cast<double>(yellow) / static_cast<double>(total);
        const double d_ratio = static_cast<double>(dimmed_yellow) / static_cast<double>(total);
        const double t_ratio = static_cast<double>(teal) / static_cast<double>(total);
        // 防止青绿色「探索菜肴」按钮在灰度相关度接近阈值时串判为「开始烹饪」。
        if (!(t_ratio >= kExploreBtnTealMinRatio && y_ratio < 0.10 && d_ratio < 0.10)) {
            CookStartButtonHit hit{};
            hit.click_pt = m->center;
            hit.box = m->abs_box;
            hit.score = m->score;
            hit.yellow_ratio = y_ratio;
            hit.dimmed_yellow_ratio = d_ratio;
            hit.enabled = (y_ratio >= kStartBtnYellowMinRatio);
            hit.kind = CookButtonKind::Start;
            best_start = hit;
        }
    }
    if (best_start.has_value()) {
        return best_start;
    }

    std::optional<CookStartButtonHit> best_insuff;
    for (const auto& v : insufficient_btn_variants_) {
        const double eff_s = s * v.scale;
        const auto m = detail::match_template_in_roi_xy(
            frame, roi, v.gray, eff_s, eff_s * vs, start_cc_threshold_,
            MatchMethod::CCoeffNormed, &crop_gray);
        if (!m.has_value() || (best_insuff.has_value() && m->score <= best_insuff->score)) continue;
        if (patch_gray_std(crop_gray.view(), m->local_box) >= 10.0) {
            CookStartButtonHit hit{};
            hit.click_pt = m->center;
            hit.box = m->abs_box;
            hit.score = m->score;
            hit.yellow_ratio = 0.0;
            hit.dimmed_yellow_ratio = 0.0;
            hit.enabled = false;
            hit.kind = CookButtonKind::Insufficient;
            best_insuff = hit;
        }
    }
    return best_insuff;
}

std::optional<CookExploreButtonHit> MobileCookingVision::detect_explore_button(const ImageView& frame,
                                                                               const CoordMapper& mapper) const {
    if (explore_btn_variants_.empty() || frame.empty() || frame.channels() < 3) return std::nullopt;
    const Rect roi = detail::cook::map_cook_roi(mapper, kStartBtnRoi720).clamped(frame.width(), frame.height());
    if (roi.empty()) return std::nullopt;

    const Image crop_bgr = to_bgr24(frame.subview(roi));
    const Image crop_gray = to_gray8(crop_bgr.view());
    const double s = std::max(0.25, mapper.scale());
    const double vs = mapper.vertical_scale();
    std::optional<CookExploreButtonHit> best_hit;
    for (const auto& v : explore_btn_variants_) {
        const double eff_s = s * v.scale;
        const auto m = detail::match_template_in_roi_xy(
            frame, roi, v.gray, eff_s, eff_s * vs, kExploreBtnCcThreshold,
            MatchMethod::CCoeffNormed, &crop_gray);
        if (!m.has_value() || (best_hit.has_value() && m->score <= best_hit->score)) continue;

        const ImageView patch = crop_bgr.subview(m->local_box);
        int teal = 0;
        const int total = std::max(1, patch.width() * patch.height());
        for (int y = 0; y < patch.height(); ++y) {
            for (int x = 0; x < patch.width(); ++x) {
                const std::uint8_t* p = patch.ptr(x, y);
                std::uint8_t h = 0, sat = 0, val = 0;
                bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, val);
                if (h >= 80 && h <= 105 && sat >= 80 && val >= 120) {
                    ++teal;
                }
            }
        }
        const double teal_ratio = static_cast<double>(teal) / static_cast<double>(total);
        if (teal_ratio < kExploreBtnTealMinRatio) continue;
        best_hit = CookExploreButtonHit{m->center, m->abs_box, m->score, teal_ratio};
    }
    return best_hit;
}

bool MobileCookingVision::match_hq_modal_structure(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;

    static constexpr std::array<double, 3> kHdrRef{61.0, 65.0, 67.0};
    static constexpr std::array<double, 3> kCreamRef{212.0, 234.0, 236.0};
    static constexpr std::array<double, 3> kBtnRef{42.0, 46.0, 53.0};

    // 按移动端实机标定弹窗几何采样：深棕顶栏 y=75..135、米白主体 y=450..560、底部双深色胶囊 y=600..644（窄屏按 vs 纵向收窄）。
    const double vs = mapper.vertical_scale();
    const Rect hdr_l = mapper.map_roi({Anchor::TopCenter, -440.0, 75.0 * vs, 160.0, 60.0 * vs});
    const Rect hdr_r = mapper.map_roi({Anchor::TopCenter, 280.0, 75.0 * vs, 160.0, 60.0 * vs});
    if (region_color_match_ratio(frame_bgr, hdr_l, kHdrRef, 28.0) < 0.70 ||
        region_color_match_ratio(frame_bgr, hdr_r, kHdrRef, 28.0) < 0.70) {
        return false;
    }

    const Rect body = mapper.map_roi({Anchor::TopCenter, -380.0, 450.0 * vs, 760.0, 110.0 * vs});
    if (region_color_match_ratio(frame_bgr, body, kCreamRef, 28.0) < 0.70) {
        return false;
    }

    const Rect left_btn = mapper.map_roi({Anchor::BottomCenter, -230.0, -120.0 * vs, 200.0, 44.0 * vs});
    const Rect right_btn = mapper.map_roi({Anchor::BottomCenter, 25.0, -120.0 * vs, 200.0, 44.0 * vs});
    return region_color_match_ratio(frame_bgr, left_btn, kBtnRef, 30.0) >= 0.55 &&
           region_color_match_ratio(frame_bgr, right_btn, kBtnRef, 30.0) >= 0.55;
}

std::optional<HighQualityWarningHit> MobileCookingVision::detect_high_quality_warning(
    const ImageView& frame,
    const CoordMapper& mapper,
    bool allow_structural_fallback) const {
    if (frame.empty() || frame.channels() < 3) return std::nullopt;
    const double s = std::max(0.25, mapper.scale());
    const double vs = mapper.vertical_scale();

    double title_cc = 0.0;
    if (!hq_title_variants_.empty()) {
        const Rect roi = detail::cook::map_cook_roi(mapper, kHqTitleRoi720).clamped(frame.width(), frame.height());
        if (!roi.empty()) {
            const Image cg = to_gray8(frame.subview(roi));
            for (const auto& v : hq_title_variants_) {
                const double eff_s = s * v.scale;
                if (const auto m = detail::match_template_in_roi_xy(
                        frame, roi, v.gray, eff_s, eff_s * vs, title_cc, MatchMethod::CCoeffNormed, &cg);
                    m.has_value() && m->score > title_cc) {
                    title_cc = m->score;
                }
            }
        }
    }

    double cancel_cc = 0.0;
    Point cancel_pt = mapper.map_point(kHqCancelFallback720);
    bool cancel_located = false;
    if (!hq_cancel_variants_.empty()) {
        const Rect roi = detail::cook::map_cook_roi(mapper, kHqCancelRoi720).clamped(frame.width(), frame.height());
        if (!roi.empty()) {
            const Image cg = to_gray8(frame.subview(roi));
            for (const auto& v : hq_cancel_variants_) {
                const double eff_s = s * v.scale;
                if (const auto m = detail::match_template_in_roi_xy(
                        frame, roi, v.gray, eff_s, eff_s * vs, cancel_cc, MatchMethod::CCoeffNormed, &cg);
                    m.has_value() && m->score > cancel_cc) {
                    cancel_cc = m->score;
                    if (cancel_cc >= kHqStructuralCancelCc) {
                        cancel_pt = m->center;
                        cancel_located = true;
                    }
                }
            }
        }
    }

    double confirm_cc = 0.0;
    Point confirm_pt = mapper.map_point(kHqConfirmFallback720);
    bool confirm_located = false;
    if (!hq_confirm_gray_.empty()) {
        const Rect roi = detail::cook::map_cook_roi(mapper, kHqConfirmRoi720).clamped(frame.width(), frame.height());
        if (!roi.empty()) {
            const double eff_s = s * hq_confirm_scale_;
            if (const auto m = detail::match_template_in_roi_xy(
                    frame, roi, hq_confirm_gray_, eff_s, eff_s * vs, -2.0);
                m.has_value()) {
                confirm_cc = m->score;
                if (confirm_cc >= kHqStructuralCancelCc) {
                    confirm_pt = m->center;
                    confirm_located = true;
                }
            }
        }
    }
    if (!confirm_located && cancel_located) {
        const int dx = static_cast<int>(std::lround(kHqConfirmDx720 * s));
        const Point min_pt = mapper.map_point({Anchor::BottomCenter, 25.0, -98.0});
        const Point max_pt = mapper.map_point({Anchor::BottomCenter, 230.0, -98.0});
        confirm_pt = {std::clamp(cancel_pt.x + dx, min_pt.x, max_pt.x), cancel_pt.y};
    }

    const bool structural = match_hq_modal_structure(frame, mapper);
    const bool matched =
        (title_cc >= kHqTitleCcThreshold &&
         (cancel_cc >= kHqCancelCcThreshold || confirm_cc >= kHqConfirmCcThreshold)) ||
        (structural &&
         (title_cc >= kHqStructuralTitleCc || cancel_cc >= kHqStructuralCancelCc ||
          confirm_cc >= kHqStructuralCancelCc)) ||
        (allow_structural_fallback && structural);
    if (!matched) {
        return std::nullopt;
    }
    return HighQualityWarningHit{cancel_pt, confirm_pt, title_cc, cancel_cc, confirm_cc, structural};
}

std::optional<CookHit> MobileCookingVision::detect_skip(const ImageView& frame,
                                                        const CoordMapper& mapper) const {
    return stage_detector_.detect_skip(frame, mapper);
}

std::optional<double> MobileCookingVision::detect_reward_title(const ImageView& frame,
                                                               const CoordMapper& mapper) const {
    if (reward_title_variants_.empty() || frame.empty() || frame.channels() < 3) return std::nullopt;
    // #759：加宽至 240px 以容纳英文「Items Obtained」结算标题。
    const Rect roi = mapper.map_roi({Anchor::TopCenter, -120.0, 130.0, 240.0, 85.0})
                         .clamped(frame.width(), frame.height());
    if (roi.empty()) return std::nullopt;

    const Image crop_bgr = to_bgr24(frame.subview(roi));
    const Image crop_gray = to_gray8(crop_bgr.view());
    const double s = std::max(0.25, mapper.scale());
    std::optional<double> best_score;

    for (const auto& v : reward_title_variants_) {
        const double eff_s = s * v.scale;
        const Image tpl = scale_tpl(v.gray, eff_s, eff_s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
        if (tpl.width() > crop_gray.width() || tpl.height() > crop_gray.height()) continue;

        const MatchResult full = match_template_best(crop_gray.view(), tpl.view(), MatchMethod::CCoeffNormed);
        if (full.valid && full.score >= reward_title_cc_threshold_) {
            const Rect local_box{full.location.x, full.location.y, tpl.width(), tpl.height()};
            if (has_gold_reward_title_ink(crop_bgr.subview(local_box))) {
                if (!best_score.has_value() || full.score > *best_score) {
                    best_score = full.score;
                }
                continue;
            }
        }

        // 闪光遮挡单字回退：三等分切片中任意 2 片命中 >= 0.80 且对齐误差 <= 3px*s 仍判定命中。
        if (tpl.width() >= 18) {
            const int cw = tpl.width() / 3;
            struct SliceHit { int idx; Point expected_origin; double sc; };
            std::vector<SliceHit> good;
            for (int i = 0; i < 3; ++i) {
                const ImageView sub = tpl.subview({i * cw, 0, cw, tpl.height()});
                const MatchResult sm = match_template_best(crop_gray.view(), sub, MatchMethod::CCoeffNormed);
                if (sm.valid && sm.score >= CookingDetector::kRewardTitleCharCcThreshold) {
                    good.push_back({i, {sm.location.x - i * cw, sm.location.y}, sm.score});
                }
            }
            const int tol = std::max(3, static_cast<int>(std::lround(3.0 * s)));
            for (std::size_t i = 0; i < good.size(); ++i) {
                for (std::size_t j = i + 1; j < good.size(); ++j) {
                    if (std::abs(good[i].expected_origin.x - good[j].expected_origin.x) <= tol &&
                        std::abs(good[i].expected_origin.y - good[j].expected_origin.y) <= tol) {
                        const int ox = std::clamp(good[i].expected_origin.x, 0, std::max(0, crop_bgr.width() - tpl.width()));
                        const int oy = std::clamp(good[i].expected_origin.y, 0, std::max(0, crop_bgr.height() - tpl.height()));
                        const Rect local_box{ox, oy, tpl.width(), tpl.height()};
                        if (has_gold_reward_title_ink(crop_bgr.subview(local_box))) {
                            const double sc = std::min(good[i].sc, good[j].sc);
                            if (!best_score.has_value() || sc > *best_score) {
                                best_score = sc;
                            }
                        }
                    }
                }
            }
        }
    }
    return best_score;
}

std::optional<CookHit> MobileCookingVision::detect_reward(const ImageView& frame,
                                                          const CoordMapper& mapper) const {
    if (reward_cont_variants_.empty() || reward_title_variants_.empty() ||
        frame.empty() || frame.channels() < 3) {
        return std::nullopt;
    }
    const Rect cont_roi = mapper.map_roi({Anchor::BottomCenter, -110.0, -100.0, 220.0, 80.0})
                              .clamped(frame.width(), frame.height());
    if (cont_roi.empty()) return std::nullopt;

    const Image cont_gray = to_gray8(frame.subview(cont_roi));
    const double s = std::max(0.25, mapper.scale());
    double best_cont_sc = -1.0;
    Rect best_abs_box{};
    for (const auto& v : reward_cont_variants_) {
        const auto m = detail::match_template_in_roi(
            frame, cont_roi, v.gray, s * v.scale, reward_cont_cc_threshold_,
            MatchMethod::CCoeffNormed, &cont_gray);
        if (m.has_value() && m->score > best_cont_sc) {
            best_cont_sc = m->score;
            best_abs_box = m->abs_box;
        }
    }
    if (best_cont_sc < 0.0) return std::nullopt;

    const auto title_sc = detect_reward_title(frame, mapper);
    if (!title_sc.has_value()) return std::nullopt;

    return CookHit{CookStage::RewardContinue, CookingDetector::safe_continue_point(mapper),
                   best_abs_box, *title_sc, best_cont_sc};
}

std::optional<CookHit> MobileCookingVision::detect_showcase(const ImageView& frame,
                                                            const CoordMapper& mapper) const {
    return stage_detector_.detect_showcase(frame, mapper);
}

} // namespace petit
