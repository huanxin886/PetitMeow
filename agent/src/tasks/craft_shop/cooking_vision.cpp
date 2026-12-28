#include "cooking_vision.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include "petit/common/text/ascii_str.hpp"
#include "petit/common/vision/connected_components.hpp"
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

std::string compact_confirm_modal_text(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size();) {
        const auto c = static_cast<unsigned char>(raw[i]);
        if (c < 0x80) {
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
                out.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c));
            }
            ++i;
            continue;
        }
        // 过滤常见中文标点（，。？！：；、“”‘’（）【】）以抗 OCR 标点波动。
        if (i + 3 <= raw.size()) {
            const std::string_view ch = raw.substr(i, 3);
            if (ch == "，" || ch == "。" || ch == "？" || ch == "！" || ch == "：" ||
                ch == "；" || ch == "、" || ch == "（" || ch == "）" || ch == "【" ||
                ch == "】" || ch == "“" || ch == "”" || ch == "‘" || ch == "’") {
                i += 3;
                continue;
            }
        }
        out.push_back(static_cast<char>(c));
        ++i;
    }
    return out;
}

bool looks_like_cook_confirm_title_ocr(std::string_view raw) {
    const std::string norm = compact_confirm_modal_text(raw);
    if (norm.empty()) return false;
    if (MobileCookingVision::classify_cook_confirm_title_text(raw) != CookConfirmModalKind::Unknown) {
        return true;
    }
    const bool has_cook =
        norm.find("烹饪") != std::string::npos || norm.find("烹飪") != std::string::npos ||
        norm.find("料理") != std::string::npos || norm.find("cook") != std::string::npos;
    const bool has_confirm =
        norm.find("确认") != std::string::npos || norm.find("確認") != std::string::npos ||
        norm.find("confirm") != std::string::npos || norm.find("proceed") != std::string::npos;
    return has_cook && has_confirm;
}

} // namespace

const char* cook_confirm_modal_kind_to_string(CookConfirmModalKind kind) {
    switch (kind) {
    case CookConfirmModalKind::HighQualityOnly: return "high_quality_only";
    case CookConfirmModalKind::RadiantCreature: return "radiant_creature";
    case CookConfirmModalKind::Unknown: return "unknown";
    }
    return "unknown";
}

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
    if (reason == "excluded_item_model_unavailable") {
        return "已配置禁用物品但物品识别模型未就绪/已熔断，为防止误耗已停止烹饪。";
    }
    if (reason == "excluded_item_slot") {
        return "检测到禁用物品进入右侧槽位，已立即拒做并安全停机。";
    }
    if (reason == "no_slots") {
        return "未检测到右侧食材槽位，已安全停机。";
    }
    if (reason == "unknown_slot") {
        return "右侧食材槽位品质未能确认为允许范围（" + scope + "，可能为未知/炫彩或遮挡），已安全停机。";
    }
    return "右侧食材槽位未通过品质安全校验（" + scope + "），已安全停机。";
}

void apply_confirm_modal_cancel_result(const HighQualityWarningHit& hit,
                                       AutoCookTaskResult& res,
                                       std::string_view stage_prefix) {
    const std::string prefix = stage_prefix.empty() ? std::string() : (std::string(stage_prefix) + "，");
    const std::string rounds_tail = (res.rounds_completed > 0)
                                        ? ("（已完成 " + std::to_string(res.rounds_completed) + " 轮）")
                                        : std::string();
    if (hit.kind == CookConfirmModalKind::RadiantCreature) {
        res.stop_reason = "radiant_confirm_modal";
        res.message = prefix + "检测到焕彩生物烹饪确认弹窗（严禁消耗焕彩生物），已点击「取消」并安全停机" + rounds_tail + "。";
    } else if (hit.kind == CookConfirmModalKind::Unknown) {
        res.stop_reason = "hq_warning_modal";
        res.message = prefix + "检测到烹饪确认弹窗但未能正向确认为纯高品质食材（防误耗焕彩），已点击「取消」并安全停机" + rounds_tail + "。";
    } else {
        res.stop_reason = "hq_warning_modal";
        res.message = prefix + "检测到高品质食材确认弹窗，已点击「取消」并安全停机" + rounds_tail + "。";
    }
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

std::vector<std::string> sanitize_excluded_items(const std::vector<std::string>& raw) {
    std::vector<std::string> out;
    out.reserve(raw.size());
    std::unordered_set<std::string> seen;
    seen.reserve(raw.size());
    for (const auto& entry : raw) {
        const std::string cleaned = common::trim_ascii(entry);
        if (cleaned.empty()) continue;
        if (seen.insert(cleaned).second) {
            out.push_back(cleaned);
        }
    }
    return out;
}

std::string format_excluded_slot_block_message(const MobileSlotSafetyReport& report,
                                               int rounds_completed) {
    const int slot_no = (report.excluded_slot_index > 0) ? report.excluded_slot_index : 1;
    const std::string item_name =
        report.excluded_item_name.empty() ? std::string("未知物品") : report.excluded_item_name;
    char cos_buf[32];
    const float cos_val = std::isfinite(report.excluded_item_cos) ? report.excluded_item_cos : 0.0f;
    std::snprintf(cos_buf, sizeof(cos_buf), "%.2f", static_cast<double>(cos_val));

    std::string detail = item_name;
    if (report.excluded_item_id > 0) {
        detail += "（ID=" + std::to_string(report.excluded_item_id) + "，cos=" + std::string(cos_buf);
    } else {
        detail += "（cos=" + std::string(cos_buf);
    }
    if (!report.excluded_rule.empty()) {
        detail += "，命中禁用规则：" + report.excluded_rule;
    }
    detail += "）";

    std::string msg = "检测到禁用物品进入右侧第 " + std::to_string(slot_no) + " 槽位：" +
                      detail + "，已立即拒做并安全停机。";
    if (rounds_completed >= 0) {
        msg += "（已完成 " + std::to_string(rounds_completed) + " 轮）";
    }
    return msg;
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

CookConfirmModalKind MobileCookingVision::classify_cook_confirm_title_text(std::string_view text) {
    const std::string norm = compact_confirm_modal_text(text);
    if (norm.empty()) {
        return CookConfirmModalKind::Unknown;
    }

    // 1. 最高优先级：焕彩/炫彩/生物一票否决（覆盖简中/繁中/英文及常见 OCR 形近字如「换彩」）。
    //    实测对比：高品质弹窗写「高品质的食材」，焕彩弹窗写「焕彩生物」，两者词汇严格互斥。
    static constexpr std::array<std::string_view, 15> kRadiantTokens{
        "焕彩", "煥彩", "炫彩", "幻彩", "换彩", "焕采", "煥采", "生物",
        "radiant", "iridescent", "shiny", "prismatic", "creature",
        "dazzling", "shimmer",
    };
    for (const std::string_view tok : kRadiantTokens) {
        if (norm.find(tok) != std::string::npos) {
            return CookConfirmModalKind::RadiantCreature;
        }
    }

    // 2. 仅未命中任何焕彩/生物词时，正向白名单确认纯高品质食材弹窗。
    const bool zh_hq =
        norm.find("高品质") != std::string::npos ||
        norm.find("高品質") != std::string::npos ||
        ((norm.find("品质") != std::string::npos || norm.find("品質") != std::string::npos) &&
         norm.find("食材") != std::string::npos);
    const bool en_hq = norm.find("highquality") != std::string::npos;
    if (zh_hq || en_hq) {
        return CookConfirmModalKind::HighQualityOnly;
    }

    // 3. 其余任意未知/残缺标题均 Fail-Closed 返回 Unknown，严禁自动点击确认。
    return CookConfirmModalKind::Unknown;
}

std::vector<Point> MobileCookingVision::detect_confirm_modal_warning_badges(
    const ImageView& frame_bgr,
    const CoordMapper& mapper) {
    std::vector<Point> out;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return out;
    }
    const Rect roi = detail::cook::map_cook_roi(mapper, kCookConfirmBodyRoi720)
                         .clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.w < 16 || roi.h < 16) {
        return out;
    }

    const double s = std::max(0.25, mapper.scale());
    const int min_w = std::max(8, static_cast<int>(std::lround(14.0 * s)));
    const int max_w = std::max(min_w + 4, static_cast<int>(std::lround(36.0 * s)));
    const int min_h = std::max(8, static_cast<int>(std::lround(13.0 * s)));
    const int max_h = std::max(min_h + 4, static_cast<int>(std::lround(34.0 * s)));
    const int min_area = std::max(24, static_cast<int>(std::lround(90.0 * s * s)));
    const int max_area = std::max(min_area + 20, static_cast<int>(std::lround(600.0 * s * s)));

    // 标定特征（1280x720 虚拟屏实测）：黄三角角标 24x21px，亮黄 H∈[20..26], S>=140, V>=187，内部含深褐叹号内核。
    Image mask(roi.w, roi.h, PixelFormat::Gray8);
    for (int y = 0; y < roi.h; ++y) {
        std::uint8_t* dst = mask.row(y);
        for (int x = 0; x < roi.w; ++x) {
            const std::uint8_t* p = frame_bgr.ptr(roi.x + x, roi.y + y);
            std::uint8_t h = 0, sat = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, v);
            dst[x] = (h >= 16 && h <= 32 && sat >= 130 && v >= 175) ? 255 : 0;
        }
    }

    std::vector<std::int32_t> labels;
    const auto comps = common::find_connected_components(
        common::GrayView{mask.data(), roi.w, roi.h, mask.stride()},
        common::Connectivity::Eight, &labels);
    const std::size_t expected_pixels =
        static_cast<std::size_t>(roi.w) * static_cast<std::size_t>(roi.h);
    if (comps.empty() || labels.size() != expected_pixels) {
        return out;
    }

    for (std::size_t idx = 0; idx < comps.size(); ++idx) {
        const auto& c = comps[idx];
        if (c.area < min_area || c.area > max_area) continue;
        if (c.w < min_w || c.w > max_w || c.h < min_h || c.h > max_h) continue;
        const double aspect = static_cast<double>(c.w) / static_cast<double>(std::max(1, c.h));
        if (aspect < 0.75 || aspect > 1.55) continue;

        // 排斥纯黄食材（如柠檬/玉米/蛋黄，含奇数高度对称圆形与深色外描边/槽底）：
        // 1) 奇数高度跳过正中行，防止对称圆形/方形因中线归属下偏绕过上窄下宽检验；
        // 2) 仅统计每行被亮黄轮廓左右夹持的内部暗色内核像素（感叹号笔画），彻底排斥外框暗边与圆角背景。
        // 实测标定（mumu_vd2_real.png）：720p/1080p 下 bot/top≈1.77、enc_ratio≈0.19..0.25；对称实心黄圆为 1.00 / 0.00。
        const int half_h = c.h / 2;
        const int top_end = c.y + half_h;
        const int bottom_start = c.y + c.h - half_h;
        const std::int32_t target_label = static_cast<std::int32_t>(idx + 1u);
        int top_yellow = 0;
        int bottom_yellow = 0;
        int enclosed_dark = 0;
        for (int y = c.y; y < c.y + c.h; ++y) {
            const std::int32_t* lrow = labels.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(roi.w);
            int row_min_x = c.x + c.w;
            int row_max_x = -1;
            int row_yellow = 0;
            for (int x = c.x; x < c.x + c.w; ++x) {
                if (lrow[x] == target_label) {
                    ++row_yellow;
                    if (x < row_min_x) row_min_x = x;
                    if (x > row_max_x) row_max_x = x;
                }
            }
            if (row_yellow > 0) {
                if (y < top_end) {
                    top_yellow += row_yellow;
                } else if (y >= bottom_start) {
                    bottom_yellow += row_yellow;
                }
                for (int x = row_min_x + 1; x < row_max_x; ++x) {
                    if (lrow[x] != target_label) {
                        const std::uint8_t* p = frame_bgr.ptr(roi.x + x, roi.y + y);
                        if (std::max({p[0], p[1], p[2]}) <= 105) {
                            ++enclosed_dark;
                        }
                    }
                }
            }
        }
        const double enclosed_dark_ratio =
            static_cast<double>(enclosed_dark) / static_cast<double>(std::max(1, c.area + enclosed_dark));
        if (enclosed_dark_ratio < 0.08 || enclosed_dark_ratio > 0.55) continue;
        if (top_yellow <= 0 || static_cast<double>(bottom_yellow) < static_cast<double>(top_yellow) * 1.25) {
            continue;
        }
        out.push_back(Point{roi.x + c.x + c.w / 2, roi.y + c.y + c.h / 2});
    }
    return out;
}

std::optional<HighQualityWarningHit> MobileCookingVision::detect_high_quality_warning(
    const ImageView& frame,
    const CoordMapper& mapper,
    bool allow_structural_fallback,
    IOcrProvider* ocr) const {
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
    bool matched =
        (title_cc >= kHqTitleCcThreshold &&
         (cancel_cc >= kHqCancelCcThreshold || confirm_cc >= kHqConfirmCcThreshold)) ||
        (structural &&
         (title_cc >= kHqStructuralTitleCc || cancel_cc >= kHqStructuralCancelCc ||
          confirm_cc >= kHqStructuralCancelCc)) ||
        (allow_structural_fallback && structural);

    std::string title_ocr_text;
    bool ocr_ran = false;
    auto run_title_ocr_once = [&]() {
        if (ocr_ran || ocr == nullptr) return;
        ocr_ran = true;
        const Rect ocr_roi =
            detail::cook::map_cook_roi(mapper, kCookConfirmTitleOcrRoi720).clamped(frame.width(), frame.height());
        if (ocr_roi.empty()) return;
        const auto hits = ocr->recognize(frame, ocr_roi);
        for (const auto& h : hits) {
            if (!h.text.empty()) {
                if (!title_ocr_text.empty()) title_ocr_text.push_back(' ');
                title_ocr_text += h.text;
            }
        }
    };

    // 即使 allow_structural_fallback=false（预检/辅助/确认帧），若弹窗几何结构命中且顶栏 OCR 确认是烹饪确认弹窗，
    // 仍立刻捕获（覆盖多语言与焕彩生物等非 cook_hq_title 模板变体）。
    if (!matched && structural && ocr != nullptr) {
        run_title_ocr_once();
        if (looks_like_cook_confirm_title_ocr(title_ocr_text)) {
            matched = true;
        }
    }
    if (!matched) {
        return std::nullopt;
    }

    // ---- 普适 Fail-Closed 弹窗分类：仅明确正向确认为纯高品质食材弹窗才标 HighQualityOnly ----
    const auto badges = detect_confirm_modal_warning_badges(frame, mapper);
    const bool has_badge = !badges.empty();
    CookConfirmModalKind kind = CookConfirmModalKind::Unknown;

    if (ocr != nullptr) {
        run_title_ocr_once();
        kind = classify_cook_confirm_title_text(title_ocr_text);
        // 有 OCR 时严格以标题语义为准；OCR 为空或无法归类时保持 Unknown（Fail-Closed，绝不凭低分模板误放行焕彩）。
    } else {
        // 无 OCR 降级分支（主要为离线单测或 OCR 缺失环境）：
        // 仅当纯高品质模板高置信匹配 (>=0.85，远高于焕彩弹窗 ~0.705) 且无黄三角警告角标时才放行 HighQualityOnly；
        // 若检出黄三角警告角标且模板分不足 0.85，明确判为 RadiantCreature；其余一律 Fail-Closed Unknown。
        if (title_cc >= kHqPureTitleCcThreshold && !has_badge) {
            kind = CookConfirmModalKind::HighQualityOnly;
        } else if (has_badge && title_cc < kHqPureTitleCcThreshold) {
            kind = CookConfirmModalKind::RadiantCreature;
        } else {
            kind = CookConfirmModalKind::Unknown;
        }
    }

    return HighQualityWarningHit{
        cancel_pt,
        confirm_pt,
        title_cc,
        cancel_cc,
        confirm_cc,
        structural,
        kind,
        has_badge,
        static_cast<int>(badges.size()),
        std::move(title_ocr_text),
    };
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
