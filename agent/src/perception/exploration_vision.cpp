#include "petit/exploration_vision.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/utf8.hpp"
#include "petit/hud_icon_tiny_classifier.hpp"
#include "petit/png_loader.hpp"

namespace petit {

namespace {

bool contains_sv(std::string_view hay, std::string_view needle) {
    return !needle.empty() && hay.find(needle) != std::string_view::npos;
}

Image scale_image_if_needed(const Image& src, double ui_scale, InterpMode mode) {
    if (src.empty() || std::abs(ui_scale - 1.0) < 0.02) {
        return src;
    }
    const int w = std::max(2, static_cast<int>(std::lround(src.width() * ui_scale)));
    const int h = std::max(2, static_cast<int>(std::lround(src.height() * ui_scale)));
    return resize(src.view(), w, h, mode);
}

} // namespace

// ---- 1. CookingDetector ----

const char* cook_slot_rarity_to_string(CookSlotRarity rarity) {
    switch (rarity) {
    case CookSlotRarity::Normal: return "normal";
    case CookSlotRarity::Blue: return "blue";
    case CookSlotRarity::Purple: return "purple";
    case CookSlotRarity::Gold: return "gold";
    case CookSlotRarity::Unknown: break;
    }
    return "unknown";
}

Point CookingDetector::safe_continue_point(const CoordMapper& mapper) {
    return mapper.map_point(kCookSafeContinueSpec);
}

IngredientSlotInspection CookingDetector::classify_slot_bg_pixels(
    const std::vector<std::array<double, 3>>& bgr_pixels) {
    IngredientSlotInspection out{};
    if (bgr_pixels.empty()) return out;

    auto dist3 = [](const std::array<double, 3>& a, const std::array<double, 3>& b) -> double {
        const double d0 = a[0] - b[0];
        const double d1 = a[1] - b[1];
        const double d2 = a[2] - b[2];
        return std::sqrt(d0 * d0 + d1 * d1 + d2 * d2);
    };

    int n_purple = 0;
    int n_gold = 0;
    int n_blue = 0;
    int n_normal = 0;
    for (const auto& px : bgr_pixels) {
        const double b = px[0], g = px[1], r = px[2];
        const double max_c = std::max({b, g, r});
        const double min_c = std::min({b, g, r});

        const bool is_purple =
            (dist3(px, kSlotSwatchPurpleBgr) <= 24.0) ||
            ((b - g) >= 16.0 && (r - g) >= 14.0 && max_c >= 100.0 && max_c <= 215.0);
        const bool is_gold =
            (dist3(px, kSlotSwatchGoldBgr) <= 28.0) ||
            ((r - b) >= 90.0 && (g - b) >= 65.0 && r >= 155.0 && g >= 120.0 && b <= 115.0);
        const bool is_blue =
            !is_purple && !is_gold &&
            ((dist3(px, kSlotSwatchBlueBgr) <= 24.0) ||
             ((b - r) >= 35.0 && (g - r) >= 30.0 && std::abs(b - g) <= 22.0 && b >= 145.0 && b <= 220.0));
        const bool is_normal =
            !is_purple && !is_gold && !is_blue &&
            ((dist3(px, kSlotSwatchNormalBgr) <= 22.0) ||
             ((max_c - min_c) <= 18.0 && max_c >= 172.0 && max_c <= 228.0));

        if (is_purple) ++n_purple;
        if (is_gold) ++n_gold;
        if (is_blue) ++n_blue;
        if (is_normal) ++n_normal;
    }

    const double inv = 1.0 / static_cast<double>(bgr_pixels.size());
    out.purple_ratio = static_cast<double>(n_purple) * inv;
    out.gold_ratio = static_cast<double>(n_gold) * inv;
    out.blue_ratio = static_cast<double>(n_blue) * inv;
    out.normal_ratio = static_cast<double>(n_normal) * inv;

    if (out.purple_ratio >= kSlotRareBlockRatio) {
        out.rarity = CookSlotRarity::Purple;
    } else if (out.gold_ratio >= kSlotRareBlockRatio) {
        out.rarity = CookSlotRarity::Gold;
    } else if (out.blue_ratio >= kSlotNormalMinRatio &&
               out.purple_ratio < kSlotRareContaminationMax &&
               out.gold_ratio < kSlotRareContaminationMax) {
        out.rarity = CookSlotRarity::Blue;
    } else if (out.normal_ratio >= kSlotNormalMinRatio &&
               out.purple_ratio < kSlotRareContaminationMax &&
               out.gold_ratio < kSlotRareContaminationMax) {
        out.rarity = CookSlotRarity::Normal;
    } else {
        out.rarity = CookSlotRarity::Unknown;
    }
    return out;
}

CookSlotSafetyReport CookingDetector::inspect_ingredient_slots(const ImageView& frame_bgr,
                                                               const CoordMapper& mapper) {
    CookSlotSafetyReport rep{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        rep.blocked_reason = "no_slots";
        return rep;
    }

    const double s = std::max(0.25, mapper.scale());
    const int rad = std::max(8, static_cast<int>(std::lround(36.0 * s)));
    const int nms_dy = std::max(12, static_cast<int>(std::lround(70.0 * s)));
    constexpr double kRimMinRatio = 0.62;
    constexpr double kRimMinContrast = 24.0;
    constexpr double kRadToDeg = 180.0 / 3.14159265358979323846;

    // 预计算左弧环形采样偏置（避开右上交换标与右下角数量徽章）。
    std::vector<std::pair<int, int>> rim_offs;
    std::vector<std::pair<int, int>> bg_offs;
    const double r_rim_lo = 32.0 * s, r_rim_hi = 35.0 * s;
    const double r_bg_lo = 24.0 * s, r_bg_hi = 29.0 * s;
    for (int dy = -rad; dy <= rad; ++dy) {
        for (int dx = -rad; dx <= rad; ++dx) {
            const double ang = std::atan2(static_cast<double>(dy), static_cast<double>(dx)) * kRadToDeg;
            if (ang < 100.0 && ang > -90.0) continue;
            const double d = std::hypot(static_cast<double>(dx), static_cast<double>(dy));
            if (d >= r_rim_lo && d <= r_rim_hi) rim_offs.emplace_back(dx, dy);
            if (d >= r_bg_lo && d <= r_bg_hi) bg_offs.emplace_back(dx, dy);
        }
    }
    if (rim_offs.empty() || bg_offs.empty()) {
        rep.blocked_reason = "no_slots";
        return rep;
    }

    struct SlotCand { double score; int cx; int cy; };
    std::vector<SlotCand> cands;
    const int probe_dx = std::max(4, static_cast<int>(std::lround(34.0 * s)));
    constexpr std::array<double, 3> kRightDx720 = {-74.0, -76.0, -72.0}; // 1280 宽对应 1206/1204/1208

    for (int y720 = 170; y720 <= 560; y720 += 2) {
        double best_sc = 0.0;
        int best_cx = 0;
        int best_cy = 0;
        for (double rdx : kRightDx720) {
            const Point c = mapper.map_point({Anchor::TopRight, rdx, static_cast<double>(y720)});
            if (c.x - rad < 0 || c.x + rad >= frame_bgr.width() ||
                c.y - rad < 0 || c.y + rad >= frame_bgr.height()) {
                continue;
            }
            const std::uint8_t* p0 = frame_bgr.ptr(c.x - probe_dx, c.y);
            if (!(p0[0] > 195 && p0[1] > 215 && p0[2] > 220)) continue;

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
            if (rim_ratio < kRimMinRatio) continue;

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
            if (std::sqrt(d0 * d0 + d1 * d1 + d2 * d2) < kRimMinContrast) continue;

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

    std::vector<std::array<double, 3>> bg_px;
    bg_px.reserve(bg_offs.size());
    for (const auto& c : picked) {
        bg_px.clear();
        for (const auto& [ox, oy] : bg_offs) {
            const std::uint8_t* p = frame_bgr.ptr(c.cx + ox, c.cy + oy);
            bg_px.push_back({static_cast<double>(p[0]), static_cast<double>(p[1]), static_cast<double>(p[2])});
        }
        IngredientSlotInspection ins = classify_slot_bg_pixels(bg_px);
        ins.center = {c.cx, c.cy};
        ins.rim_score = c.score;
        rep.slots.push_back(ins);
    }

    if (rep.slots.empty()) {
        rep.blocked_reason = "no_slots";
        return rep;
    }
    for (const auto& sl : rep.slots) {
        if (sl.rarity == CookSlotRarity::Gold) {
            rep.blocked_reason = "gold_slot";
            return rep;
        }
    }
    for (const auto& sl : rep.slots) {
        if (sl.rarity == CookSlotRarity::Purple) {
            rep.blocked_reason = "purple_slot";
            return rep;
        }
    }
    for (const auto& sl : rep.slots) {
        if (sl.rarity != CookSlotRarity::Normal && sl.rarity != CookSlotRarity::Blue) {
            rep.blocked_reason = "unknown_slot";
            return rep;
        }
    }
    rep.safe_to_cook = true;
    return rep;
}

void CookingDetector::set_skip_icon(const Image& bgra_or_bgr) {
    skip_gray_ = {};
    skip_alpha_ = {};
    skip_fill_mask_ = {};
    skip_outline_mask_ = {};
    skip_fill_count_ = 0;
    skip_outline_count_ = 0;
    skip_tpl_scale_ = 1.0;
    if (bgra_or_bgr.empty()) return;

    const Image bgr = to_bgr24(bgra_or_bgr.view());
    skip_gray_ = to_gray8(bgr.view());
    skip_alpha_ = (bgra_or_bgr.channels() == 4)
                      ? extract_alpha_channel(bgra_or_bgr.view())
                      : Image(bgr.width(), bgr.height(), 1, 255);
    skip_fill_mask_ = Image(bgr.width(), bgr.height(), 1, 0);
    skip_outline_mask_ = Image(bgr.width(), bgr.height(), 1, 0);

    for (int y = 0; y < bgr.height(); ++y) {
        const std::uint8_t* br = bgr.row(y);
        const std::uint8_t* ar = skip_alpha_.row(y);
        for (int x = 0; x < bgr.width(); ++x) {
            if (ar[x] == 0) continue;
            const int b = br[x * 3 + 0], g = br[x * 3 + 1], r = br[x * 3 + 2];
            if (r > 180 && g > 190 && b > 160) {
                skip_fill_mask_.row(y)[x] = 255;
                ++skip_fill_count_;
            } else {
                skip_outline_mask_.row(y)[x] = 255;
                ++skip_outline_count_;
            }
        }
    }
}

void CookingDetector::set_reward_continue(const Image& img) {
    reward_cont_gray_ = img.empty() ? Image{} : to_gray8(img.view());
    reward_cont_tpl_scale_ = 1.0;
}

void CookingDetector::set_reward_title(const Image& img) {
    reward_title_gray_ = img.empty() ? Image{} : to_gray8(img.view());
    reward_title_tpl_scale_ = 1.0;
}

void CookingDetector::set_showcase_leaves(const Image& img) {
    showcase_gray_ = img.empty() ? Image{} : to_gray8(img.view());
    showcase_tpl_scale_ = 1.0;
}

Result<bool> CookingDetector::load_from_resolver(const ResourceResolver& resolver) {
    // 移动端严禁加载 PC 键帽 cook_skip_esc.png，仅用 4 张无键帽模板。
    int loaded = 0;
    if (auto p = resolver.resolve_image("exploration/cook_skip_icon.png"); p) {
        if (auto img = load_png_file(*p); img.ok()) {
            set_skip_icon(img.value);
            skip_tpl_scale_ = resolver.resolve_image_scale_factor("exploration/cook_skip_icon.png");
            ++loaded;
        }
    }
    if (auto p = resolver.resolve_image("exploration/cook_reward_continue.png"); p) {
        if (auto img = load_png_file(*p); img.ok()) {
            set_reward_continue(img.value);
            reward_cont_tpl_scale_ = resolver.resolve_image_scale_factor("exploration/cook_reward_continue.png");
            ++loaded;
        }
    }
    if (auto p = resolver.resolve_image("exploration/cook_reward_title.png"); p) {
        if (auto img = load_png_file(*p); img.ok()) {
            set_reward_title(img.value);
            reward_title_tpl_scale_ = resolver.resolve_image_scale_factor("exploration/cook_reward_title.png");
            ++loaded;
        }
    }
    if (auto p = resolver.resolve_image("exploration/cook_showcase_leaves.png"); p) {
        if (auto img = load_png_file(*p); img.ok()) {
            set_showcase_leaves(img.value);
            showcase_tpl_scale_ = resolver.resolve_image_scale_factor("exploration/cook_showcase_leaves.png");
            ++loaded;
        }
    }
    if (loaded == 0) {
        return Result<bool>::failure("未加载到烹饪无键帽模板");
    }
    return Result<bool>::success(true);
}

std::optional<CookHit> CookingDetector::detect_skip(const ImageView& frame, const CoordMapper& mapper) const {
    if (skip_gray_.empty() || frame.empty()) return std::nullopt;
    const Rect roi = mapper.roi("cook_skip");
    if (roi.empty()) return std::nullopt;
    const Image crop_gray = to_gray8(frame.subview(roi));
    const double s = std::max(0.25, mapper.scale() * skip_tpl_scale_);
    const Image tpl = scale_image_if_needed(skip_gray_, s, s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
    const Image alpha = scale_image_if_needed(skip_alpha_, s, InterpMode::Nearest);
    if (tpl.width() > crop_gray.width() || tpl.height() > crop_gray.height()) return std::nullopt;

    const MatchResult mr = match_template_best(crop_gray.view(), tpl.view(), MatchMethod::CCoeffNormed, alpha.view());
    if (!mr.valid || mr.score < kSkipCcThreshold) return std::nullopt;

    double contrast = kSkipContrastMin;
    if (skip_fill_count_ >= 30 && skip_outline_count_ >= 20) {
        const Image fm = scale_image_if_needed(skip_fill_mask_, s, InterpMode::Nearest);
        const Image om = scale_image_if_needed(skip_outline_mask_, s, InterpMode::Nearest);
        double fsum = 0.0, osum = 0.0;
        int fcnt = 0, ocnt = 0;
        for (int y = 0; y < tpl.height(); ++y) {
            const std::uint8_t* cr = crop_gray.row(mr.location.y + y) + mr.location.x;
            const std::uint8_t* fr = fm.row(y);
            const std::uint8_t* orow = om.row(y);
            for (int x = 0; x < tpl.width(); ++x) {
                if (fr[x] != 0) { fsum += cr[x]; ++fcnt; }
                else if (orow[x] != 0) { osum += cr[x]; ++ocnt; }
            }
        }
        if (fcnt > 0 && ocnt > 0) {
            contrast = (fsum / fcnt) - (osum / ocnt);
            if (contrast < kSkipContrastMin) return std::nullopt;
        }
    }
    const Rect box{roi.x + mr.location.x, roi.y + mr.location.y, tpl.width(), tpl.height()};
    return CookHit{CookStage::Skip, box.center(), box, mr.score, contrast};
}

std::optional<CookHit> CookingDetector::detect_reward(const ImageView& frame, const CoordMapper& mapper) const {
    if (frame.empty()) return std::nullopt;
    const double s = std::max(0.25, mapper.scale());

    if (!reward_cont_gray_.empty()) {
        const Rect roi = mapper.map_roi({Anchor::BottomCenter, -110.0, -100.0, 220.0, 80.0});
        const Image cg = to_gray8(frame.subview(roi));
        const double eff_s = s * reward_cont_tpl_scale_;
        const Image tpl = scale_image_if_needed(
            reward_cont_gray_, eff_s, eff_s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
        if (tpl.width() <= cg.width() && tpl.height() <= cg.height()) {
            const MatchResult mr = match_template_best(cg.view(), tpl.view(), MatchMethod::CCoeffNormed);
            if (mr.valid && mr.score >= kRewardContinueCcThreshold) {
                const Rect box{roi.x + mr.location.x, roi.y + mr.location.y, tpl.width(), tpl.height()};
                return CookHit{CookStage::RewardContinue, safe_continue_point(mapper), box, mr.score, 0.0};
            }
        }
    }

    if (!reward_title_gray_.empty()) {
        const Rect roi = mapper.map_roi({Anchor::TopCenter, -95.0, 130.0, 195.0, 85.0});
        const Image cbgr = to_bgr24(frame.subview(roi));
        const Image cg = to_gray8(cbgr.view());
        const double eff_s = s * reward_title_tpl_scale_;
        const Image tpl = scale_image_if_needed(
            reward_title_gray_, eff_s, eff_s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
        if (tpl.width() <= cg.width() && tpl.height() <= cg.height()) {
            bool matched = false;
            double score = 0.0;
            Rect box{};
            const MatchResult full = match_template_best(cg.view(), tpl.view(), MatchMethod::CCoeffNormed);
            if (full.valid && full.score >= kRewardTitleCcThreshold) {
                matched = true;
                score = full.score;
                box = {roi.x + full.location.x, roi.y + full.location.y, tpl.width(), tpl.height()};
            } else if (tpl.width() >= 18) {
                // 闪光遮挡单字时，三等分切片任意 2 片 >= 0.80 且偏移误差 <= 3px*s 仍判定命中。
                const int cw = tpl.width() / 3;
                struct SliceHit { int idx; Point expected_origin; double sc; };
                std::vector<SliceHit> good;
                for (int i = 0; i < 3; ++i) {
                    const ImageView sub = tpl.subview({i * cw, 0, cw, tpl.height()});
                    const MatchResult sm = match_template_best(cg.view(), sub, MatchMethod::CCoeffNormed);
                    if (sm.valid && sm.score >= kRewardTitleCharCcThreshold) {
                        good.push_back({i, {sm.location.x - i * cw, sm.location.y}, sm.score});
                    }
                }
                const int tol = std::max(3, static_cast<int>(std::lround(3.0 * s)));
                for (std::size_t i = 0; i < good.size() && !matched; ++i) {
                    for (std::size_t j = i + 1; j < good.size(); ++j) {
                        if (std::abs(good[i].expected_origin.x - good[j].expected_origin.x) <= tol &&
                            std::abs(good[i].expected_origin.y - good[j].expected_origin.y) <= tol) {
                            matched = true;
                            score = 0.5 * (good[i].sc + good[j].sc);
                            const int ox = std::clamp(good[i].expected_origin.x, 0, cg.width() - 1);
                            const int oy = std::clamp(good[i].expected_origin.y, 0, cg.height() - 1);
                            box = Rect{roi.x + ox, roi.y + oy, tpl.width(), tpl.height()}
                                      .clamped(frame.width(), frame.height());
                            break;
                        }
                    }
                }
            }
            if (matched && !box.empty()) {
                // 校验金色墨水占比 >= 0.08。
                const Image patch = to_bgr24(frame.subview(box));
                const Image hsv = bgr_to_hsv(patch.view());
                int gold = 0;
                for (int y = 0; y < hsv.height(); ++y) {
                    const std::uint8_t* hr = hsv.row(y);
                    for (int x = 0; x < hsv.width(); ++x) {
                        const int h = hr[x * 3 + 0], sat = hr[x * 3 + 1], v = hr[x * 3 + 2];
                        if (h >= 14 && h <= 38 && sat >= 60 && v >= 150) ++gold;
                    }
                }
                const double ratio = static_cast<double>(gold) / std::max(1, hsv.width() * hsv.height());
                if (ratio >= kRewardTitleGoldMinRatio) {
                    return CookHit{CookStage::RewardTitle, safe_continue_point(mapper), box, score, ratio};
                }
            }
        }
    }
    return std::nullopt;
}

std::optional<CookHit> CookingDetector::detect_showcase(const ImageView& frame, const CoordMapper& mapper) const {
    if (showcase_gray_.empty() || frame.empty()) return std::nullopt;
    const Rect roi = mapper.map_roi({Anchor::BottomLeft, 0.0, -54.0, 225.0, 54.0});
    if (roi.empty()) return std::nullopt;
    const Image cg = to_gray8(frame.subview(roi));
    const double s = std::max(0.25, mapper.scale() * showcase_tpl_scale_);
    const Image tpl = scale_image_if_needed(showcase_gray_, s, s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
    if (tpl.width() > cg.width() || tpl.height() > cg.height()) return std::nullopt;

    const MatchResult mr = match_template_best(cg.view(), tpl.view(), MatchMethod::CCoeffNormed);
    if (!mr.valid || mr.score < kShowcaseLeavesCcThreshold) return std::nullopt;
    const Rect local_box{mr.location.x, mr.location.y, tpl.width(), tpl.height()};
    const double st = patch_gray_std(cg.view(), local_box);
    if (st < kShowcaseLeavesMinStd) return std::nullopt;

    const Rect abs_box{roi.x + mr.location.x, roi.y + mr.location.y, tpl.width(), tpl.height()};
    return CookHit{CookStage::ShowcaseLeaves, safe_continue_point(mapper), abs_box, mr.score, st};
}

std::optional<CookHit> CookingDetector::detect(const ImageView& frame, const CoordMapper& mapper, bool armed) const {
    if (auto sk = detect_skip(frame, mapper); sk.has_value()) return sk;
    if (!armed) return std::nullopt;
    if (auto rw = detect_reward(frame, mapper); rw.has_value()) return rw;
    return detect_showcase(frame, mapper);
}

// ---- 2. PickupDetector & 赶海分类 ----

namespace {

std::string normalize_pickup_text(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const char c = raw[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ':') {
            continue;
        }
        if (i + 1 < raw.size() && raw.substr(i, 2) == "·") {
            i += 1;
            continue;
        }
        if (i + 2 < raw.size()) {
            const auto sv3 = raw.substr(i, 3);
            if (sv3 == "•" || sv3 == "：") {
                i += 2;
                continue;
            }
        }
        out.push_back(c);
    }
    return out;
}

} // namespace

PickupTriggerMode parse_pickup_trigger_mode(std::string_view raw) {
    const std::string lower = common::to_lower_ascii(common::trim_ascii_view(raw));
    if (lower == "hold") return PickupTriggerMode::Hold;
    if (lower == "step_forward" || lower == "step-forward") return PickupTriggerMode::StepForward;
    return PickupTriggerMode::Tap;
}

const char* pickup_trigger_mode_to_string(PickupTriggerMode mode) {
    switch (mode) {
    case PickupTriggerMode::Tap: return "tap";
    case PickupTriggerMode::Hold: return "hold";
    case PickupTriggerMode::StepForward: return "step_forward";
    }
    return "tap";
}

std::vector<std::string> split_keyword_list(std::string_view raw) {
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&]() {
        std::string t = normalize_pickup_text(common::trim_ascii_view(cur));
        cur.clear();
        if (t.empty()) return;
        for (const auto& existing : out) {
            if (existing == t) return;
        }
        out.push_back(std::move(t));
    };
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const char c = raw[i];
        if (c == ',' || c == ';' || c == '|' || c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            flush();
            continue;
        }
        // 支持中文逗号 `，` (EF BC 8C) 与顿号 `、` (E3 80 81) 及分号 `；` (EF BC 9B)。
        if (i + 2 < raw.size()) {
            const auto sv = raw.substr(i, 3);
            if (sv == "，" || sv == "、" || sv == "；") {
                flush();
                i += 2;
                continue;
            }
        }
        cur.push_back(c);
    }
    flush();
    return out;
}

bool is_pickup_text_allowed(std::string_view text, const PickupFilterConfig& cfg) {
    const std::string t = normalize_pickup_text(common::trim_ascii_view(text));
    if (t.empty()) return false;

    // 1. 黑名单绝对优先（可覆盖已开启的子开关与白名单）。
    for (const auto& blk : cfg.extra_blacklist) {
        const std::string nblk = normalize_pickup_text(blk);
        if (!nblk.empty() && contains_sv(t, nblk)) return false;
    }

    // 2. 雪球开关：关闭时阻断全部含「雪球」交互，开启时放行「拾取雪球」。
    const bool allow_snowball = cfg.snowball_enabled();
    if (contains_sv(t, "雪球")) {
        if (!allow_snowball) return false;
        const std::size_t n_chars = common::utf8_codepoint_count(t);
        return t == "拾取雪球" || t == "雪球" || (n_chars <= 12 && common::starts_with(t, "拾取雪球"));
    }

    // 3. 白名单补充触发词（精确或 <=12 字前缀匹配）。
    const std::size_t n_chars = common::utf8_codepoint_count(t);
    for (const auto& wl : cfg.extra_whitelist) {
        const std::string nwl = normalize_pickup_text(wl);
        if (!nwl.empty() && (t == nwl || (n_chars <= 12 && common::starts_with(t, nwl)))) {
            return true;
        }
    }

    // 4. 成熟作物采摘子开关（采摘 / 收获 / 摘取）。
    static const std::array<std::string_view, 3> kHarvestLabels = {
        "采摘", "收获", "摘取",
    };
    for (const auto lbl : kHarvestLabels) {
        if (t == lbl || (n_chars <= 12 && common::starts_with(t, lbl))) {
            return cfg.allow_harvest;
        }
    }

    // 5. 宝箱打开子开关：仅精确匹配「打开」，绝不误匹配「打开冰箱」等复合家具交互。
    if (t == "打开") {
        return cfg.allow_open;
    }

    // 6. 常规拾取子开关（拾取/采集/摇树/挖掘等）。
    if (cfg.allow_pick) {
        static const std::array<std::string_view, 13> kPickLabels = {
            "拾取", "采集", "捡取", "拾起", "挖取", "收取", "拔草", "收集",
            "摇晃", "摇树", "挖掘", "捡起", "摸取",
        };
        for (const auto lbl : kPickLabels) {
            if (t == lbl || (n_chars <= 12 && common::starts_with(t, lbl))) {
                return true;
            }
        }
    }
    return false;
}

CoastalItemKind classify_coastal_item(std::string_view text, bool block_snowball) {
    const std::string t = common::trim_ascii(text);
    if (t.empty()) return CoastalItemKind::Unknown;

    static const std::array<std::string_view, 8> kPierNpc = {
        "艾莎莎尼", "交谈", "对话", "星海航行", "登船", "出海", "唤舟", "码头",
    };
    for (const auto kw : kPierNpc) {
        if (contains_sv(t, kw)) return CoastalItemKind::PierNpc;
    }
    if (block_snowball && contains_sv(t, "雪球")) {
        return CoastalItemKind::NonTarget;
    }
    static const std::array<std::string_view, 13> kShell = {
        "碎贝壳", "贝壳", "海螺", "扇贝", "蛤蜊", "螺壳", "法螺",
        "星螺", "彩贝", "白贝", "蓝贝", "粉贝", "金贝",
    };
    for (const auto kw : kShell) {
        if (contains_sv(t, kw)) return CoastalItemKind::Shell;
    }
    static const std::array<std::string_view, 2> kCoral = {"珊瑚枝", "珊瑚"};
    for (const auto kw : kCoral) {
        if (contains_sv(t, kw)) return CoastalItemKind::Coral;
    }
    static const std::array<std::string_view, 19> kNonTarget = {
        "杂草", "碎木", "碎石", "树胶", "原木", "杉木", "银杏木", "热木",
        "猴面包木", "龙血树木", "仙人掌纤维", "竹子", "石英", "铁矿石", "流金石",
        "香菇", "金针菇", "平菇", "雪球",
    };
    for (const auto kw : kNonTarget) {
        if (contains_sv(t, kw)) return CoastalItemKind::NonTarget;
    }
    return CoastalItemKind::Unknown;
}

bool coastal_item_matches_filter(CoastalItemKind kind, std::string_view filter_mode) {
    if (kind == CoastalItemKind::PierNpc || kind == CoastalItemKind::NonTarget) {
        return false;
    }
    if (filter_mode == "none" || filter_mode == "off") {
        return false;
    }
    if (filter_mode == "shell" || filter_mode == "shell_only") {
        return kind == CoastalItemKind::Shell;
    }
    if (filter_mode == "coral" || filter_mode == "coral_only") {
        return kind == CoastalItemKind::Coral;
    }
    if (filter_mode == "all" || filter_mode == "all_coastal") {
        return kind == CoastalItemKind::Shell || kind == CoastalItemKind::Coral ||
               kind == CoastalItemKind::Unknown;
    }
    // 默认 shell_coral。
    return kind == CoastalItemKind::Shell || kind == CoastalItemKind::Coral;
}

Result<bool> PickupDetector::load_from_resolver(const ResourceResolver& resolver) {
    auto p = resolver.resolve_image("exploration/pickup_text.png");
    if (!p) return Result<bool>::failure("未找到 exploration/pickup_text.png");
    auto img = load_png_file(*p);
    if (!img.ok()) return Result<bool>::failure(img.error);
    set_pickup_template(img.value);
    tpl_scale_ = resolver.resolve_image_scale_factor("exploration/pickup_text.png");
    return Result<bool>::success(true);
}

void PickupDetector::set_pickup_template(const Image& img) {
    tpl_gray_ = img.empty() ? Image{} : to_gray8(img.view());
    tpl_scale_ = 1.0;
}

bool PickupDetector::has_trailing_pill_text(const ImageView& frame_bgr, const Rect& text_box, double ui_scale) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || text_box.empty()) return false;
    const double s = std::max(0.25, ui_scale);
    const int x0 = text_box.x + static_cast<int>(std::lround(58.0 * s));
    const int x1 = text_box.x + static_cast<int>(std::lround(124.0 * s));
    const Rect tail = Rect{x0, text_box.y - 2, std::max(1, x1 - x0), text_box.h + 4}
                          .clamped(frame_bgr.width(), frame_bgr.height());
    if (tail.w < 8 || tail.h < 6) return false;

    // 校验上下边缘炭灰胶囊背景 [43,46,54]±22 占比 >= 0.50 及奶白文字像素 >= 12*s^2。
    int bg_total = 0, bg_hit = 0, ink_hit = 0;
    for (int y = tail.y; y < tail.bottom(); ++y) {
        const bool is_edge = (y <= tail.y + 1 || y >= tail.bottom() - 2);
        for (int x = tail.x; x < tail.right(); ++x) {
            const std::uint8_t* p = frame_bgr.ptr(x, y);
            const int b = p[0], g = p[1], r = p[2];
            if (is_edge) {
                ++bg_total;
                if (std::abs(b - 43) <= 22 && std::abs(g - 46) <= 22 && std::abs(r - 54) <= 22) {
                    ++bg_hit;
                }
            } else if (b >= 160 && g >= 180 && r >= 185) {
                ++ink_hit;
            }
        }
    }
    const int min_ink = std::max(6, static_cast<int>(std::lround(12.0 * s * s)));
    return bg_total > 0 && (static_cast<double>(bg_hit) / bg_total >= 0.50) && (ink_hit >= min_ink);
}

Image PickupDetector::compute_pill_signature(const ImageView& frame_bgr, const Rect& pill_box) {
    if (frame_bgr.empty() || pill_box.empty()) return {};
    const Image gray = to_gray8(frame_bgr.subview(pill_box));
    if (gray.empty()) return {};
    return resize(gray.view(), 36, 10, InterpMode::Area);
}

std::optional<PickupHit> PickupDetector::detect(const ImageView& frame, const CoordMapper& mapper) const {
    if (tpl_gray_.empty() || frame.empty()) return std::nullopt;
    const Rect roi = mapper.roi("pickup_prompt");
    if (roi.empty()) return std::nullopt;
    const double s = std::max(0.25, mapper.scale());
    const double eff_tpl_s = s * tpl_scale_;
    const Image tpl = scale_image_if_needed(
        tpl_gray_, eff_tpl_s, eff_tpl_s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
    const Image cg = to_gray8(frame.subview(roi));
    if (tpl.width() > cg.width() || tpl.height() > cg.height()) return std::nullopt;

    const MatchResult cc = match_template_best(cg.view(), tpl.view(), MatchMethod::CCoeffNormed);
    if (!cc.valid || cc.score < kCcThreshold) return std::nullopt;
    const ImageView patch = cg.subview({cc.location.x, cc.location.y, tpl.width(), tpl.height()});
    const double sq = match_patch_score(patch, tpl.view(), MatchMethod::OneMinusSqDiffNormed);
    if (sq < kSqThreshold) return std::nullopt;

    const Rect text_box{roi.x + cc.location.x, roi.y + cc.location.y, tpl.width(), tpl.height()};
    const Rect pill_box = Rect{text_box.x - static_cast<int>(std::lround(10.0 * s)),
                               text_box.y - static_cast<int>(std::lround(8.0 * s)),
                               static_cast<int>(std::lround(220.0 * s)),
                               std::max(text_box.h + static_cast<int>(std::lround(16.0 * s)),
                                        static_cast<int>(std::lround(44.0 * s)))}
                              .clamped(frame.width(), frame.height());
    PickupHit hit{};
    hit.click_pt = text_box.center();
    hit.pill_box = pill_box;
    hit.cc_score = cc.score;
    hit.sq_score = sq;
    hit.has_trailing_text = has_trailing_pill_text(frame, text_box, s);
    hit.signature_36x10 = compute_pill_signature(frame, pill_box);
    return hit;
}

std::vector<Rect> PickupDetector::detect_dark_interact_pills(const ImageView& frame_bgr,
                                                             const CoordMapper& mapper) {
    std::vector<Rect> out;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return out;
    const Rect roi = mapper.roi("pickup_prompt").clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) return out;

    const double s = std::max(0.25, mapper.scale());
    const int min_w = std::max(24, static_cast<int>(std::lround(140.0 * s)));
    const int min_h = std::max(8, static_cast<int>(std::lround(30.0 * s)));
    const int max_h = std::max(min_h + 1, static_cast<int>(std::lround(110.0 * s)));
    const int min_ink = std::max(6, static_cast<int>(std::lround(18.0 * s * s)));
    // 单行深棕阈值放宽至 min_w*0.60，防止较长奶白词条将胶囊中段误切为两块。
    const int min_row_dark = std::max(16, static_cast<int>(std::lround(min_w * 0.60)));
    if (roi.w < min_w || roi.h < min_h) return out;

    const int rw = roi.w;
    const int rh = roi.h;
    const std::size_t n_px = static_cast<std::size_t>(rw) * static_cast<std::size_t>(rh);
    std::vector<std::uint8_t> dark_mask(n_px, 0);
    std::vector<std::uint8_t> ink_mask(n_px, 0);
    std::vector<int> row_dark(static_cast<std::size_t>(rh), 0);

    // 实机 5 个不同背景场景测得右侧交互胶囊底色恒为不透明炭棕 BGR [43,47,54] (±1)，
    // 放宽至 ±18 并保留 r>=g-2 && g>=b-3 的暖炭棕单调约束以抑制蓝绿/冷灰背景误检。
    for (int y = 0; y < rh; ++y) {
        const std::size_t base = static_cast<std::size_t>(y) * static_cast<std::size_t>(rw);
        int cnt = 0;
        for (int x = 0; x < rw; ++x) {
            const std::uint8_t* p = frame_bgr.ptr(roi.x + x, roi.y + y);
            const int b = p[0], g = p[1], r = p[2];
            if (std::abs(b - 43) <= 18 && std::abs(g - 47) <= 18 && std::abs(r - 54) <= 18 &&
                r >= g - 2 && g >= b - 3) {
                dark_mask[base + static_cast<std::size_t>(x)] = 1;
                ++cnt;
            } else if (r >= 170 && g >= 165 && b >= 150) {
                ink_mask[base + static_cast<std::size_t>(x)] = 1;
            }
        }
        row_dark[static_cast<std::size_t>(y)] = cnt;
    }

    int y = 0;
    while (y < rh) {
        if (row_dark[static_cast<std::size_t>(y)] < min_row_dark) {
            ++y;
            continue;
        }
        const int y0 = y;
        while (y < rh && row_dark[static_cast<std::size_t>(y)] >= min_row_dark) {
            ++y;
        }
        const int bh = y - y0;
        if (bh < min_h || bh > max_h) continue;

        std::vector<int> col_dark(static_cast<std::size_t>(rw), 0);
        std::vector<int> col_ink(static_cast<std::size_t>(rw), 0);
        for (int ry = y0; ry < y; ++ry) {
            const std::size_t base = static_cast<std::size_t>(ry) * static_cast<std::size_t>(rw);
            for (int x = 0; x < rw; ++x) {
                col_dark[static_cast<std::size_t>(x)] += dark_mask[base + static_cast<std::size_t>(x)];
                col_ink[static_cast<std::size_t>(x)] += ink_mask[base + static_cast<std::size_t>(x)];
            }
        }

        const int min_col_total = std::max(1, static_cast<int>(std::lround(bh * 0.60)));
        const int min_col_dark = std::max(1, static_cast<int>(std::lround(bh * 0.30)));
        const int edge_col_dark = std::max(1, static_cast<int>(std::lround(bh * 0.45)));

        int x = 0;
        while (x < rw) {
            const auto ux = static_cast<std::size_t>(x);
            if (col_dark[ux] + col_ink[ux] < min_col_total || col_dark[ux] < min_col_dark) {
                ++x;
                continue;
            }
            int x0 = x;
            while (x < rw) {
                const auto cx = static_cast<std::size_t>(x);
                if (col_dark[cx] + col_ink[cx] < min_col_total || col_dark[cx] < min_col_dark) break;
                ++x;
            }
            int x1 = x;
            while (x0 < x1 && col_dark[static_cast<std::size_t>(x0)] < edge_col_dark) ++x0;
            while (x1 > x0 && col_dark[static_cast<std::size_t>(x1 - 1)] < edge_col_dark) --x1;
            const int bw = x1 - x0;
            if (bw < min_w) continue;

            int dark_sum = 0;
            int ink_sum = 0;
            for (int cx = x0; cx < x1; ++cx) {
                dark_sum += col_dark[static_cast<std::size_t>(cx)];
                ink_sum += col_ink[static_cast<std::size_t>(cx)];
            }
            const double dark_fill = static_cast<double>(dark_sum) / std::max(1, bw * bh);
            if (dark_fill >= 0.55 && ink_sum >= min_ink) {
                out.push_back(Rect{roi.x + x0, roi.y + y0, bw, bh});
            }
        }
    }
    return out;
}

bool PickupDetector::is_signature_rejected(const ImageView& sig_36x10, double now_s) const {
    if (sig_36x10.empty()) return false;
    for (const auto& e : rejected_) {
        if (now_s >= e.expires_at_s) continue;
        if (mean_absdiff_gray(sig_36x10, e.sig.view()) < kRejectSigL1Threshold) {
            return true;
        }
    }
    return false;
}

void PickupDetector::remember_rejected(const Image& sig_36x10, double now_s) {
    if (sig_36x10.empty()) return;
    std::erase_if(rejected_, [&](const RejectedEntry& e) { return now_s >= e.expires_at_s; });
    rejected_.push_back({sig_36x10.clone(), now_s + kRejectCacheTtlS});
}

// ---- 3. YellowIconCatchDetector ----

Result<bool> YellowIconCatchDetector::load_from_resolver(const ResourceResolver& resolver) {
    int loaded = 0;
    if (auto p = resolver.resolve_image("exploration/tongs_catch_icon.png"); p) {
        if (auto img = load_png_file(*p); img.ok()) {
            set_tongs_template(img.value);
            tongs_tpl_scale_ = resolver.resolve_image_scale_factor("exploration/tongs_catch_icon.png");
            ++loaded;
        }
    }
    if (auto p = resolver.resolve_image("exploration/bug_catch_icon.png"); p) {
        if (auto img = load_png_file(*p); img.ok()) {
            set_bug_template(img.value);
            bug_tpl_scale_ = resolver.resolve_image_scale_factor("exploration/bug_catch_icon.png");
            ++loaded;
        }
    }
    if (loaded == 0) {
        return Result<bool>::failure("未加载到 tongs_catch_icon.png / bug_catch_icon.png");
    }
    return Result<bool>::success(true);
}

void YellowIconCatchDetector::set_tongs_template(const Image& bgra) {
    tongs_tpl_scale_ = 1.0;
    if (bgra.empty()) { tongs_bgr_ = {}; tongs_alpha_ = {}; return; }
    tongs_bgr_ = to_bgr24(bgra.view());
    tongs_alpha_ = (bgra.channels() == 4)
                       ? extract_alpha_channel(bgra.view())
                       : Image(bgra.width(), bgra.height(), 1, 255);
}

void YellowIconCatchDetector::set_bug_template(const Image& bgra) {
    bug_tpl_scale_ = 1.0;
    if (bgra.empty()) { bug_bgr_ = {}; bug_alpha_ = {}; return; }
    bug_bgr_ = to_bgr24(bgra.view());
    bug_alpha_ = (bgra.channels() == 4)
                     ? extract_alpha_channel(bgra.view())
                     : Image(bgra.width(), bgra.height(), 1, 255);
}

std::vector<Rect> YellowIconCatchDetector::find_yellow_candidates(const ImageView& frame_bgr,
                                                                  const CoordMapper& mapper) {
    std::vector<Rect> out;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return out;
    const Rect roi = mapper.roi("catch_search");
    if (roi.w < 16 || roi.h < 16) return out;
    const double s = std::max(0.25, mapper.scale());

    const int hw = std::max(8, roi.w / 2);
    const int hh = std::max(8, roi.h / 2);
    Image ymask(hw, hh, 1, 0);
    int nz = 0;
    for (int y = 0; y < hh; ++y) {
        std::uint8_t* mr = ymask.row(y);
        for (int x = 0; x < hw; ++x) {
            const std::uint8_t* p = frame_bgr.ptr(roi.x + x * 2, roi.y + y * 2);
            std::uint8_t h = 0, sat = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, v);
            if (h >= 18 && h <= 35 && sat >= 110 && v >= 160) {
                mr[x] = 255;
                ++nz;
            }
        }
    }
    const double s2 = s * s;
    if (nz < std::max(16, static_cast<int>(std::lround(55.0 * s2)))) return out;

    const int pad = std::max(6, static_cast<int>(std::lround(12.0 * s)));
    for (const auto& st : connected_components(ymask.view())) {
        const double area_720 = static_cast<double>(st.area) / s2;
        const double w_720 = static_cast<double>(st.w) / s;
        const double h_720 = static_cast<double>(st.h) / s;
        const double aspect = static_cast<double>(st.w) / std::max(1, st.h);
        if (area_720 < 55.0 || area_720 > 1350.0) continue;
        if (w_720 < 10.0 || w_720 > 48.0 || h_720 < 10.0 || h_720 > 50.0) continue;
        if (aspect < 0.60 || aspect > 1.45) continue;
        Rect full{roi.x + st.x * 2 - pad, roi.y + st.y * 2 - pad,
                  st.w * 2 + pad * 2, st.h * 2 + pad * 2};
        full = full.clamped(frame_bgr.width(), frame_bgr.height());
        if (!full.empty()) out.push_back(full);
    }
    return out;
}

double YellowIconCatchDetector::max_score_in_crop(const ImageView& crop_bgr,
                                                  double ui_scale,
                                                  const Image& tpl_bgr,
                                                  const Image& tpl_alpha) {
    if (tpl_bgr.empty() || crop_bgr.empty()) return -1.0;
    constexpr double kScales[5] = {0.82, 0.90, 1.00, 1.10, 1.18};
    double best = -1.0;
    for (double sc : kScales) {
        const double eff = sc * ui_scale;
        const int tw = std::max(4, static_cast<int>(std::lround(tpl_bgr.width() * eff)));
        const int th = std::max(4, static_cast<int>(std::lround(tpl_bgr.height() * eff)));
        if (tw > crop_bgr.width() || th > crop_bgr.height()) continue;
        const Image stpl = (tw == tpl_bgr.width() && th == tpl_bgr.height())
                               ? tpl_bgr.clone()
                               : resize(tpl_bgr.view(), tw, th, eff < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
        const Image smask = (tw == tpl_alpha.width() && th == tpl_alpha.height())
                                ? tpl_alpha.clone()
                                : resize(tpl_alpha.view(), tw, th, InterpMode::Nearest);
        const MatchResult mr = match_template_best(crop_bgr, stpl.view(), MatchMethod::CCoeffNormed, smask.view());
        if (mr.valid && mr.score > best) {
            best = mr.score;
        }
    }
    return best;
}

std::optional<YellowCatchHit> YellowIconCatchDetector::match_icon(const ImageView& frame_bgr,
                                                                  double tpl_ui_scale,
                                                                  double rival_ui_scale,
                                                                  const Image& tpl_bgr,
                                                                  const Image& tpl_alpha,
                                                                  const Image& rival_bgr,
                                                                  const Image& rival_alpha,
                                                                  const std::vector<Rect>& candidates) {
    if (tpl_bgr.empty() || candidates.empty()) return std::nullopt;
    constexpr double kScales[5] = {0.82, 0.90, 1.00, 1.10, 1.18};
    std::optional<YellowCatchHit> best;
    for (const Rect& cand : candidates) {
        const Image crop = to_bgr24(frame_bgr.subview(cand));
        std::optional<YellowCatchHit> cand_best;
        for (double sc : kScales) {
            const double eff = sc * tpl_ui_scale;
            const int tw = std::max(4, static_cast<int>(std::lround(tpl_bgr.width() * eff)));
            const int th = std::max(4, static_cast<int>(std::lround(tpl_bgr.height() * eff)));
            if (tw > crop.width() || th > crop.height()) continue;
            const Image stpl = (tw == tpl_bgr.width() && th == tpl_bgr.height())
                                   ? tpl_bgr.clone()
                                   : resize(tpl_bgr.view(), tw, th, eff < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
            const Image smask = (tw == tpl_alpha.width() && th == tpl_alpha.height())
                                    ? tpl_alpha.clone()
                                    : resize(tpl_alpha.view(), tw, th, InterpMode::Nearest);
            const MatchResult mr = match_template_best(crop.view(), stpl.view(), MatchMethod::CCoeffNormed, smask.view());
            if (mr.valid && mr.score >= kMatchThreshold &&
                (!cand_best.has_value() || mr.score > cand_best->score)) {
                const Rect box{cand.x + mr.location.x, cand.y + mr.location.y, tw, th};
                cand_best = YellowCatchHit{box.center(), box, mr.score, sc};
            }
        }
        if (!cand_best.has_value()) continue;
        // 双模板同时加载时做同候选框互判：避免相似金黄水滴轮廓导致赶海钳与捕虫网串触发。
        if (!rival_bgr.empty()) {
            const double rival_score = max_score_in_crop(crop.view(), rival_ui_scale, rival_bgr, rival_alpha);
            if (rival_score >= kMatchThreshold && (cand_best->score - rival_score) < kRivalMargin) {
                continue;
            }
        }
        if (!best.has_value() || cand_best->score > best->score) {
            best = cand_best;
        }
    }
    return best;
}

std::optional<YellowCatchHit> YellowIconCatchDetector::detect_tongs(
    const ImageView& frame_bgr,
    const CoordMapper& mapper,
    const std::vector<Rect>* shared_candidates) const {
    if (tongs_bgr_.empty() || frame_bgr.empty()) return std::nullopt;
    std::vector<Rect> owned;
    const auto& cands = shared_candidates ? *shared_candidates : (owned = find_yellow_candidates(frame_bgr, mapper));
    const double base_s = std::max(0.25, mapper.scale());
    return match_icon(frame_bgr, base_s * tongs_tpl_scale_, base_s * bug_tpl_scale_,
                      tongs_bgr_, tongs_alpha_, bug_bgr_, bug_alpha_, cands);
}

std::optional<YellowCatchHit> YellowIconCatchDetector::detect_bug(
    const ImageView& frame_bgr,
    const CoordMapper& mapper,
    const std::vector<Rect>* shared_candidates) const {
    if (bug_bgr_.empty() || frame_bgr.empty()) return std::nullopt;
    std::vector<Rect> owned;
    const auto& cands = shared_candidates ? *shared_candidates : (owned = find_yellow_candidates(frame_bgr, mapper));
    const double base_s = std::max(0.25, mapper.scale());
    return match_icon(frame_bgr, base_s * bug_tpl_scale_, base_s * tongs_tpl_scale_,
                      bug_bgr_, bug_alpha_, tongs_bgr_, tongs_alpha_, cands);
}

// ---- 4. JumpPromptDetector ----

namespace {

// 从移动端真实发光跳跃圆钮（外层明黄环 + 深金内盘 + 中心米白跳跃小人剪影）提取的 32x32 归一化灰度模板。
constexpr int kJumpTplSide = 32;
constexpr std::array<std::uint8_t, kJumpTplSide * kJumpTplSide> kJumpIconTemplate32 = {
    213, 213, 213, 213, 214, 214, 214, 214, 214, 214, 212, 205, 199, 194, 190, 190, 190, 190, 190, 194, 199, 207, 211, 211, 211, 212, 212, 212, 212, 212, 212, 212,
    212, 213, 213, 213, 214, 214, 214, 214, 209, 199, 192, 190, 190, 190, 190, 190, 190, 190, 190, 190, 190, 190, 195, 206, 211, 211, 211, 211, 212, 212, 211, 212,
    212, 213, 213, 213, 213, 213, 210, 198, 191, 190, 190, 190, 190, 190, 190, 189, 189, 189, 189, 189, 189, 189, 189, 190, 199, 210, 211, 211, 211, 212, 212, 212,
    212, 212, 212, 212, 212, 204, 191, 190, 190, 190, 190, 186, 170, 158, 149, 142, 140, 143, 151, 162, 179, 189, 189, 189, 189, 195, 209, 211, 211, 211, 212, 212,
    212, 212, 212, 212, 199, 190, 190, 190, 190, 181, 157, 142, 138, 138, 138, 138, 138, 138, 138, 138, 140, 154, 181, 189, 189, 189, 195, 209, 211, 211, 211, 211,
    211, 211, 211, 199, 190, 190, 190, 186, 160, 140, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 142, 171, 189, 189, 189, 195, 210, 211, 211, 211,
    211, 211, 202, 190, 190, 190, 181, 147, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 139, 167, 189, 189, 189, 198, 210, 211, 211,
    211, 208, 191, 190, 190, 181, 144, 138, 138, 138, 138, 138, 138, 138, 137, 137, 137, 138, 138, 138, 138, 138, 138, 138, 139, 169, 189, 189, 189, 203, 210, 210,
    211, 197, 190, 190, 187, 148, 138, 138, 138, 138, 138, 138, 139, 163, 198, 210, 210, 185, 149, 138, 138, 138, 138, 138, 138, 141, 178, 189, 189, 192, 208, 211,
    208, 191, 190, 190, 164, 138, 138, 138, 138, 138, 138, 139, 187, 229, 230, 230, 230, 230, 222, 158, 138, 138, 138, 138, 138, 138, 148, 187, 190, 190, 201, 211,
    202, 190, 190, 186, 143, 138, 138, 138, 138, 138, 137, 162, 229, 230, 230, 230, 230, 230, 230, 211, 140, 138, 138, 138, 138, 138, 138, 166, 190, 190, 192, 210,
    196, 190, 190, 171, 138, 138, 138, 138, 138, 138, 137, 185, 230, 230, 230, 230, 230, 230, 230, 227, 150, 138, 138, 138, 138, 138, 138, 144, 186, 190, 190, 204,
    192, 190, 190, 158, 138, 138, 138, 138, 138, 138, 138, 188, 230, 230, 230, 230, 230, 230, 230, 214, 145, 138, 138, 138, 138, 138, 138, 138, 173, 190, 190, 197,
    190, 190, 190, 149, 138, 138, 138, 138, 138, 138, 138, 171, 218, 200, 229, 202, 179, 228, 230, 217, 161, 138, 138, 138, 138, 138, 138, 138, 158, 190, 189, 192,
    190, 190, 189, 142, 138, 138, 138, 138, 138, 138, 138, 142, 192, 151, 226, 190, 143, 221, 228, 219, 173, 177, 146, 138, 138, 138, 138, 138, 148, 189, 189, 190,
    189, 189, 189, 139, 138, 138, 138, 138, 138, 138, 163, 194, 191, 206, 230, 226, 214, 211, 181, 182, 218, 230, 201, 138, 138, 138, 138, 138, 145, 189, 189, 189,
    189, 189, 188, 140, 138, 138, 138, 138, 138, 138, 186, 228, 189, 174, 179, 229, 229, 217, 223, 207, 225, 230, 208, 138, 138, 138, 138, 138, 145, 189, 189, 188,
    189, 189, 189, 145, 138, 138, 138, 138, 138, 138, 147, 175, 158, 151, 182, 230, 230, 229, 161, 138, 154, 198, 162, 138, 138, 138, 138, 138, 150, 189, 189, 190,
    190, 189, 189, 152, 138, 138, 138, 138, 138, 146, 179, 184, 157, 150, 216, 230, 230, 230, 188, 138, 138, 137, 138, 138, 138, 138, 138, 138, 162, 189, 189, 192,
    192, 189, 189, 161, 138, 138, 138, 138, 138, 168, 226, 154, 149, 217, 230, 230, 230, 230, 226, 182, 169, 154, 138, 138, 138, 138, 138, 138, 176, 189, 189, 197,
    196, 189, 189, 174, 138, 138, 138, 138, 138, 140, 153, 143, 205, 230, 230, 230, 230, 230, 230, 230, 230, 215, 136, 138, 138, 138, 138, 147, 187, 189, 189, 201,
    200, 189, 189, 187, 145, 138, 138, 138, 138, 138, 138, 175, 229, 230, 225, 190, 169, 206, 228, 225, 220, 212, 136, 138, 138, 138, 138, 169, 189, 189, 191, 205,
    205, 191, 189, 189, 165, 138, 138, 138, 138, 137, 183, 228, 230, 215, 153, 138, 138, 138, 148, 144, 137, 147, 138, 138, 138, 138, 150, 187, 189, 189, 197, 204,
    206, 196, 189, 189, 186, 148, 138, 138, 138, 138, 141, 178, 208, 149, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 141, 179, 189, 189, 192, 203, 205,
    205, 203, 190, 189, 189, 180, 143, 138, 138, 138, 138, 137, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 139, 168, 189, 189, 189, 198, 202, 205,
    205, 205, 198, 189, 189, 189, 179, 145, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 139, 164, 189, 189, 189, 194, 201, 202, 205,
    205, 205, 205, 195, 189, 189, 189, 184, 156, 139, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 138, 141, 168, 188, 189, 189, 192, 201, 202, 204, 205,
    205, 204, 204, 203, 194, 189, 189, 189, 188, 177, 156, 141, 138, 138, 138, 138, 138, 138, 138, 138, 139, 153, 179, 189, 189, 189, 192, 203, 205, 205, 206, 205,
    204, 204, 204, 203, 203, 196, 190, 189, 189, 189, 189, 184, 174, 161, 150, 146, 144, 146, 151, 165, 179, 189, 189, 189, 189, 192, 204, 206, 206, 205, 205, 203,
    201, 203, 204, 203, 203, 202, 199, 192, 189, 189, 189, 189, 189, 189, 189, 189, 189, 189, 189, 189, 189, 189, 189, 189, 195, 204, 205, 205, 205, 205, 203, 203,
    199, 200, 202, 202, 202, 202, 201, 201, 198, 193, 190, 189, 189, 189, 189, 189, 189, 189, 189, 189, 189, 189, 193, 200, 205, 205, 204, 204, 204, 203, 201, 202,
    198, 198, 198, 200, 201, 201, 201, 201, 201, 200, 198, 196, 193, 190, 190, 189, 189, 189, 190, 191, 195, 200, 204, 205, 205, 204, 204, 204, 202, 201, 201, 201,
};

struct JumpTplCache {
    std::mutex mu;
    Image bgr;
    Image alpha;
    double scale = 1.0;
};

JumpTplCache& jump_tpl_cache() {
    static JumpTplCache cache;
    return cache;
}

// 校验候选方形图标区域是否同时具备「外明黄环 + 深金内盘 + 中心米白跳跃小人剪影」色彩结构，
// 防止纯黄沙地/草地/花海或无色灰度圆环误触发。
bool verify_jump_ring_and_glyph_colors(const ImageView& frame_bgr, const Rect& box) {
    if (box.w < 24 || box.h < 24) return false;
    const double cx = static_cast<double>(box.x) + static_cast<double>(box.w) * 0.5;
    const double cy = static_cast<double>(box.y) + static_cast<double>(box.h) * 0.5;
    const double rad = static_cast<double>(std::min(box.w, box.h)) * 0.5;
    if (rad < 12.0) return false;

    int ring_total = 0;
    int ring_yellow = 0;
    int ring_white = 0;
    int core_total = 0;
    int core_white = 0;
    int core_gold = 0;

    const int step = std::max(1, box.w / 32);
    for (int y = box.y; y < box.bottom(); y += step) {
        for (int x = box.x; x < box.right(); x += step) {
            const double rn = std::hypot(static_cast<double>(x) + 0.5 - cx,
                                         static_cast<double>(y) + 0.5 - cy) / rad;
            if (rn > 0.98) continue;
            const std::uint8_t* p = frame_bgr.ptr(x, y);
            std::uint8_t h = 0, s = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, s, v);
            const bool is_white = (v >= 180 && s <= 80);
            const bool is_yellow_ring = (h >= 16 && h <= 34 && s >= 115 && v >= 145);
            const bool is_gold_disc = (h >= 15 && h <= 34 && s >= 100 && v >= 85 && v <= 225);
            if (rn >= 0.62 && rn <= 0.96) {
                ++ring_total;
                if (is_yellow_ring) ++ring_yellow;
                if (is_white) ++ring_white;
            } else if (rn <= 0.52) {
                ++core_total;
                if (is_white) ++core_white;
                if (is_gold_disc) ++core_gold;
            }
        }
    }
    if (ring_total < 16 || core_total < 16) return false;
    const double ring_y_ratio = static_cast<double>(ring_yellow) / static_cast<double>(ring_total);
    const double ring_w_ratio = static_cast<double>(ring_white) / static_cast<double>(ring_total);
    const double core_w_ratio = static_cast<double>(core_white) / static_cast<double>(core_total);
    const double core_g_ratio = static_cast<double>(core_gold) / static_cast<double>(core_total);
    return ring_y_ratio >= 0.50 && ring_w_ratio <= 0.18 &&
           core_w_ratio >= 0.08 && core_w_ratio <= 0.58 &&
           core_g_ratio >= 0.25;
}

double score_jump_patch_32(const ImageView& frame_bgr, const Rect& box) {
    if (box.w < 16 || box.h < 16) return -1.0;
    double sum_a = 0.0;
    double sum_b = 0.0;
    int cnt = 0;
    std::array<double, kJumpTplSide * kJumpTplSide> vals{};
    std::array<bool, kJumpTplSide * kJumpTplSide> mask{};
    for (int ty = 0; ty < kJumpTplSide; ++ty) {
        const double dy = static_cast<double>(ty) - 15.5;
        const int sy = std::clamp(
            box.y + static_cast<int>(std::floor((static_cast<double>(ty) + 0.5) * box.h / kJumpTplSide)),
            box.y, box.bottom() - 1);
        for (int tx = 0; tx < kJumpTplSide; ++tx) {
            const double dx = static_cast<double>(tx) - 15.5;
            if (dx * dx + dy * dy > 15.2 * 15.2) continue;
            const int sx = std::clamp(
                box.x + static_cast<int>(std::floor((static_cast<double>(tx) + 0.5) * box.w / kJumpTplSide)),
                box.x, box.right() - 1);
            const std::uint8_t* p = frame_bgr.ptr(sx, sy);
            const double lum = 0.114 * static_cast<double>(p[0]) +
                               0.587 * static_cast<double>(p[1]) +
                               0.299 * static_cast<double>(p[2]);
            const std::size_t idx = static_cast<std::size_t>(ty * kJumpTplSide + tx);
            vals[idx] = lum;
            mask[idx] = true;
            sum_a += static_cast<double>(kJumpIconTemplate32[idx]);
            sum_b += lum;
            ++cnt;
        }
    }
    if (cnt < 64) return -1.0;
    const double mean_a = sum_a / static_cast<double>(cnt);
    const double mean_b = sum_b / static_cast<double>(cnt);
    double num = 0.0;
    double den_a = 0.0;
    double den_b = 0.0;
    for (std::size_t i = 0; i < vals.size(); ++i) {
        if (!mask[i]) continue;
        const double da = static_cast<double>(kJumpIconTemplate32[i]) - mean_a;
        const double db = vals[i] - mean_b;
        num += da * db;
        den_a += da * da;
        den_b += db * db;
    }
    if (den_a < 1e-3 || den_b < 1e-3) return -1.0;
    return num / std::sqrt(den_a * den_b);
}

double eval_jump_icon_match(const ImageView& frame_bgr, const CoordMapper& mapper, bool* out_matched) {
    if (out_matched) *out_matched = false;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return -1.0;
    const Rect roi = mapper.roi("jump_prompt").clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.w < 24 || roi.h < 24) return -1.0;

    // 0. 优先走统一 25 类极轻量 HUD 图标分类器（<0.15ms，免疫天气/光影/金色沙滩误判）。
    if (frame_bgr.width() >= 320 && frame_bgr.height() >= 240) {
        if (const auto pred = HudIconTinyClassifier::classify_slot(frame_bgr, mapper, HudIconSlot::JumpButton);
            pred.has_value() && pred->is(HudIconClass::JumpBtn, 0.82f)) {
            if (out_matched) *out_matched = true;
            return static_cast<double>(pred->confidence);
        }
    }

    // 1. 若已通过 ResourceResolver 加载外部真实 jump_prompt_icon.png，优先走全分辨率带掩码 BGR 模板匹配。
    Image ext_bgr;
    Image ext_alpha;
    double ext_tpl_scale = 1.0;
    {
        auto& c = jump_tpl_cache();
        std::lock_guard<std::mutex> lk(c.mu);
        if (!c.bgr.empty() && !c.alpha.empty()) {
            ext_bgr = c.bgr.clone();
            ext_alpha = c.alpha.clone();
            ext_tpl_scale = c.scale;
        }
    }
    const double base_s = std::max(0.25, mapper.scale());
    double best_score = -1.0;
    if (!ext_bgr.empty()) {
        const Image crop = to_bgr24(frame_bgr.subview(roi));
        constexpr double kScales[3] = {1.00, 0.93, 1.07};
        for (double sc : kScales) {
            const double eff = sc * base_s * ext_tpl_scale;
            const int tw = std::max(16, static_cast<int>(std::lround(ext_bgr.width() * eff)));
            const int th = std::max(16, static_cast<int>(std::lround(ext_bgr.height() * eff)));
            if (tw > crop.width() || th > crop.height()) continue;
            const Image stpl = (tw == ext_bgr.width() && th == ext_bgr.height())
                                   ? ext_bgr.clone()
                                   : resize(ext_bgr.view(), tw, th, eff < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
            const Image smask = (tw == ext_alpha.width() && th == ext_alpha.height())
                                    ? ext_alpha.clone()
                                    : resize(ext_alpha.view(), tw, th, InterpMode::Nearest);
            const MatchResult mr = match_template_best(crop.view(), stpl.view(), MatchMethod::CCoeffNormed, smask.view());
            if (mr.valid) {
                const Rect cand_box{roi.x + mr.location.x, roi.y + mr.location.y, tw, th};
                if (verify_jump_ring_and_glyph_colors(frame_bgr, cand_box)) {
                    best_score = std::max(best_score, mr.score);
                    if (mr.score >= JumpPromptDetector::kExternalTemplateThreshold) {
                        if (out_matched) *out_matched = true;
                        return mr.score;
                    }
                }
            }
        }
    }

    // 2. 零外部依赖内置真实跳跃小人图标模板匹配：快速过滤明显无黄色的帧（零耗时），
    //    随后在紧凑黄环连通域与标准居中多尺度网格上双重核验「同心金黄环 + 白色跳跃小人剪影 NCC」。
    const double y_ratio = JumpPromptDetector::yellow_ratio(frame_bgr, mapper);
    if (y_ratio < 0.08) {
        return best_score;
    }

    auto test_box = [&](const Rect& raw_box) -> double {
        const Rect b = raw_box.clamped(frame_bgr.width(), frame_bgr.height());
        if (b.w < 24 || b.h < 24) return -1.0;
        const double aspect = static_cast<double>(b.w) / static_cast<double>(std::max(1, b.h));
        if (aspect < 0.72 || aspect > 1.38) return -1.0;
        if (!verify_jump_ring_and_glyph_colors(frame_bgr, b)) return -1.0;
        return score_jump_patch_32(frame_bgr, b);
    };

    // 2a. 先检查标准 720p 按钮直径（106 / 118 / 124 * scale）在 ROI 内的规整滑动网格，
    //     即便按钮外发光环紧贴金色沙滩/向阳草地触及 ROI 边缘也能稳定锁定中心跳跃图标。
    const int step_px = std::max(2, static_cast<int>(std::lround(5.0 * base_s)));
    for (double d720 : {118.0, 108.0, 124.0}) {
        const int side = std::max(24, static_cast<int>(std::lround(d720 * base_s)));
        if (side > roi.w || side > roi.h) continue;
        const int max_x = roi.right() - side;
        const int max_y = roi.bottom() - side;
        for (int y = roi.y; y <= max_y; y += step_px) {
            for (int x = roi.x; x <= max_x; x += step_px) {
                const double sc = test_box(Rect{x, y, side, side});
                if (sc > best_score) {
                    best_score = sc;
                    if (sc >= JumpPromptDetector::kTemplateThreshold) {
                        if (out_matched) *out_matched = true;
                        return sc;
                    }
                }
            }
        }
        // 补测贴底/贴右与正中心锚点，避免步长跨过最佳位置。
        const int cx = roi.x + (roi.w - side) / 2;
        const int cy = roi.y + (roi.h - side) / 2;
        for (const Point& pt : std::array<Point, 2>{Point{cx, cy}, Point{max_x, max_y}}) {
            const double sc = test_box(Rect{pt.x, pt.y, side, side});
            if (sc > best_score) {
                best_score = sc;
                if (sc >= JumpPromptDetector::kTemplateThreshold) {
                    if (out_matched) *out_matched = true;
                    return sc;
                }
            }
        }
    }

    // 2b. 兼容缩放偏差较大的紧凑暖黄连通域（如 64..104px 按钮），同样强制通过环盘色度 + 小人图标 NCC 校验。
    Image warm_mask(roi.w, roi.h, 1, 0);
    for (int y = 0; y < roi.h; ++y) {
        std::uint8_t* wrow = warm_mask.row(y);
        for (int x = 0; x < roi.w; ++x) {
            const std::uint8_t* p = frame_bgr.ptr(roi.x + x, roi.y + y);
            std::uint8_t h = 0, s = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, s, v);
            if (h >= 18 && h <= 30 && s >= 120 && v >= 155) {
                wrow[x] = 255;
            }
        }
    }
    const int min_span = std::max(24, static_cast<int>(std::lround(52.0 * base_s)));
    const int max_span = std::max(32, static_cast<int>(std::lround(128.0 * base_s)));
    for (const auto& st : connected_components(warm_mask.view())) {
        if (st.w < min_span || st.h < min_span || st.w > max_span || st.h > max_span) continue;
        const int side = std::max(st.w, st.h);
        const int bx = roi.x + st.x + (st.w - side) / 2;
        const int by = roi.y + st.y + (st.h - side) / 2;
        const double sc = test_box(Rect{bx, by, side, side});
        if (sc > best_score) {
            best_score = sc;
            if (sc >= JumpPromptDetector::kTemplateThreshold) {
                if (out_matched) *out_matched = true;
                return sc;
            }
        }
    }

    return best_score;
}

} // namespace

Result<bool> JumpPromptDetector::load_from_resolver(const ResourceResolver& resolver) {
    auto p = resolver.resolve_image("exploration/jump_prompt_icon.png");
    if (!p) {
        return Result<bool>::failure("未加载到 exploration/jump_prompt_icon.png");
    }
    auto img = load_png_file(*p);
    if (!img.ok() || img.value.empty()) {
        return Result<bool>::failure("读取 exploration/jump_prompt_icon.png 失败");
    }
    set_icon_template(img.value, resolver.resolve_image_scale_factor("exploration/jump_prompt_icon.png"));
    return Result<bool>::success(true);
}

void JumpPromptDetector::set_icon_template(const Image& bgra, double tpl_scale) {
    auto& c = jump_tpl_cache();
    std::lock_guard<std::mutex> lk(c.mu);
    if (bgra.empty()) {
        c.bgr = {};
        c.alpha = {};
        c.scale = 1.0;
        return;
    }
    c.bgr = to_bgr24(bgra.view());
    c.alpha = (bgra.channels() == 4)
                  ? extract_alpha_channel(bgra.view())
                  : Image(bgra.width(), bgra.height(), 1, 255);
    c.scale = (std::isfinite(tpl_scale) && tpl_scale > 0.05) ? tpl_scale : 1.0;
}

void JumpPromptDetector::clear_icon_template() {
    auto& c = jump_tpl_cache();
    std::lock_guard<std::mutex> lk(c.mu);
    c.bgr = {};
    c.alpha = {};
    c.scale = 1.0;
}

bool JumpPromptDetector::has_icon_template() {
    auto& c = jump_tpl_cache();
    std::lock_guard<std::mutex> lk(c.mu);
    return !c.bgr.empty();
}

double JumpPromptDetector::yellow_ratio(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return 0.0;
    const Rect roi = mapper.roi("jump_prompt").clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) return 0.0;
    int hit = 0;
    const int total = roi.w * roi.h;
    for (int y = roi.y; y < roi.bottom(); ++y) {
        for (int x = roi.x; x < roi.right(); ++x) {
            const std::uint8_t* p = frame_bgr.ptr(x, y);
            std::uint8_t h = 0, s = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, s, v);
            if (h >= 18 && h <= 32 && s >= 130 && v >= 170) ++hit;
        }
    }
    return static_cast<double>(hit) / std::max(1, total);
}

double JumpPromptDetector::icon_match_score(const ImageView& frame_bgr, const CoordMapper& mapper) {
    bool matched = false;
    return eval_jump_icon_match(frame_bgr, mapper, &matched);
}

bool JumpPromptDetector::is_visible(const ImageView& frame_bgr, const CoordMapper& mapper) {
    bool matched = false;
    (void)eval_jump_icon_match(frame_bgr, mapper, &matched);
    return matched;
}

void JumpPromptDetector::draw_test_icon(Image& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return;
    const Rect roi = mapper.roi("jump_prompt").clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.w < 24 || roi.h < 24) return;
    const double scale = std::max(0.25, mapper.scale());
    const int side = std::clamp(static_cast<int>(std::lround(118.0 * scale)), 24, std::min(roi.w, roi.h));
    const int x0 = roi.x + (roi.w - side) / 2;
    const int y0 = roi.y + (roi.h - side) / 2;
    const double half = static_cast<double>(side) * 0.5;
    for (int dy = 0; dy < side; ++dy) {
        const int ty = std::clamp((dy * kJumpTplSide) / side, 0, kJumpTplSide - 1);
        for (int dx = 0; dx < side; ++dx) {
            const double rx = (static_cast<double>(dx) + 0.5 - half) / half;
            const double ry = (static_cast<double>(dy) + 0.5 - half) / half;
            const double rn = std::hypot(rx, ry);
            if (rn > 0.98) continue;
            const int tx = std::clamp((dx * kJumpTplSide) / side, 0, kJumpTplSide - 1);
            const std::uint8_t lv = kJumpIconTemplate32[static_cast<std::size_t>(ty * kJumpTplSide + tx)];
            if (rn < 0.62 && lv >= 198u) {
                // 中心米白色跳跃小人剪影
                frame_bgr.set_bgr(x0 + dx, y0 + dy, 224, 234, 238);
            } else if (rn >= 0.72) {
                // 外层明黄色圆环
                frame_bgr.set_bgr(x0 + dx, y0 + dy, 22, 198, 224);
            } else {
                // 内层深金褐色圆盘（含小人双目深色点）
                const std::uint8_t v_g = static_cast<std::uint8_t>(std::clamp<int>(lv, 110, 175));
                frame_bgr.set_bgr(x0 + dx, y0 + dy, 18, v_g, static_cast<std::uint8_t>(std::min(255, v_g + 42)));
            }
        }
    }
}

} // namespace petit
