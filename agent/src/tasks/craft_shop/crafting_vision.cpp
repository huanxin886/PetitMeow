#include "petit/shop_craft.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "petit/png_loader.hpp"

namespace petit {

namespace {

Image scale_image_if_needed(const Image& src, double ui_scale, InterpMode mode) {
    if (src.empty() || std::abs(ui_scale - 1.0) < 0.02) {
        return src;
    }
    const int w = std::max(2, static_cast<int>(std::lround(src.width() * ui_scale)));
    const int h = std::max(2, static_cast<int>(std::lround(src.height() * ui_scale)));
    return resize(src.view(), w, h, mode);
}

} // namespace

// ============================================================================
// CraftingVision
// ============================================================================

Result<bool> CraftingVision::load_from_resolver(const ResourceResolver& resolver,
                                                const CookingDetector* shared_cooking) {
    shared_cooking_ = shared_cooking;
    int loaded = 0;

    if (auto p = resolver.resolve_image("exploration/craft_confirm_btn.png"); p) {
        if (auto img = load_png_file(*p); img.ok()) {
            set_confirm_template(img.value, resolver.resolve_image_scale_factor("exploration/craft_confirm_btn.png"));
            ++loaded;
        }
    }
    if (auto p = resolver.resolve_image("exploration/craft_done_title.png"); p) {
        if (auto img = load_png_file(*p); img.ok()) {
            set_done_title_template(img.value, resolver.resolve_image_scale_factor("exploration/craft_done_title.png"));
            ++loaded;
        }
    }
    if (auto p = resolver.resolve_image("exploration/craft_continue_btn.png"); p) {
        if (auto img = load_png_file(*p); img.ok()) {
            set_continue_template(img.value, resolver.resolve_image_scale_factor("exploration/craft_continue_btn.png"));
            ++loaded;
        }
    }

    // 跳过动画 100% 复用既有 exploration/cook_skip_icon.png（实机 CCoeff=0.999）。
    if (shared_cooking_ == nullptr || !shared_cooking_->has_any_template()) {
        if (auto r = own_cooking_.load_from_resolver(resolver); r.ok()) {
            ++loaded;
        }
    } else {
        ++loaded;
    }

    if (loaded == 0) {
        return Result<bool>::failure("未加载到手工制作视觉模板");
    }
    return Result<bool>::success(true);
}

void CraftingVision::set_confirm_template(const Image& img, double scale_factor) {
    confirm_gray_ = img.empty() ? Image{} : to_gray8(img.view());
    confirm_tpl_scale_ = (scale_factor > 0.0) ? scale_factor : 1.0;
}

void CraftingVision::set_done_title_template(const Image& img, double scale_factor) {
    done_title_gray_ = img.empty() ? Image{} : to_gray8(img.view());
    done_title_tpl_scale_ = (scale_factor > 0.0) ? scale_factor : 1.0;
}

void CraftingVision::set_continue_template(const Image& img, double scale_factor) {
    continue_gray_ = img.empty() ? Image{} : to_gray8(img.view());
    continue_tpl_scale_ = (scale_factor > 0.0) ? scale_factor : 1.0;
}

void CraftingVision::set_skip_icon(const Image& bgra_or_bgr) {
    own_cooking_.set_skip_icon(bgra_or_bgr);
}

void CraftingVision::set_shared_cooking(const CookingDetector* cooking) {
    shared_cooking_ = cooking;
}

bool CraftingVision::skip_ready() const {
    if (shared_cooking_ != nullptr && shared_cooking_->has_any_template()) {
        return true;
    }
    return own_cooking_.has_any_template();
}

Point CraftingVision::accept_button_point(const CoordMapper& mapper) {
    // 实机 craft_04_done.png：左侧「收下」胶囊 [371,598,238,58]，点击中心 (490, 626)。
    return mapper.map_point({Anchor::BottomCenter, -150.0, -94.0});
}

Point CraftingVision::continue_button_point(const CoordMapper& mapper) {
    // 实机 craft_04_done.png：右侧「继续制作」胶囊 [694,598,238,58]，点击中心 (813, 626)。
    return mapper.map_point({Anchor::BottomCenter, 173.0, -94.0});
}

Point CraftingVision::confirm_button_point(const CoordMapper& mapper) {
    // 实机 craft_02_detail.png：「确认制作」胶囊 [901,628,238,58]，点击中心 (1020, 655)。
    return mapper.map_point({Anchor::BottomRight, -260.0, -65.0});
}

Point CraftingVision::quantity_plus_point(const CoordMapper& mapper) {
    // 实机 craft_02_detail.png：数量步进「+」圆钮 [1129,558,42,41]，中心 (1150, 578)。
    return mapper.map_point({Anchor::BottomRight, -130.0, -142.0});
}

Rect CraftingVision::confirm_btn_roi(const CoordMapper& mapper) {
    // 720P: [900, 615, 340, 100]，覆盖 [950,631,178,42] 并留安全边距。
    return mapper.map_roi({Anchor::BottomRight, -380.0, -105.0, 340.0, 100.0});
}

Rect CraftingVision::done_title_roi(const CoordMapper& mapper) {
    // 720P: [90, 75, 270, 105]，覆盖左上角金色「制作完成」横幅 [142,110,162,48]。
    return mapper.map_roi({Anchor::TopLeft, 90.0, 75.0, 270.0, 105.0});
}

Rect CraftingVision::continue_btn_roi(const CoordMapper& mapper) {
    // 720P: [680, 590, 300, 100]，覆盖「继续制作」胶囊 [742,605,178,44]。
    return mapper.map_roi({Anchor::BottomCenter, 40.0, -130.0, 300.0, 100.0});
}

Rect CraftingVision::accept_btn_roi(const CoordMapper& mapper) {
    // 720P: [400, 602, 180, 48]，覆盖左侧「收下」胶囊文字区 [371,598,238,58]。
    return mapper.map_roi({Anchor::BottomCenter, -240.0, -118.0, 180.0, 48.0});
}

Rect CraftingVision::quantity_plus_roi(const CoordMapper& mapper) {
    // 720P: [1128, 557, 44, 43]，精确框住数量步进「+」圆钮 [1129,558,42,41]。
    return mapper.map_roi({Anchor::BottomRight, -152.0, -163.0, 44.0, 43.0});
}

bool CraftingVision::verify_dark_pill_patch(const ImageView& patch_bgr, double* out_dark_ratio) {
    if (patch_bgr.empty() || patch_bgr.channels() < 3) {
        return false;
    }
    const Image gray = to_gray8(patch_bgr);
    if (patch_gray_std(gray.view()) < kDarkPillMinStd) {
        return false;
    }
    const int total = patch_bgr.width() * patch_bgr.height();
    if (total <= 0) return false;

    int dark_cnt = 0;
    int bright_cnt = 0;
    for (int y = 0; y < patch_bgr.height(); ++y) {
        const std::uint8_t* brow = patch_bgr.row(y);
        const std::uint8_t* grow = gray.row(y);
        for (int x = 0; x < patch_bgr.width(); ++x) {
            const std::uint8_t* p = brow + x * patch_bgr.channels();
            if (p[0] <= 115 && p[1] <= 115 && p[2] <= 120) {
                ++dark_cnt;
            }
            if (grow[x] >= 150) {
                ++bright_cnt;
            }
        }
    }
    const double dark_ratio = static_cast<double>(dark_cnt) / static_cast<double>(total);
    const double bright_ratio = static_cast<double>(bright_cnt) / static_cast<double>(total);
    if (out_dark_ratio != nullptr) {
        *out_dark_ratio = dark_ratio;
    }
    return dark_ratio >= kDarkPillMinRatio && bright_ratio >= kDarkPillBrightTextMinRatio;
}

bool CraftingVision::verify_gold_banner_patch(const ImageView& patch_bgr, double* out_yellow_ratio) {
    if (patch_bgr.empty() || patch_bgr.channels() < 3) {
        return false;
    }
    const Image gray = to_gray8(patch_bgr);
    if (patch_gray_std(gray.view()) < kDoneBannerMinStd) {
        return false;
    }
    const int total = patch_bgr.width() * patch_bgr.height();
    if (total <= 0) return false;

    int yellow_cnt = 0;
    for (int y = 0; y < patch_bgr.height(); ++y) {
        const std::uint8_t* brow = patch_bgr.row(y);
        for (int x = 0; x < patch_bgr.width(); ++x) {
            const std::uint8_t* p = brow + x * patch_bgr.channels();
            std::uint8_t h = 0, s = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, s, v);
            if (h >= 14 && h <= 34 && s >= 90 && v >= 170) {
                ++yellow_cnt;
            }
        }
    }
    const double yellow_ratio = static_cast<double>(yellow_cnt) / static_cast<double>(total);
    if (out_yellow_ratio != nullptr) {
        *out_yellow_ratio = yellow_ratio;
    }
    return yellow_ratio >= kDoneBannerYellowMinRatio;
}

bool CraftingVision::is_plus_button_enabled_patch(const ImageView& patch_bgr) {
    if (patch_bgr.empty() || patch_bgr.channels() < 3) {
        return false;
    }
    const Image gray = to_gray8(patch_bgr);
    const int total = patch_bgr.width() * patch_bgr.height();
    if (total <= 0) return false;

    int vdark_cnt = 0;
    int bright_cnt = 0;
    int grey_cnt = 0;
    for (int y = 0; y < patch_bgr.height(); ++y) {
        const std::uint8_t* brow = patch_bgr.row(y);
        const std::uint8_t* grow = gray.row(y);
        for (int x = 0; x < patch_bgr.width(); ++x) {
            const std::uint8_t* p = brow + x * patch_bgr.channels();
            const int b = p[0], g = p[1], r = p[2];
            if (b < 85 && g < 85 && r < 85) {
                ++vdark_cnt;
            }
            if (grow[x] >= 180) {
                ++bright_cnt;
            }
            if (r >= 100 && r <= 185 && std::abs(r - g) <= 20 && std::abs(r - b) <= 20) {
                ++grey_cnt;
            }
        }
    }
    const double inv = 1.0 / static_cast<double>(total);
    const double vdark_ratio = static_cast<double>(vdark_cnt) * inv;
    const double bright_ratio = static_cast<double>(bright_cnt) * inv;
    const double grey_ratio = static_cast<double>(grey_cnt) * inv;
    return vdark_ratio >= kPlusEnabledDarkMinRatio &&
           bright_ratio >= kPlusEnabledBrightMinRatio &&
           grey_ratio <= kPlusEnabledGreyMaxRatio;
}

std::optional<CraftingHit> CraftingVision::detect_confirm_button(const ImageView& frame_bgr,
                                                                 const CoordMapper& mapper) const {
    if (confirm_gray_.empty() || frame_bgr.empty() || frame_bgr.channels() < 3) {
        return std::nullopt;
    }
    const Rect roi = confirm_btn_roi(mapper).clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) return std::nullopt;

    const ImageView crop_bgr = frame_bgr.subview(roi);
    const Image crop_gray = to_gray8(crop_bgr);
    const double s = std::max(0.25, mapper.scale() * confirm_tpl_scale_);
    const Image tpl = scale_image_if_needed(confirm_gray_, s, s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
    if (tpl.width() > crop_gray.width() || tpl.height() > crop_gray.height()) {
        return std::nullopt;
    }

    const MatchResult mr = match_template_best(crop_gray.view(), tpl.view(), MatchMethod::CCoeffNormed);
    if (!mr.valid || mr.score < kConfirmCcThreshold) {
        return std::nullopt;
    }

    const Rect local_box{mr.location.x, mr.location.y, tpl.width(), tpl.height()};
    double dark_ratio = 0.0;
    if (!verify_dark_pill_patch(crop_bgr.subview(local_box), &dark_ratio)) {
        return std::nullopt;
    }

    const Rect abs_box{roi.x + local_box.x, roi.y + local_box.y, local_box.w, local_box.h};
    CraftingHit hit{};
    hit.kind = CraftingHitKind::Confirm;
    hit.box = abs_box;
    hit.click_point = abs_box.center();
    hit.primary_score = mr.score;
    hit.secondary_score = dark_ratio;
    return hit;
}

std::optional<CraftingHit> CraftingVision::detect_skip(const ImageView& frame_bgr,
                                                       const CoordMapper& mapper) const {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return std::nullopt;
    }
    const CookingDetector* det =
        (shared_cooking_ != nullptr && shared_cooking_->has_any_template()) ? shared_cooking_ : &own_cooking_;
    if (det == nullptr || !det->has_any_template()) {
        return std::nullopt;
    }
    const auto ch = det->detect_skip(frame_bgr, mapper);
    if (!ch.has_value()) {
        return std::nullopt;
    }
    CraftingHit hit{};
    hit.kind = CraftingHitKind::Skip;
    hit.box = ch->box;
    hit.click_point = ch->click_pt;
    hit.primary_score = ch->score;
    hit.secondary_score = ch->contrast;
    return hit;
}

std::optional<CraftingHit> CraftingVision::detect_complete(const ImageView& frame_bgr,
                                                           const CoordMapper& mapper) const {
    if (!complete_ready() || frame_bgr.empty() || frame_bgr.channels() < 3) {
        return std::nullopt;
    }
    const Rect t_roi = done_title_roi(mapper).clamped(frame_bgr.width(), frame_bgr.height());
    const Rect c_roi = continue_btn_roi(mapper).clamped(frame_bgr.width(), frame_bgr.height());
    if (t_roi.empty() || c_roi.empty()) return std::nullopt;

    // 1. 左上角金色「制作完成」横幅
    const ImageView title_bgr = frame_bgr.subview(t_roi);
    const Image title_gray = to_gray8(title_bgr);
    const double ts = std::max(0.25, mapper.scale() * done_title_tpl_scale_);
    const Image title_tpl = scale_image_if_needed(done_title_gray_, ts, ts < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
    if (title_tpl.width() > title_gray.width() || title_tpl.height() > title_gray.height()) {
        return std::nullopt;
    }
    const MatchResult t_mr = match_template_best(title_gray.view(), title_tpl.view(), MatchMethod::CCoeffNormed);
    if (!t_mr.valid || t_mr.score < kDoneTitleCcThreshold) {
        return std::nullopt;
    }
    const Rect t_local{t_mr.location.x, t_mr.location.y, title_tpl.width(), title_tpl.height()};
    if (!verify_gold_banner_patch(title_bgr.subview(t_local))) {
        return std::nullopt;
    }

    // 2. 右下深色「继续制作」胶囊按钮
    const ImageView cont_bgr = frame_bgr.subview(c_roi);
    const Image cont_gray = to_gray8(cont_bgr);
    const double cs = std::max(0.25, mapper.scale() * continue_tpl_scale_);
    const Image cont_tpl = scale_image_if_needed(continue_gray_, cs, cs < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
    if (cont_tpl.width() > cont_gray.width() || cont_tpl.height() > cont_gray.height()) {
        return std::nullopt;
    }
    const MatchResult c_mr = match_template_best(cont_gray.view(), cont_tpl.view(), MatchMethod::CCoeffNormed);
    if (!c_mr.valid || c_mr.score < kContinueCcThreshold) {
        return std::nullopt;
    }
    const Rect c_local{c_mr.location.x, c_mr.location.y, cont_tpl.width(), cont_tpl.height()};
    if (!verify_dark_pill_patch(cont_bgr.subview(c_local))) {
        return std::nullopt;
    }

    const Rect abs_cont{c_roi.x + c_local.x, c_roi.y + c_local.y, c_local.w, c_local.h};
    CraftingHit hit{};
    hit.kind = CraftingHitKind::Complete;
    hit.box = abs_cont;
    hit.click_point = abs_cont.center();
    hit.accept_point = accept_button_point(mapper);
    hit.primary_score = t_mr.score;
    hit.secondary_score = c_mr.score;
    return hit;
}

std::optional<CraftingHit> CraftingVision::detect_done_accept_only(const ImageView& frame_bgr,
                                                                   const CoordMapper& mapper) const {
    if (!done_title_ready() || frame_bgr.empty() || frame_bgr.channels() < 3) {
        return std::nullopt;
    }
    const Rect t_roi = done_title_roi(mapper).clamped(frame_bgr.width(), frame_bgr.height());
    const Rect a_roi = accept_btn_roi(mapper).clamped(frame_bgr.width(), frame_bgr.height());
    if (t_roi.empty() || a_roi.empty()) return std::nullopt;

    const ImageView title_bgr = frame_bgr.subview(t_roi);
    const Image title_gray = to_gray8(title_bgr);
    const double ts = std::max(0.25, mapper.scale() * done_title_tpl_scale_);
    const Image title_tpl = scale_image_if_needed(done_title_gray_, ts, ts < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
    if (title_tpl.width() > title_gray.width() || title_tpl.height() > title_gray.height()) {
        return std::nullopt;
    }
    const MatchResult t_mr = match_template_best(title_gray.view(), title_tpl.view(), MatchMethod::CCoeffNormed);
    if (!t_mr.valid || t_mr.score < kDoneTitleCcThreshold) {
        return std::nullopt;
    }
    const Rect t_local{t_mr.location.x, t_mr.location.y, title_tpl.width(), title_tpl.height()};
    if (!verify_gold_banner_patch(title_bgr.subview(t_local))) {
        return std::nullopt;
    }

    double accept_dark = 0.0;
    if (!verify_dark_pill_patch(frame_bgr.subview(a_roi), &accept_dark)) {
        return std::nullopt;
    }

    CraftingHit hit{};
    hit.kind = CraftingHitKind::DoneAcceptOnly;
    hit.box = a_roi;
    hit.click_point = accept_button_point(mapper);
    hit.accept_point = hit.click_point;
    hit.primary_score = t_mr.score;
    hit.secondary_score = accept_dark;
    return hit;
}

std::optional<Point> CraftingVision::detect_quantity_plus_enabled(const ImageView& frame_bgr,
                                                                  const CoordMapper& mapper,
                                                                  const CraftingHit* confirm_hit) const {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return std::nullopt;
    }
    Rect roi = quantity_plus_roi(mapper);
    if (confirm_hit != nullptr && !confirm_hit->box.empty()) {
        // 优先锚定在已检出「确认制作」按钮正上方（720P 相对中心 dx=+111, dy=-74），抵抗窄屏微偏。
        const double s = std::max(0.25, mapper.scale());
        const int cx = confirm_hit->box.center().x + static_cast<int>(std::lround(111.0 * s));
        const int cy = confirm_hit->box.center().y - static_cast<int>(std::lround(74.0 * s));
        const int w = std::max(16, static_cast<int>(std::lround(44.0 * s)));
        const int h = std::max(16, static_cast<int>(std::lround(43.0 * s)));
        const Rect rel{cx - w / 2, cy - h / 2, w, h};
        const Rect clamped_rel = rel.clamped(frame_bgr.width(), frame_bgr.height());
        if (!clamped_rel.empty() && is_plus_button_enabled_patch(frame_bgr.subview(clamped_rel))) {
            return clamped_rel.center();
        }
    }

    const Rect clamped = roi.clamped(frame_bgr.width(), frame_bgr.height());
    if (clamped.empty()) {
        return std::nullopt;
    }
    if (is_plus_button_enabled_patch(frame_bgr.subview(clamped))) {
        return clamped.center();
    }
    return std::nullopt;
}

// ============================================================================
// CraftingSkipController
// ============================================================================

CraftingSkipController::CraftingSkipController(const CraftingVision& vision)
    : CraftingSkipController(vision, Options{}) {}

CraftingSkipController::CraftingSkipController(const CraftingVision& vision, Options opts)
    : vision_(vision), opts_(opts) {}

void CraftingSkipController::arm_from_craft_menu(double now_s) {
    craft_menu_armed_until_s_ = now_s + opts_.craft_menu_arm_window_s;
}

bool CraftingSkipController::is_menu_armed(double now_s) const {
    return (!opts_.require_menu_gate) || (now_s <= craft_menu_armed_until_s_);
}

void CraftingSkipController::disarm_sequence() {
    phase_ = CraftingPhase::Idle;
    armed_until_s_ = 0.0;
    complete_miss_ = 0;
    continue_presses_ = 0;
}

void CraftingSkipController::reset() {
    disarm_sequence();
    craft_menu_armed_until_s_ = 0.0;
}

CraftingStepDecision CraftingSkipController::step(const ImageView& frame_bgr,
                                                  const CoordMapper& mapper,
                                                  double now_s,
                                                  bool hud_idle,
                                                  bool dialogue_active) {
    auto phase_name = [this]() -> std::string {
        switch (phase_) {
        case CraftingPhase::Idle: return "idle";
        case CraftingPhase::PostSkip: return "post_skip";
        case CraftingPhase::CompleteClosing: return "complete_closing";
        }
        return "idle";
    };

    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return {CraftingActionKind::None, phase_name(), {}, 0.0, 0.0, 0.0};
    }

    if (dialogue_active) {
        if (phase_ != CraftingPhase::Idle && now_s > armed_until_s_) {
            disarm_sequence();
        }
        return {CraftingActionKind::None, phase_name(), {}, 0.0, 0.0, 0.0};
    }

    if (hud_idle) {
        const bool was_active = (phase_ != CraftingPhase::Idle);
        reset();
        return {CraftingActionKind::None, was_active ? "done" : "idle", {}, 0.0, 0.0, 0.0};
    }

    if (craft_menu_armed_until_s_ > 0.0 && now_s > craft_menu_armed_until_s_) {
        craft_menu_armed_until_s_ = 0.0;
    }

    // 检测到「确认制作」详情页即武装菜单门禁，并干净收尾上一轮制作序列。
    if (const auto confirm_hit = vision_.detect_confirm_button(frame_bgr, mapper); confirm_hit.has_value()) {
        const bool was_active = (phase_ != CraftingPhase::Idle);
        disarm_sequence();
        arm_from_craft_menu(now_s);
        return {
            CraftingActionKind::None,
            was_active ? "done" : "craft_menu",
            confirm_hit->click_point,
            0.0,
            confirm_hit->primary_score,
            confirm_hit->secondary_score,
        };
    }

    if (phase_ != CraftingPhase::Idle && now_s > armed_until_s_) {
        disarm_sequence();
        return {CraftingActionKind::None, "done", {}, 0.0, 0.0, 0.0};
    }

    // Stage 1：移动端点击右上角「跳过 ⏭」图标，严格受详情页门禁约束。
    if (opts_.skip_animation &&
        (phase_ == CraftingPhase::PostSkip || (phase_ == CraftingPhase::Idle && is_menu_armed(now_s)))) {
        if (const auto skip_hit = vision_.detect_skip(frame_bgr, mapper); skip_hit.has_value()) {
            return {
                CraftingActionKind::ClickSkip,
                "skip",
                skip_hit->click_point,
                opts_.skip_cooldown_s,
                skip_hit->primary_score,
                skip_hit->secondary_score,
            };
        }
    }

    // Stage 2：「制作完成」+「继续制作」/「收下」
    if (opts_.auto_continue && (phase_ != CraftingPhase::Idle || is_menu_armed(now_s))) {
        if (const auto comp_hit = vision_.detect_complete(frame_bgr, mapper); comp_hit.has_value()) {
            if (phase_ == CraftingPhase::CompleteClosing && continue_presses_ >= opts_.max_continue_presses) {
                reset();
                return {CraftingActionKind::None, "done", {}, 0.0, 0.0, 0.0};
            }
            if (opts_.prefer_accept) {
                return {
                    CraftingActionKind::ClickAccept,
                    "accept",
                    comp_hit->accept_point,
                    opts_.continue_cooldown_s,
                    comp_hit->primary_score,
                    comp_hit->secondary_score,
                };
            }
            return {
                CraftingActionKind::ClickContinue,
                "continue",
                comp_hit->click_point,
                opts_.continue_cooldown_s,
                comp_hit->primary_score,
                comp_hit->secondary_score,
            };
        }

        if (const auto acc_hit = vision_.detect_done_accept_only(frame_bgr, mapper); acc_hit.has_value()) {
            if (phase_ == CraftingPhase::CompleteClosing && continue_presses_ >= opts_.max_continue_presses) {
                reset();
                return {CraftingActionKind::None, "done", {}, 0.0, 0.0, 0.0};
            }
            return {
                CraftingActionKind::ClickAccept,
                "accept",
                acc_hit->click_point,
                opts_.continue_cooldown_s,
                acc_hit->primary_score,
                acc_hit->secondary_score,
            };
        }
    }

    if (phase_ == CraftingPhase::CompleteClosing) {
        ++complete_miss_;
        if (complete_miss_ >= 2) {
            // 已回到工作台列表页：连同菜单门禁一并清零，防止退出工作台后残留武装窗。
            reset();
            return {CraftingActionKind::None, "done", {}, 0.0, 0.0, 0.0};
        }
        return {CraftingActionKind::None, "complete_closing", {}, 0.0, 0.0, 0.0};
    }

    return {CraftingActionKind::None, phase_name(), {}, 0.0, 0.0, 0.0};
}

void CraftingSkipController::on_acted(const CraftingStepDecision& decision, double now_s) {
    if (decision.action == CraftingActionKind::ClickSkip) {
        phase_ = CraftingPhase::PostSkip;
        armed_until_s_ = now_s + opts_.post_skip_window_s;
        complete_miss_ = 0;
        continue_presses_ = 0;
    } else if (decision.action == CraftingActionKind::ClickContinue ||
               decision.action == CraftingActionKind::ClickAccept) {
        if (phase_ != CraftingPhase::CompleteClosing) {
            phase_ = CraftingPhase::CompleteClosing;
            armed_until_s_ = now_s + opts_.complete_close_window_s;
            continue_presses_ = 1;
        } else {
            ++continue_presses_;
        }
        complete_miss_ = 0;
    }
}

} // namespace petit
