#include "petit/exploration_vision.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "petit/png_loader.hpp"

namespace petit {

namespace {

std::size_t utf8_char_count(std::string_view s) {
    std::size_t cnt = 0;
    for (unsigned char c : s) { if ((c & 0xC0u) != 0x80u) ++cnt; }
    return cnt;
}

bool contains_sv(std::string_view hay, std::string_view needle) {
    return !needle.empty() && hay.find(needle) != std::string_view::npos;
}

std::string trim_ws(std::string_view s) {
    std::size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return std::string(s.substr(a, b - a));
}

Image scale_image_if_needed(const Image& src, double ui_scale, InterpMode mode) {
    if (src.empty() || std::abs(ui_scale - 1.0) < 0.02) return src;
    const int w = std::max(2, static_cast<int>(std::lround(src.width() * ui_scale)));
    const int h = std::max(2, static_cast<int>(std::lround(src.height() * ui_scale)));
    return resize(src.view(), w, h, mode);
}

} // namespace

// ---- 5. ClaimVision ----

Result<bool> ClaimVision::load_from_resolver(const ResourceResolver& resolver) {
    int loaded = 0;
    if (auto p = resolver.resolve_image("ui/gift_badge.png"); p) {
        if (auto img = load_png_file(*p); img.ok()) {
            set_gift_badge(img.value);
            gift_badge_scale_ = resolver.resolve_image_scale_factor("ui/gift_badge.png");
            ++loaded;
        }
    }
    if (auto p = resolver.resolve_image("ui/close_x.png"); p) {
        if (auto img = load_png_file(*p); img.ok()) {
            set_close_x(img.value);
            close_x_scale_ = resolver.resolve_image_scale_factor("ui/close_x.png");
            ++loaded;
        }
    }
    if (auto p = resolver.resolve_image("ui/phone_mail.png"); p) {
        if (auto img = load_png_file(*p); img.ok()) {
            set_phone_mail(img.value);
            phone_mail_scale_ = resolver.resolve_image_scale_factor("ui/phone_mail.png");
            ++loaded;
        }
    }
    if (auto p = resolver.resolve_image("ui/phone_settings.png"); p) {
        if (auto img = load_png_file(*p); img.ok()) {
            set_phone_settings(img.value);
            phone_settings_scale_ = resolver.resolve_image_scale_factor("ui/phone_settings.png");
            ++loaded;
        }
    }
    if (auto p = resolver.resolve_image("ui/settings_account.png"); p) {
        if (auto img = load_png_file(*p); img.ok()) {
            set_settings_account(img.value);
            settings_account_scale_ = resolver.resolve_image_scale_factor("ui/settings_account.png");
            ++loaded;
        }
    }
    if (loaded == 0) return Result<bool>::failure("未加载到 UI 领奖模板");
    return Result<bool>::success(true);
}

void ClaimVision::set_gift_badge(const Image& img) { gift_badge_gray_ = img.empty() ? Image{} : to_gray8(img.view()); gift_badge_scale_ = 1.0; }
void ClaimVision::set_close_x(const Image& img) { close_x_gray_ = img.empty() ? Image{} : to_gray8(img.view()); close_x_scale_ = 1.0; }
void ClaimVision::set_phone_mail(const Image& img) { phone_mail_gray_ = img.empty() ? Image{} : to_gray8(img.view()); phone_mail_scale_ = 1.0; }
void ClaimVision::set_phone_settings(const Image& img) { phone_settings_gray_ = img.empty() ? Image{} : to_gray8(img.view()); phone_settings_scale_ = 1.0; }
void ClaimVision::set_settings_account(const Image& img) { settings_account_gray_ = img.empty() ? Image{} : to_gray8(img.view()); settings_account_scale_ = 1.0; }

bool ClaimVision::has_red_dot(const ImageView& frame_bgr, const Rect& pill_box, double ui_scale) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || pill_box.empty()) return false;
    const double s = std::max(0.25, ui_scale);
    const Rect r = Rect{
        std::max(0, pill_box.x - static_cast<int>(std::lround(25.0 * s))),
        std::max(0, pill_box.y - static_cast<int>(std::lround(22.0 * s))),
        std::min(static_cast<int>(std::lround(250.0 * s)), pill_box.w + static_cast<int>(std::lround(75.0 * s))),
        std::min(static_cast<int>(std::lround(70.0 * s)), pill_box.h + static_cast<int>(std::lround(36.0 * s))),
    }.clamped(frame_bgr.width(), frame_bgr.height());
    int cnt = 0;
    for (int y = r.y; y < r.bottom(); ++y) {
        for (int x = r.x; x < r.right(); ++x) {
            const std::uint8_t* p = frame_bgr.ptr(x, y);
            std::uint8_t h = 0, sat = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, v);
            if ((h <= 15 || h >= 165) && sat >= 145 && v >= 165) ++cnt;
        }
    }
    const int min_px = std::max(8, static_cast<int>(std::lround(kRedDotMinPixels720 * s * s)));
    return cnt >= min_px;
}

bool ClaimVision::is_seven_day_card_claimed(const ImageView& frame_bgr, const Point& card_center, double ui_scale) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const double s = std::max(0.25, ui_scale);
    const Rect r = Rect{
        card_center.x - static_cast<int>(std::lround(35.0 * s)),
        card_center.y - static_cast<int>(std::lround(42.0 * s)),
        std::max(1, static_cast<int>(std::lround(70.0 * s))),
        std::max(1, static_cast<int>(std::lround(30.0 * s))),
    }.clamped(frame_bgr.width(), frame_bgr.height());
    if (r.empty()) return false;
    int hit = 0;
    for (int y = r.y; y < r.bottom(); ++y) {
        for (int x = r.x; x < r.right(); ++x) {
            const std::uint8_t* p = frame_bgr.ptr(x, y);
            std::uint8_t h = 0, sat = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, v);
            if (sat >= 65 && v <= 205) ++hit;
        }
    }
    return static_cast<double>(hit) / r.area() >= kSevenDayClaimedRatio;
}

bool ClaimVision::has_orange_jump_arrow(const ImageView& frame_bgr, const Rect& roi, double ui_scale) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || roi.empty()) return false;
    const Rect r = roi.clamped(frame_bgr.width(), frame_bgr.height());
    int cnt = 0;
    for (int y = r.y; y < r.bottom(); ++y) {
        for (int x = r.x; x < r.right(); ++x) {
            const std::uint8_t* p = frame_bgr.ptr(x, y);
            std::uint8_t h = 0, sat = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, v);
            if (h >= 3 && h <= 16 && sat >= 150 && v >= 180) ++cnt;
        }
    }
    const double s = std::max(0.25, ui_scale);
    return cnt >= std::max(24, static_cast<int>(std::lround(kOrangeArrowMinPixels720 * s * s)));
}

std::vector<Rect> ClaimVision::find_footprints_yellow_cards(const ImageView& frame_bgr,
                                                            const Rect& cards_roi,
                                                            double ui_scale) {
    std::vector<Rect> out;
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || cards_roi.empty()) return out;
    const Rect r = cards_roi.clamped(frame_bgr.width(), frame_bgr.height());
    if (r.w < 32 || r.h < 32) return out;
    const double s = std::max(0.25, ui_scale);
    constexpr int kStep = 4;
    const int sw = std::max(4, r.w / kStep);
    const int sh = std::max(4, r.h / kStep);
    Image ymask(sw, sh, 1, 0);
    const int ch = frame_bgr.channels();
    int nz = 0;
    for (int y = 0; y < sh; ++y) {
        const int fy = r.y + y * kStep;
        const std::uint8_t* row = frame_bgr.ptr(0, fy);
        std::uint8_t* mrow = ymask.row(y);
        for (int x = 0; x < sw; ++x) {
            const int fx = r.x + x * kStep;
            const std::uint8_t* p = row + static_cast<std::size_t>(fx) * static_cast<std::size_t>(ch);
            std::uint8_t h = 0, sat = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, v);
            // 实机 17 帧校准确认：已达成可领奖成就整卡呈亮金黄色 (H 20..29, S 115..175, V >= 225)，
            // 有效面积约 55,000px (316x256)，普通奶黄卡与每日界面均为 0 误检。
            if (h >= 20 && h <= 29 && sat >= 115 && sat <= 175 && v >= 225) {
                mrow[x] = 255;
                ++nz;
            }
        }
    }
    const int min_area_sub = std::max(250, static_cast<int>(std::lround((10000.0 * s * s) / (kStep * kStep))));
    if (nz < min_area_sub) return out;
    const int min_w_sub = std::max(18, static_cast<int>(std::lround((120.0 * s) / kStep)));
    const int min_h_sub = std::max(14, static_cast<int>(std::lround((80.0 * s) / kStep)));

    for (const auto& st : connected_components(ymask.view())) {
        if (st.area < min_area_sub || st.w < min_w_sub || st.h < min_h_sub) continue;
        const Rect box = Rect{
            r.x + st.x * kStep,
            r.y + st.y * kStep,
            st.w * kStep,
            st.h * kStep,
        }.clamped(frame_bgr.width(), frame_bgr.height());
        if (!box.empty()) out.push_back(box);
    }
    const int row_tol = std::max(20, static_cast<int>(std::lround(40.0 * s)));
    // 严格弱序：按量化行桶 (y / row_tol) -> x -> y 排序，杜绝 std::sort 非传递比较 UB。
    std::sort(out.begin(), out.end(), [row_tol](const Rect& a, const Rect& b) {
        const int ra = a.y / row_tol;
        const int rb = b.y / row_tol;
        if (ra != rb) return ra < rb;
        if (a.x != b.x) return a.x < b.x;
        return a.y < b.y;
    });
    return out;
}

bool ClaimVision::has_redeem_inline_error_red(const ImageView& frame_bgr, const Rect& roi, double ui_scale) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || roi.empty()) return false;
    const Rect r = roi.clamped(frame_bgr.width(), frame_bgr.height());
    int cnt = 0;
    for (int y = r.y; y < r.bottom(); ++y) {
        for (int x = r.x; x < r.right(); ++x) {
            const std::uint8_t* p = frame_bgr.ptr(x, y);
            std::uint8_t h = 0, sat = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, v);
            if ((h <= 15 || h >= 165) && sat >= 100 && v >= 140) ++cnt;
        }
    }
    const double s = std::max(0.25, ui_scale);
    return cnt >= std::max(40, static_cast<int>(std::lround(kRedeemInlineErrMinPixels720 * s * s)));
}

std::vector<BadgeHit> ClaimVision::find_gift_badges(const ImageView& frame_bgr,
                                                    const Rect& roi,
                                                    double ui_scale,
                                                    double threshold) const {
    std::vector<BadgeHit> out;
    if (gift_badge_gray_.empty() || frame_bgr.empty() || frame_bgr.channels() < 3 || roi.empty()) return out;
    const Rect r = roi.clamped(frame_bgr.width(), frame_bgr.height());
    if (r.w < 10 || r.h < 10) return out;
    const double s = std::max(0.25, ui_scale);

    // 同步电脑端 MaaPetit v0.2.5 (#169)：
    // 1) HSV 预筛覆盖纯红~红橙角标 (H<=22 || H>=168)，不再因 h>=2 漏掉偏红礼物标；
    // 2) 用内切圆掩膜屏蔽模板四角背景像素，彻底解决「每日」浅黄气泡/亮青天幕背景与深色侧栏背景反差导致的 CCoeffNormed 暴跌。
    const int hw = std::max(4, r.w / 2);
    const int hh = std::max(4, r.h / 2);
    Image omask(hw, hh, 1, 0);
    int nz = 0;
    for (int y = 0; y < hh; ++y) {
        for (int x = 0; x < hw; ++x) {
            const std::uint8_t* p = frame_bgr.ptr(r.x + x * 2, r.y + y * 2);
            std::uint8_t h = 0, sat = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, v);
            if ((h <= 22 || h >= 168) && sat >= 100 && v >= 145) {
                omask.row(y)[x] = 255;
                ++nz;
            }
        }
    }
    if (nz < std::max(3, static_cast<int>(std::lround(10.0 * s * s)))) return out;

    auto make_badge_circle_mask = [](int w, int h) -> Image {
        Image m(w, h, 1, 0);
        const double cx = (w - 1) * 0.5;
        const double cy = (h - 1) * 0.5;
        const double rad = std::max(2.0, std::min(w, h) * 0.43);
        const double r2 = rad * rad;
        for (int y = 0; y < h; ++y) {
            std::uint8_t* mr = m.row(y);
            for (int x = 0; x < w; ++x) {
                const double dx = x - cx;
                const double dy = y - cy;
                if (dx * dx + dy * dy <= r2) mr[x] = 255;
            }
        }
        return m;
    };

    const double tpl_s = s * gift_badge_scale_;
    const Image tpl_base = scale_image_if_needed(
        gift_badge_gray_, tpl_s, tpl_s > 1.0 ? InterpMode::Bilinear : InterpMode::Area);
    const Image mask_base = make_badge_circle_mask(tpl_base.width(), tpl_base.height());
    static constexpr std::array<double, 6> kBadgeFallbackMults = {1.15, 1.22, 1.08, 0.90, 0.82, 1.30};
    std::vector<std::pair<Image, Image>> fallback_tpls;
    const int pad = std::max(tpl_base.width(), tpl_base.height()) + static_cast<int>(std::lround(14.0 * s));
    const double dedup_dist = 16.0 * s;

    for (const auto& st : connected_components(omask.view())) {
        if (st.area < 3) continue;
        const Rect sub = Rect{r.x + st.x * 2 - pad, r.y + st.y * 2 - pad,
                              st.w * 2 + pad * 2, st.h * 2 + pad * 2}
                             .clamped(frame_bgr.width(), frame_bgr.height());
        if (tpl_base.width() > sub.w || tpl_base.height() > sub.h) continue;
        const Image sg = to_gray8(frame_bgr.subview(sub));
        MatchResult best = match_template_best(sg.view(), tpl_base.view(), MatchMethod::CCoeffNormed, mask_base.view());
        int best_w = tpl_base.width();
        int best_h = tpl_base.height();
        if (!best.valid || best.score < threshold) {
            if (fallback_tpls.empty()) {
                fallback_tpls.reserve(kBadgeFallbackMults.size());
                for (double m : kBadgeFallbackMults) {
                    const double eff = tpl_s * m;
                    Image ft = scale_image_if_needed(
                        gift_badge_gray_, eff, eff > 1.0 ? InterpMode::Bilinear : InterpMode::Area);
                    Image fm = make_badge_circle_mask(ft.width(), ft.height());
                    fallback_tpls.emplace_back(std::move(ft), std::move(fm));
                }
            }
            for (const auto& [ft, fm] : fallback_tpls) {
                if (ft.width() > sub.w || ft.height() > sub.h) continue;
                const MatchResult mr = match_template_best(sg.view(), ft.view(), MatchMethod::CCoeffNormed, fm.view());
                if (mr.valid && (!best.valid || mr.score > best.score)) {
                    best = mr;
                    best_w = ft.width();
                    best_h = ft.height();
                }
            }
        }
        if (!best.valid || best.score < threshold) continue;
        const Rect box = Rect{sub.x + best.location.x, sub.y + best.location.y, best_w, best_h}
                             .clamped(frame_bgr.width(), frame_bgr.height());
        // 二次盒内红橙底 + 白色礼盒丝带双色核验：同时放行红橙/正红礼盒标并拦截纯黄星粒与纯红花朵。
        const int ch = frame_bgr.channels();
        int box_red_orange = 0;
        int box_white_ribbon = 0;
        for (int by = box.y; by < box.bottom(); ++by) {
            const std::uint8_t* brow = frame_bgr.ptr(0, by);
            for (int bx = box.x; bx < box.right(); ++bx) {
                const std::uint8_t* bp = brow + static_cast<std::size_t>(bx) * static_cast<std::size_t>(ch);
                const int b = bp[0];
                const int g = bp[1];
                const int rv = bp[2];
                if (rv >= 175 && g >= 42 && g <= 190 && b <= 115 && (rv - b) >= 80) {
                    ++box_red_orange;
                } else if (rv >= 205 && g >= 200 && b >= 190 && (std::max({rv, g, b}) - std::min({rv, g, b})) <= 48) {
                    ++box_white_ribbon;
                }
            }
        }
        if (box.area() <= 0 ||
            static_cast<double>(box_red_orange) / static_cast<double>(box.area()) < 0.15 ||
            box_white_ribbon < 3) {
            continue;
        }
        const Point ctr = box.center();
        bool dup = false;
        for (auto& ex : out) {
            if (std::hypot(ex.center.x - ctr.x, ex.center.y - ctr.y) <= dedup_dist) {
                if (best.score > ex.score) ex = BadgeHit{ctr, box, best.score};
                dup = true;
                break;
            }
        }
        if (!dup) out.push_back({ctr, box, best.score});
    }
    std::sort(out.begin(), out.end(), [](const BadgeHit& a, const BadgeHit& b) {
        return a.score > b.score;
    });
    return out;
}

std::vector<BadgeHit> ClaimVision::find_encyclopedia_group_gifts(const ImageView& frame_bgr,
                                                                 const Rect& roi,
                                                                 double ui_scale,
                                                                 double threshold) const {
    std::vector<BadgeHit> out;
    if (gift_badge_gray_.empty() || frame_bgr.empty() || frame_bgr.channels() < 3 || roi.empty()) return out;
    const Rect r = roi.clamped(frame_bgr.width(), frame_bgr.height());
    const double s = std::max(0.25, ui_scale);
    const int min_side = std::max(18, static_cast<int>(std::lround(std::min(gift_badge_gray_.width(), gift_badge_gray_.height()) * gift_badge_scale_ * s * 1.55)));
    if (r.w < min_side || r.h < min_side) return out;

    // 1. 半分辨率橙色礼盒底色密度预筛（右侧分组大礼盒与悬浮跳转按钮面积明显大于 20x20 小角标）。
    const int hw = std::max(4, r.w / 2);
    const int hh = std::max(4, r.h / 2);
    Image omask(hw, hh, 1, 0);
    int nz = 0;
    for (int y = 0; y < hh; ++y) {
        for (int x = 0; x < hw; ++x) {
            const std::uint8_t* p = frame_bgr.ptr(r.x + x * 2, r.y + y * 2);
            std::uint8_t h = 0, sat = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, v);
            if ((h <= 22 || h >= 168) && sat >= 100 && v >= 145) {
                omask.row(y)[x] = 255;
                ++nz;
            }
        }
    }
    if (nz < std::max(16, static_cast<int>(std::lround(28.0 * s * s)))) return out;

    auto make_circle_mask = [](int w, int h) -> Image {
        Image m(w, h, 1, 0);
        const double cx = (w - 1) * 0.5;
        const double cy = (h - 1) * 0.5;
        const double rad = std::max(4.0, std::min(w, h) * 0.44);
        const double r2 = rad * rad;
        for (int y = 0; y < h; ++y) {
            std::uint8_t* mr = m.row(y);
            for (int x = 0; x < w; ++x) {
                const double dx = x - cx;
                const double dy = y - cy;
                if (dx * dx + dy * dy <= r2) mr[x] = 255;
            }
        }
        return m;
    };

    const double tpl_s = s * gift_badge_scale_;
    static constexpr std::array<double, 4> kGroupScaleMults = {1.75, 1.90, 2.05, 2.20};
    std::vector<std::pair<Image, Image>> variants;
    variants.reserve(kGroupScaleMults.size());
    for (double mult : kGroupScaleMults) {
        const double eff = tpl_s * mult;
        Image vt = scale_image_if_needed(gift_badge_gray_, eff, InterpMode::Bilinear);
        if (vt.width() < 20 || vt.height() < 20) continue;
        Image vm = make_circle_mask(vt.width(), vt.height());
        variants.emplace_back(std::move(vt), std::move(vm));
    }
    if (variants.empty()) return out;

    const int pad = static_cast<int>(std::lround(20.0 * s));
    const double dedup_dist = 24.0 * s;
    const int min_cc_area = std::max(10, static_cast<int>(std::lround(20.0 * s * s)));

    for (const auto& st : connected_components(omask.view())) {
        if (st.area < min_cc_area) continue;
        const Rect sub = Rect{r.x + st.x * 2 - pad, r.y + st.y * 2 - pad,
                              st.w * 2 + pad * 2, st.h * 2 + pad * 2}
                             .clamped(frame_bgr.width(), frame_bgr.height());
        const Image sg = to_gray8(frame_bgr.subview(sub));
        double best_score = -1.0;
        Rect best_box{};
        for (const auto& [vt, vm] : variants) {
            if (vt.width() > sub.w || vt.height() > sub.h) continue;
            const MatchResult mr = match_template_best(sg.view(), vt.view(), MatchMethod::CCoeffNormed, vm.view());
            if (!mr.valid || mr.score < threshold || mr.score <= best_score) continue;
            const Rect box = Rect{sub.x + mr.location.x, sub.y + mr.location.y, vt.width(), vt.height()}
                                 .clamped(frame_bgr.width(), frame_bgr.height());
            // 圆掩膜内橙底 + 白色礼盒丝带双比例校验，排除普通橙色生物图标与 20x20 小角标。
            int mask_px = 0;
            int orange_px = 0;
            int white_px = 0;
            const int ch = frame_bgr.channels();
            for (int ly = 0; ly < box.h && ly < vm.height(); ++ly) {
                const std::uint8_t* mrow = vm.row(ly);
                const std::uint8_t* frow = frame_bgr.ptr(0, box.y + ly);
                for (int lx = 0; lx < box.w && lx < vm.width(); ++lx) {
                    if (mrow[lx] == 0) continue;
                    ++mask_px;
                    const std::uint8_t* bp = frow + static_cast<std::size_t>(box.x + lx) * static_cast<std::size_t>(ch);
                    std::uint8_t h = 0, sat = 0, v = 0;
                    bgr_to_hsv_pixel(bp[0], bp[1], bp[2], h, sat, v);
                    if ((h <= 22 || h >= 168) && sat >= 100 && v >= 145) {
                        ++orange_px;
                    } else if (sat <= 120 && v >= 165) {
                        ++white_px;
                    }
                }
            }
            if (mask_px <= 0 ||
                static_cast<double>(orange_px) < static_cast<double>(mask_px) * 0.20 ||
                static_cast<double>(white_px) < static_cast<double>(mask_px) * 0.16) {
                continue;
            }
            best_score = mr.score;
            best_box = box;
        }
        if (best_score < threshold || best_box.empty()) continue;
        const Point ctr = best_box.center();
        bool dup = false;
        for (auto& ex : out) {
            if (std::hypot(ex.center.x - ctr.x, ex.center.y - ctr.y) <= dedup_dist) {
                if (best_score > ex.score) ex = BadgeHit{ctr, best_box, best_score};
                dup = true;
                break;
            }
        }
        if (!dup) out.push_back({ctr, best_box, best_score});
    }
    // 按从上到下排序，先领可见分组大礼盒，再点击右下悬浮跳转按钮（对齐上游 #342）。
    std::sort(out.begin(), out.end(), [](const BadgeHit& a, const BadgeHit& b) {
        if (a.center.y != b.center.y) return a.center.y < b.center.y;
        return a.center.x < b.center.x;
    });
    return out;
}

std::optional<Point> ClaimVision::find_daily_reward_bubble(const ImageView& frame_bgr,
                                                           const Rect& roi,
                                                           double ui_scale) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || roi.empty()) return std::nullopt;
    const Rect r = roi.clamped(frame_bgr.width(), frame_bgr.height());
    if (r.w < 32 || r.h < 32) return std::nullopt;
    const double s = std::max(0.25, ui_scale);

    Image gold_mask(r.w, r.h, 1, 0);
    for (int y = 0; y < r.h; ++y) {
        std::uint8_t* gr = gold_mask.row(y);
        for (int x = 0; x < r.w; ++x) {
            const std::uint8_t* p = frame_bgr.ptr(r.x + x, r.y + y);
            std::uint8_t h = 0, sat = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, v);
            // 「络米足迹·每日」右下角金色奖励圆泡（H∈[15,34], S∈[68,225], V>=185, R>=B+45）。
            if (h >= 15 && h <= 34 && sat >= 68 && sat <= 225 && v >= 185 &&
                static_cast<int>(p[2]) >= static_cast<int>(p[0]) + 45) {
                gr[x] = 255;
            }
        }
    }
    gold_mask = morph_close_binary(gold_mask.view(), 5);
    const int min_bubble_area = std::max(240, static_cast<int>(std::lround(1400.0 * s * s)));
    const int min_badge_red = std::max(10, static_cast<int>(std::lround(22.0 * s * s)));
    const int min_badge_white = std::max(3, static_cast<int>(std::lround(5.0 * s * s)));

    std::optional<Point> best_pt;
    int best_area = 0;
    for (const auto& st : connected_components(gold_mask.view())) {
        if (st.area < min_bubble_area) continue;
        const double ar = static_cast<double>(st.w) / static_cast<double>(std::max(1, st.h));
        if (ar < 0.45 || ar > 2.35) continue;

        const Rect bb{r.x + st.x, r.y + st.y, st.w, st.h};
        // 校验金色奖励泡右上方紧邻处存在红色/红橙色礼物小图标（含白色十字丝带像素），杜绝未满进度纯黄装饰误触。
        const int pad = std::max(8, static_cast<int>(std::lround(20.0 * s)));
        const Rect corner = Rect{
            bb.x + bb.w * 2 / 5,
            bb.y - pad,
            bb.w * 3 / 5 + pad,
            bb.h * 3 / 5 + pad,
        }.clamped(frame_bgr.width(), frame_bgr.height());
        int red_px = 0;
        int white_px = 0;
        for (int cy = corner.y; cy < corner.bottom(); ++cy) {
            for (int cx = corner.x; cx < corner.right(); ++cx) {
                const std::uint8_t* p = frame_bgr.ptr(cx, cy);
                const int b = p[0], g = p[1], rv = p[2];
                std::uint8_t h = 0, sat = 0, v = 0;
                bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, v);
                if ((h <= 20 || h >= 168) && sat >= 105 && v >= 150 && (rv - b) >= 75) {
                    ++red_px;
                } else if (rv >= 210 && g >= 205 && b >= 198 && (std::max({rv, g, b}) - std::min({rv, g, b})) <= 40) {
                    ++white_px;
                }
            }
        }
        if (red_px >= min_badge_red && white_px >= min_badge_white && st.area > best_area) {
            best_area = st.area;
            best_pt = bb.center();
        }
    }
    return best_pt;
}

std::optional<Point> ClaimVision::match_gray_center(const ImageView& frame_bgr,
                                                    const Rect& roi,
                                                    const Image& tpl_gray,
                                                    double ui_scale,
                                                    double threshold) {
    if (tpl_gray.empty() || frame_bgr.empty() || roi.empty()) return std::nullopt;
    const Rect r = roi.clamped(frame_bgr.width(), frame_bgr.height());
    const double base_scale = std::max(0.25, ui_scale);
    const Image cg = to_gray8(frame_bgr.subview(r));

    auto eval_scale = [&](double mult, double& out_score, Point& out_center) -> bool {
        const double eff = base_scale * mult;
        const InterpMode mode = (eff > 1.0) ? InterpMode::Bilinear : InterpMode::Area;
        const Image tpl = scale_image_if_needed(tpl_gray, eff, mode);
        if (tpl.width() > r.w || tpl.height() > r.h) return false;
        const MatchResult mr = match_template_best(cg.view(), tpl.view(), MatchMethod::CCoeffNormed);
        if (!mr.valid) return false;
        out_score = mr.score;
        out_center = Point{r.x + mr.location.x + tpl.width() / 2, r.y + mr.location.y + tpl.height() / 2};
        return true;
    };

    // 快速路径：1.0x（PC 720p 基准）命中直接返回，避免无谓缩放开销。
    double best_score = -2.0;
    Point best_pt{};
    if (eval_scale(1.0, best_score, best_pt) && best_score >= threshold) {
        return best_pt;
    }

    // 手机端 720p 实测 UI 图标相对 PC 统一放大约 1.15x（实测 0.94~0.98），未命中时做轻量多尺度回退。
    static constexpr std::array<double, 4> kFallbackMults = {1.15, 1.22, 1.08, 0.90};
    for (double mult : kFallbackMults) {
        double sc = -2.0;
        Point pt{};
        if (eval_scale(mult, sc, pt) && sc > best_score) {
            best_score = sc;
            best_pt = pt;
        }
    }
    if (best_score >= threshold) {
        return best_pt;
    }
    return std::nullopt;
}

std::optional<Point> ClaimVision::find_close_x(const ImageView& frame_bgr, const CoordMapper& mapper, double threshold) const {
    return match_gray_center(frame_bgr, mapper.roi("close_x"), close_x_gray_, mapper.scale() * close_x_scale_, threshold);
}

std::optional<Point> ClaimVision::find_phone_mail(const ImageView& frame_bgr, const CoordMapper& mapper, double thr) const {
    return match_gray_center(frame_bgr, mapper.roi("phone_dock"), phone_mail_gray_, mapper.scale() * phone_mail_scale_, thr);
}

std::optional<Point> ClaimVision::find_phone_settings(const ImageView& frame_bgr, const CoordMapper& mapper, double thr) const {
    return match_gray_center(frame_bgr, mapper.roi("phone_dock"), phone_settings_gray_, mapper.scale() * phone_settings_scale_, thr);
}

std::optional<Point> ClaimVision::find_settings_account(const ImageView& frame_bgr, const Rect& roi, double ui_scale, double thr) const {
    return match_gray_center(frame_bgr, roi, settings_account_gray_, ui_scale * settings_account_scale_, thr);
}

Image ClaimVision::header_signature(const ImageView& frame_bgr, const Rect& header_roi) {
    if (frame_bgr.empty() || header_roi.empty()) return {};
    const Image g = to_gray8(frame_bgr.subview(header_roi));
    if (g.empty()) return {};
    return resize(g.view(), 32, 12, InterpMode::Area);
}

double ClaimVision::signature_l1(const ImageView& a, const ImageView& b) {
    if (a.empty() || b.empty() || a.width() != b.width() || a.height() != b.height()) return 255.0;
    return mean_absdiff_gray(a, b);
}

bool ClaimVision::is_same_header(const ImageView& a, const ImageView& b) {
    return signature_l1(a, b) < kHeaderSigSameL1;
}

bool ClaimVision::is_frame_animating(const ImageView& prev_bgr, const ImageView& curr_bgr) {
    if (prev_bgr.empty() || curr_bgr.empty()) return true;
    if (prev_bgr.width() != curr_bgr.width() || prev_bgr.height() != curr_bgr.height() ||
        prev_bgr.channels() < 3 || curr_bgr.channels() < 3) {
        return true;
    }
    const int fw = curr_bgr.width();
    const int fh = curr_bgr.height();
    const int mx = std::min(40, fw / 10);
    const int my = std::min(40, fh / 10);
    const int x0 = mx;
    const int y0 = my;
    const int x1 = std::max(x0 + 1, fw - mx);
    const int y1 = std::max(y0 + 1, fh - my);
    const int ch_a = prev_bgr.channels();
    const int ch_b = curr_bgr.channels();
    // 按 2px 步长采样主体区域，保持毫秒级开销并精确检测淡入/滑入卡片变化。
    constexpr int kStep = 2;
    long long sum_diff = 0;
    long long sample_channels = 0;
    int hot_pixels = 0;
    for (int y = y0; y < y1; y += kStep) {
        const std::uint8_t* ra = prev_bgr.ptr(0, y);
        const std::uint8_t* rb = curr_bgr.ptr(0, y);
        for (int x = x0; x < x1; x += kStep) {
            const std::uint8_t* pa = ra + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch_a);
            const std::uint8_t* pb = rb + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch_b);
            const int d0 = std::abs(static_cast<int>(pa[0]) - static_cast<int>(pb[0]));
            const int d1 = std::abs(static_cast<int>(pa[1]) - static_cast<int>(pb[1]));
            const int d2 = std::abs(static_cast<int>(pa[2]) - static_cast<int>(pb[2]));
            sum_diff += d0 + d1 + d2;
            sample_channels += 3;
            if (std::max({d0, d1, d2}) > 20) ++hot_pixels;
        }
    }
    if (sample_channels <= 0) return false;
    if (static_cast<double>(sum_diff) / static_cast<double>(sample_channels) > 1.0) return true;
    return (hot_pixels * kStep * kStep) >= 150;
}

bool ClaimVision::is_forbidden_claim_text(std::string_view text) {
    static const std::array<std::string_view, 8> kForbid = {
        "购买", "充值", "前往", "去完成", "解锁", "兑换", "抽取", "祈愿",
    };
    for (const auto kw : kForbid) {
        if (contains_sv(text, kw)) return true;
    }
    return false;
}

bool ClaimVision::is_safe_claim_text(std::string_view text) {
    const std::string t = trim_ws(text);
    if (t.empty() || is_forbidden_claim_text(t)) return false;
    static const std::array<std::string_view, 7> kSafe = {
        "一键领取", "全部领取", "领取全部", "领取奖励", "领奖", "签到", "领取",
    };
    const std::size_t chars = utf8_char_count(t);
    for (const auto kw : kSafe) {
        if (t == kw || (chars <= 6 && contains_sv(t, kw))) return true;
    }
    return false;
}

bool ClaimVision::is_reward_popup_prompt(const std::vector<OcrHit>& hits) {
    static const std::array<std::string_view, 4> kPrompts = {
        "点击屏幕继续", "点击空白处继续", "点击任意位置继续", "点击继续",
    };
    for (const auto& h : hits) {
        for (const auto kw : kPrompts) {
            if (contains_sv(h.text, kw)) return true;
        }
    }
    return false;
}

bool ClaimVision::is_reward_popup_title(const std::vector<OcrHit>& hits) {
    for (const auto& h : hits) {
        if (contains_sv(h.text, "获得物品") || contains_sv(h.text, "恭喜获得")) return true;
    }
    return false;
}

RedeemStatus ClaimVision::classify_redeem_result(std::string_view text) {
    const std::string t = trim_ws(text);
    if (t.empty()) return RedeemStatus::Unknown;
    // 非终态优先豁免（特别是「未成功/不成功/未开启」避免误命中「成功」）。
    static const std::array<std::string_view, 19> kRetry = {
        "未开启", "尚未开启", "暂未开启", "未成功", "不成功",
        "频繁", "冷却", "网络", "服务器", "连接", "超时",
        "繁忙", "重试", "稍后再试", "稍候再试",
        "系统错误", "系统繁忙", "系统异常", "系统维护",
    };
    for (const auto kw : kRetry) {
        if (contains_sv(t, kw)) return RedeemStatus::Retryable;
    }
    if (contains_sv(t, "兑换成功") || contains_sv(t, "成功")) {
        return RedeemStatus::Success;
    }
    static const std::array<std::string_view, 20> kTerm = {
        "已被使用", "已使用", "已兑换", "已领取", "已被领完", "已领完", "已用完",
        "重复兑换", "过期", "失效", "不存在", "上限", "兑换码错误",
        "格式错误", "输入错误", "有误", "不匹配", "重复", "无效", "已达上限",
    };
    for (const auto kw : kTerm) {
        if (contains_sv(t, kw)) return RedeemStatus::TerminalFailed;
    }
    return RedeemStatus::Unknown;
}

std::array<Point, 7> ClaimVision::seven_day_card_points_720() {
    return {{
        {816, 483}, {936, 483}, {1056, 483},
        {816, 620}, {936, 620}, {1056, 620},
        {1176, 551},
    }};
}

// ---- 6. BeaconDetector ----

void BeaconDetector::set_template(const Image& img) {
    tpl_bgr_ = {};
    circle_mask_ = {};
    tpl_scale_ = 1.0;
    if (img.empty()) return;
    tpl_bgr_ = to_bgr24(img.view());
    circle_mask_ = make_ellipse_kernel(tpl_bgr_.width(), tpl_bgr_.height());
    if (img.channels() == 4) {
        const Image alpha = extract_alpha_channel(img.view());
        for (int y = 0; y < circle_mask_.height(); ++y) {
            for (int x = 0; x < circle_mask_.width(); ++x) {
                if (alpha.row(y)[x] < 128) circle_mask_.row(y)[x] = 0;
            }
        }
    }
}

Result<bool> BeaconDetector::load_from_resolver(const ResourceResolver& resolver) {
    auto p = resolver.resolve_image("nav/beacon_bullseye.png");
    if (!p) return Result<bool>::failure("未找到 nav/beacon_bullseye.png");
    auto img = load_png_file(*p);
    if (!img.ok()) return Result<bool>::failure(img.error);
    set_template(img.value);
    tpl_scale_ = resolver.resolve_image_scale_factor("nav/beacon_bullseye.png");
    return Result<bool>::success(true);
}

std::optional<BeaconHit> BeaconDetector::detect(const ImageView& frame_bgr, const CoordMapper& mapper) const {
    if (tpl_bgr_.empty() || frame_bgr.empty() || frame_bgr.channels() < 3) return std::nullopt;
    const Rect roi = mapper.roi("beacon_search").clamped(frame_bgr.width(), frame_bgr.height());
    const double s = std::max(0.25, mapper.scale() * tpl_scale_);
    const Image tpl = scale_image_if_needed(tpl_bgr_, s, s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
    const Image mask = scale_image_if_needed(circle_mask_, s, InterpMode::Nearest);
    if (tpl.width() > roi.w || tpl.height() > roi.h) return std::nullopt;

    const Image crop = to_bgr24(frame_bgr.subview(roi));
    // 大搜索区先 0.5x 粗定位再局部 1.0x 精配，避免全帧逐像素掩膜相关性过慢。
    Rect local_search{0, 0, crop.width(), crop.height()};
    if (crop.width() >= 600 && tpl.width() >= 16) {
        const Image hcrop = resize(crop.view(), crop.width() / 2, crop.height() / 2, InterpMode::Area);
        const Image htpl = resize(tpl.view(), std::max(6, tpl.width() / 2), std::max(6, tpl.height() / 2), InterpMode::Area);
        const Image hmask = resize(mask.view(), htpl.width(), htpl.height(), InterpMode::Nearest);
        const MatchResult cm = match_template_best(hcrop.view(), htpl.view(), MatchMethod::CCoeffNormed, hmask.view());
        if (!cm.valid || cm.score < 0.60) return std::nullopt;
        const int pad = std::max(16, tpl.width());
        local_search = Rect{cm.location.x * 2 - pad, cm.location.y * 2 - pad,
                            tpl.width() + pad * 2, tpl.height() + pad * 2}
                           .clamped(crop.width(), crop.height());
    }
    if (tpl.width() > local_search.w || tpl.height() > local_search.h) return std::nullopt;

    const Image sub = Image::from_view(crop.subview(local_search));
    const MatchResult mr = match_template_best(sub.view(), tpl.view(), MatchMethod::CCoeffNormed, mask.view());
    if (!mr.valid || mr.score < kMatchThreshold) return std::nullopt;

    const Rect abs_box{roi.x + local_search.x + mr.location.x,
                       roi.y + local_search.y + mr.location.y,
                       tpl.width(),
                       tpl.height()};
    const Image pgray = to_gray8(frame_bgr.subview(abs_box));
    const double pstd = patch_gray_std(pgray.view());
    // 抑制纯蓝天空低方差假阳性。
    if (pstd < kMinPatchStd) return std::nullopt;
    return BeaconHit{abs_box.center(), abs_box, mr.score, pstd};
}

void VisionBundle::load_from_resolver(const ResourceResolver& resolver,
                                      std::vector<std::string>* warnings) {
    auto rec = [&](const Result<bool>& r) {
        if (!r.ok() && warnings) warnings->push_back(r.error);
    };
    rec(bobber.load_from_resolver(resolver));
    rec(cooking.load_from_resolver(resolver));
    rec(pickup.load_from_resolver(resolver));
    rec(yellow_catch.load_from_resolver(resolver));
    rec(claim.load_from_resolver(resolver));
    rec(beacon.load_from_resolver(resolver));
    rec(rhythm.load_from_resolver(resolver));
}

} // namespace petit
