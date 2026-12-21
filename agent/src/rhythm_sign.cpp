#include "petit/rhythm_sign.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>

#include "petit/png_loader.hpp"

namespace petit {

namespace {

struct SignTemplateSpec {
    const char* rel_path;
    std::vector<int> widths;
};

const std::vector<SignTemplateSpec>& default_sign_specs() {
    static const std::vector<SignTemplateSpec> kSpecs = {
        {"rhythm/signup_sign.png", {12, 15, 19, 24, 30, 38, 48, 60, 76, 96, 120}},
        {"rhythm/signup_sign_stage.png", {12, 15, 19, 24, 30, 33, 38, 48, 60, 76, 96, 120}},
        {"rhythm/signup_sign_plaza.png", {12, 15, 19, 24, 30, 38, 40, 48, 60, 76, 96, 120}},
        {"rhythm/signup_sign_plaza_angle.png", {45, 50, 55}},
        {"rhythm/signup_sign_stage_face.png", {12, 15, 19, 24, 30, 38, 48, 60, 76, 96, 120}},
        {"rhythm/signup_sign_stage_board.png", {12, 15, 19, 24, 30, 38, 48, 60, 76, 96, 120}},
        {"rhythm/signup_sign_side.png", {23, 24, 30, 31, 33}},
    };
    return kSpecs;
}

std::string fmt_fixed3(double v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.3f", v);
    return std::string(buf);
}

} // namespace

bool RhythmSignSearch::load_from_resolver(const ResourceResolver& resolver) {
    templates_.clear();
    for (const auto& spec : default_sign_specs()) {
        auto path = resolver.resolve_image(spec.rel_path);
        if (!path.has_value()) {
            continue;
        }
        auto loaded = load_png_file(*path);
        if (!loaded.ok() || loaded.value.empty()) {
            continue;
        }
        Image bgr = loaded.value.channels() == 3 ? std::move(loaded.value) : to_bgr24(loaded.value.view());
        if (bgr.empty() || bgr.width() <= 0 || bgr.height() <= 0) {
            continue;
        }
        for (int width : spec.widths) {
            if (width < 4 || width >= kSearchWidth) continue;
            const int height = std::max(4, static_cast<int>(std::lround(
                static_cast<double>(width) * static_cast<double>(bgr.height()) / static_cast<double>(bgr.width()))));
            if (height >= kSearchHeight) continue;
            Image scaled = resize(bgr.view(), width, height, InterpMode::Area);
            if (!scaled.empty()) {
                templates_.push_back(std::move(scaled));
            }
        }
    }
    reset();
    return !templates_.empty();
}

void RhythmSignSearch::add_template(Image templ) {
    if (!templ.empty()) {
        templates_.push_back(std::move(templ));
    }
}

void RhythmSignSearch::clear_templates() {
    templates_.clear();
}

void RhythmSignSearch::reset() {
    patches_.clear();
    expected_x_ = static_cast<double>(kSearchWidth) * 0.5;
    last_turn_ = 0;
    before_turn_.reset();
    recovery_.clear();
}

std::optional<RhythmSignSearch::SignMatch> RhythmSignSearch::match_best(
    const ImageView& scene,
    const std::vector<Image>& templates) {
    if (scene.empty() || templates.empty()) {
        return std::nullopt;
    }
    std::optional<SignMatch> best;
    for (const auto& templ : templates) {
        if (templ.empty() || templ.width() > scene.width() || templ.height() > scene.height()) {
            continue;
        }
        const auto m = match_template_best(scene, templ.view(), MatchMethod::CCoeffNormed);
        if (m.valid && m.score > kMatchThreshold && (!best.has_value() || m.score > best->score)) {
            best = SignMatch{m.location.x, m.location.y, templ.width(), templ.height(), m.score};
        }
    }
    return best;
}

Image RhythmSignSearch::extract_background(const ImageView& scene) {
    // 排除顶部 HUD（y < 55）与脚底前景（y >= 260），仅保留中段背景带用于转向位移确认。
    const Rect roi{0, 55, scene.width(), std::min(205, std::max(0, scene.height() - 55))};
    return to_gray8(scene.subview(roi));
}

bool RhythmSignSearch::confirm_turn_shift(const ImageView& prev_bg,
                                          const ImageView& curr_bg,
                                          double expected_shift_x) {
    if (prev_bg.empty() || curr_bg.empty() ||
        prev_bg.width() != curr_bg.width() || prev_bg.height() != curr_bg.height()) {
        return false;
    }
    // 降采样到 1/2 尺寸后，在预期水平位移 ±30px（半分辨率 ±15px）、垂直 ±24px（±12px）窗口内做中央模板 ZNCC 校验。
    const int sw = prev_bg.width() / 2;
    const int sh = prev_bg.height() / 2;
    if (sw < 64 || sh < 48) {
        return false;
    }
    const Image p_small = resize(prev_bg, sw, sh, InterpMode::Area);
    const Image c_small = resize(curr_bg, sw, sh, InterpMode::Area);

    const int margin_x = std::min(sw / 4, static_cast<int>(std::ceil(std::abs(expected_shift_x) * 0.5)) + 20);
    const int margin_y = 16;
    if (sw - 2 * margin_x < 24 || sh - 2 * margin_y < 24) {
        return false;
    }
    const Rect tpl_roi{margin_x, margin_y, sw - 2 * margin_x, sh - 2 * margin_y};
    const ImageView tpl = p_small.view().subview(tpl_roi);
    const auto m = match_template_best(c_small.view(), tpl, MatchMethod::CCoeffNormed);
    if (!m.valid || m.score < 0.25) {
        return false;
    }
    const double dx = static_cast<double>(m.location.x - margin_x) * 2.0;
    const double dy = static_cast<double>(m.location.y - margin_y) * 2.0;
    return std::abs(dy) < 25.0 && std::abs(dx - expected_shift_x) < 30.0;
}

std::optional<double> RhythmSignSearch::track(const ImageView& scene) {
    if (patches_.empty()) {
        return std::nullopt;
    }
    const int left = std::max(0, static_cast<int>(std::lround(expected_x_)) - 160);
    const int right = std::min(kSearchWidth, static_cast<int>(std::lround(expected_x_)) + 160);
    if (right <= left) {
        return std::nullopt;
    }
    const Rect strip{left, 0, right - left, scene.height()};
    const auto hit = match_best(scene.subview(strip), patches_);
    if (!hit.has_value()) {
        return std::nullopt;
    }
    // 裁切子 patch 与原始 patch 共享左上角，因此中心 X 按完整主 patch 宽度换算。
    return static_cast<double>(left + hit->x) + static_cast<double>(patches_[0].width()) * 0.5;
}

void RhythmSignSearch::remember(const ImageView& scene, const SignMatch& hit) {
    patches_.clear();
    const Rect full_roi{hit.x, hit.y, hit.width, hit.height};
    Image patch = Image::from_view(scene.subview(full_roi));
    if (patch.empty()) {
        return;
    }
    const int w = patch.width();
    const int h = patch.height();
    patches_.push_back(patch);
    if (std::min(w, h) >= 24) {
        // 下半部分常被角色帽子或头顶昵称遮挡，补充左上 2/3 与上半 1/2 子块。
        patches_.push_back(patch.crop(Rect{0, 0, (2 * w) / 3, (2 * h) / 3}));
        patches_.push_back(patch.crop(Rect{0, 0, w, h / 2}));
    }
}

SignMove RhythmSignSearch::recover_or_scan(const ImageView& scene) {
    if (before_turn_.has_value()) {
        const Image prev = std::move(*before_turn_);
        before_turn_.reset();
        const Image curr = extract_background(scene);
        const double expected_shift = -static_cast<double>(last_turn_) * static_cast<double>(kSearchWidth) / 1200.0;
        if (confirm_turn_shift(prev.view(), curr.view(), expected_shift)) {
            return SignMove{"转向已确认，短步寻找展牌", 0, 0.25};
        }
    }
    if (!patches_.empty() && recovery_.empty()) {
        const int back = (last_turn_ >= 0) ? -100 : 100;
        recovery_ = {back, -2 * back, back};
    }
    if (!recovery_.empty()) {
        const int dx = recovery_.front();
        recovery_.erase(recovery_.begin());
        expected_x_ -= static_cast<double>(dx) * static_cast<double>(kSearchWidth) / 1200.0;
        if (recovery_.empty()) {
            patches_.clear();
        }
        return SignMove{"在展牌附近回扫", dx, 0.0};
    }
    return SignMove{"水平搜索展牌", 360, 0.0};
}

SignMove RhythmSignSearch::next_move(const ImageView& frame) {
    if (frame.empty()) {
        return SignMove{"水平搜索展牌", 360, 0.0};
    }
    Image bgr = frame.channels() == 3 ? Image::from_view(frame) : to_bgr24(frame);
    Image scene = (bgr.width() == kSearchWidth && bgr.height() == kSearchHeight)
                      ? std::move(bgr)
                      : resize(bgr.view(), kSearchWidth, kSearchHeight, InterpMode::Area);

    std::optional<double> center = track(scene.view());
    std::string source = "跟踪展牌";
    if (!center.has_value()) {
        const auto hit = match_best(scene.view(), templates_);
        if (!hit.has_value()) {
            return recover_or_scan(scene.view());
        }
        remember(scene.view(), *hit);
        center = hit->center();
        source = "识别展牌 匹配度=" + fmt_fixed3(hit->score);
    }

    const double offset = (*center) / static_cast<double>(kSearchWidth) - 0.5;
    const bool recovered = !recovery_.empty() && std::abs(offset * 1200.0 - static_cast<double>(last_turn_)) <= 20.0;
    recovery_.clear();
    const std::string reason = source + " 偏移=" + fmt_fixed3(offset);
    const bool centered = std::abs(offset) <= 0.05;
    if (centered || (recovered && std::abs(offset) <= 0.10)) {
        expected_x_ = *center;
        before_turn_.reset();
        last_turn_ = 0;
        if (centered) {
            return SignMove{reason, 0, 1.0};
        }
        return SignMove{reason + " 回扫后短步靠近", 0, 0.25};
    }

    last_turn_ = static_cast<int>(std::lround(std::clamp(offset * 1200.0, -300.0, 300.0)));
    expected_x_ = (*center) - static_cast<double>(last_turn_) * static_cast<double>(kSearchWidth) / 1200.0;
    if (std::abs(expected_x_ - static_cast<double>(kSearchWidth) * 0.5) <= 32.0) {
        before_turn_ = extract_background(scene.view());
    } else {
        before_turn_.reset();
    }
    return SignMove{reason, last_turn_, 0.0};
}

} // namespace petit
