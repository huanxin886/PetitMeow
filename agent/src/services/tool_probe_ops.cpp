#include "petit/services/tool_service.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <string_view>
#include <vector>

#include "petit/common/text/ascii_str.hpp"
#include "petit/common/vision/color.hpp"
#include "petit/common/vision/connected_components.hpp"
#include "petit/hud_icon_tiny_classifier.hpp"
#include "petit/png_loader.hpp"

namespace petit::services {

namespace {

bool rect_inside(const Rect& a, const Rect& b) noexcept {
    return !a.empty() && !b.empty() && a.x >= b.x && a.y >= b.y &&
           static_cast<std::int64_t>(a.x) + a.w <= static_cast<std::int64_t>(b.x) + b.w &&
           static_cast<std::int64_t>(a.y) + a.h <= static_cast<std::int64_t>(b.y) + b.h;
}

Rect centered_rect(Point c, int r) noexcept { return {c.x - r, c.y - r, 2 * r + 1, 2 * r + 1}; }

template <std::size_t N>
bool is_one_of(std::string_view text, const std::array<std::string_view, N>& vals) noexcept {
    return std::ranges::find(vals, text) != vals.end();
}

int luma_at_clamped(const ImageView& frame, int x, int y) noexcept {
    const auto* p = frame.ptr(std::clamp(x, 0, frame.width() - 1), std::clamp(y, 0, frame.height() - 1));
    // 加 1e-9 避免 IEEE-754 尾数误差导致精确整除边界少 1，与整点 Rec.601 阈值 100% 等价。
    return static_cast<int>(common::luma_rec601(p[0], p[1], p[2]) + 1e-9);
}

// 校验主动作钮中心亮白图标是否具有单连通或手机端双段式「斧柄 + 单侧宽刃」几何特征。
bool has_axe_geometry(const ImageView& glyph) {
    constexpr int kGrid = 48;
    const Image small = resize(glyph, kGrid, kGrid, InterpMode::Area);
    if (small.empty()) return false;
    Image mask(kGrid, kGrid, PixelFormat::Gray8, 0);
    int total = 0;
    for (int y = 2; y < kGrid - 2; ++y) {
        std::uint8_t* mrow = mask.row(y);
        for (int x = 2; x < kGrid - 2; ++x) {
            const auto* p = small.ptr(x, y);
            const int hi = std::max({p[0], p[1], p[2]});
            const int lo = std::min({p[0], p[1], p[2]});
            if (lo >= 188 && hi - lo <= 30) {
                mrow[x] = 255;
                ++total;
            }
        }
    }
    if (total < 35 || total > 680) return false;

    std::vector<std::int32_t> labels;
    const auto comps = common::find_connected_components(
        common::GrayView{mask.data(), kGrid, kGrid, mask.stride()},
        common::Connectivity::Four,
        &labels);
    if (comps.empty() || labels.size() != static_cast<std::size_t>(kGrid * kGrid)) return false;

    int first_idx = -1;
    int second_idx = -1;
    for (int i = 0; i < static_cast<int>(comps.size()); ++i) {
        if (first_idx < 0 || comps[static_cast<std::size_t>(i)].area >
                                 comps[static_cast<std::size_t>(first_idx)].area) {
            second_idx = first_idx;
            first_idx = i;
        } else if (second_idx < 0 || comps[static_cast<std::size_t>(i)].area >
                                         comps[static_cast<std::size_t>(second_idx)].area) {
            second_idx = i;
        }
    }

    const std::int32_t label0 = first_idx + 1;
    const std::int32_t label1 = (second_idx >= 0) ? (second_idx + 1) : -1;
    std::vector<Point> pts0;
    std::vector<Point> pts1;
    pts0.reserve(static_cast<std::size_t>(comps[static_cast<std::size_t>(first_idx)].area));
    if (second_idx >= 0) {
        pts1.reserve(static_cast<std::size_t>(comps[static_cast<std::size_t>(second_idx)].area));
    }
    for (int y = 2; y < kGrid - 2; ++y) {
        const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(kGrid);
        for (int x = 2; x < kGrid - 2; ++x) {
            const std::int32_t lb = labels[row_off + static_cast<std::size_t>(x)];
            if (lb == label0) {
                pts0.push_back({x, y});
            } else if (lb == label1) {
                pts1.push_back({x, y});
            }
        }
    }

    struct Span {
        double lo = 1000.0;
        double hi = -1000.0;
        int count = 0;
        void observe(double value) noexcept {
            lo = std::min(lo, value);
            hi = std::max(hi, value);
            ++count;
        }
        [[nodiscard]] double width() const noexcept { return hi - lo; }
    };

    auto check_shape = [](const std::vector<Point>& pts,
                          double max_shaft_w,
                          double max_tip_w,
                          double min_ratio,
                          double min_over,
                          double max_minor_over) -> bool {
        for (const double angle : {0.0, 0.40, 0.78, 1.18, 1.57, 1.97, 2.36, 2.75}) {
            const double c = std::cos(angle);
            const double s = std::sin(angle);
            for (const double flip : {-1.0, 1.0}) {
                const auto proj = [c, s, flip](Point q) noexcept { return flip * (q.x * c + q.y * s); };
                const auto perp = [c, s](Point q) noexcept { return -q.x * s + q.y * c; };
                double begin = proj(pts.front());
                double end = begin;
                for (Point q : pts) {
                    const double pv = proj(q);
                    begin = std::min(begin, pv);
                    end = std::max(end, pv);
                }
                if (end - begin < 16.0 || end - begin > 46.0) continue;
                Span shaft{};
                Span blade{};
                Span tip{};
                for (Point q : pts) {
                    const double t = (proj(q) - begin) / (end - begin);
                    const double v = perp(q);
                    if (t <= 0.18) tip.observe(v);
                    if (t >= 0.18 && t <= 0.60) shaft.observe(v);
                    if (t >= 0.72) blade.observe(v);
                }
                if (shaft.count < 10 || blade.count < 12 || tip.count < 4 ||
                    shaft.width() > max_shaft_w || tip.width() > max_tip_w || blade.width() < 9.0 ||
                    blade.width() < shaft.width() * min_ratio) {
                    continue;
                }
                const double over_left = shaft.lo - blade.lo;
                const double over_right = blade.hi - shaft.hi;
                if (std::max(over_left, over_right) >= min_over &&
                    std::min(over_left, over_right) < max_minor_over) {
                    return true;
                }
            }
        }
        return false;
    };

    // 路径 A：单连通斧头图标（含 PC/单测绘制形态）。
    if (pts0.size() >= 35u && pts0.size() * 5u >= static_cast<std::size_t>(total) * 4u) {
        if (check_shape(pts0, 14.0, 12.0, 1.8, 5.5, 3.5)) return true;
    }
    // 路径 B：手机端实机双段式斧头图标（斧刃 + 斧柄中间细缝分为两大连通域，合并占比 >= 85%）。
    if (second_idx >= 0 && pts0.size() >= 80u && pts1.size() >= 80u &&
        (pts0.size() + pts1.size()) * 20u >= static_cast<std::size_t>(total) * 17u) {
        std::vector<Point> merged = std::move(pts0);
        merged.insert(merged.end(), pts1.begin(), pts1.end());
        if (check_shape(merged, 28.0, 24.0, 1.5, 5.0, 4.5)) return true;
    }
    return false;
}

// 移动端无文字纯图标圆形主动作钮外环轮廓与高光校验（含半透明暗底盘阶跃与暗树冠/夜间 tool_wheel 圆钮特征）。
bool has_action_button_ring_signature(const ImageView& frame,
                                      Point center,
                                      Point wheel,
                                      double scale) noexcept {
    constexpr int kRays = 16;
    const double r_inner = 27.0 * scale;
    const double r_rim_a = 37.0 * scale;
    const double r_rim_b = 43.0 * scale;
    const double r_outer = 52.0 * scale;
    const double r_disc_in = 58.0 * scale;
    const double r_disc_out = 84.0 * scale;
    int ring_hits = 0;
    int highlight_hits = 0;
    std::array<int, kRays> inner_vals{};
    std::array<int, kRays> disc_in_vals{};
    std::array<int, kRays> disc_out_vals{};

    for (int i = 0; i < kRays; ++i) {
        const double ang = 2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(kRays);
        const double cx = std::cos(ang);
        const double cy = std::sin(ang);
        const auto sample_at = [&](Point base, double r) noexcept {
            return luma_at_clamped(frame,
                                   base.x + static_cast<int>(std::lround(cx * r)),
                                   base.y + static_cast<int>(std::lround(cy * r)));
        };
        const int li = sample_at(center, r_inner);
        const int lr_a = sample_at(center, r_rim_a);
        const int lr_b = sample_at(center, r_rim_b);
        const int lo = sample_at(center, r_outer);
        const int ldin = sample_at(center, r_disc_in);
        const int ldout = sample_at(center, r_disc_out);
        inner_vals[static_cast<std::size_t>(i)] = li;
        disc_in_vals[static_cast<std::size_t>(i)] = ldin;
        disc_out_vals[static_cast<std::size_t>(i)] = ldout;
        const int rim_peak = std::max(lr_a, lr_b);
        const int rim_edge = std::max({std::abs(lr_a - li), std::abs(lr_b - li),
                                       std::abs(lr_a - lo), std::abs(lr_b - lo)});
        if (rim_edge >= 18) ++ring_hits;
        if (rim_peak >= li + 18 && rim_peak >= 120) ++highlight_hits;
    }

    std::ranges::sort(inner_vals);
    std::ranges::sort(disc_in_vals);
    std::ranges::sort(disc_out_vals);
    const int inner_med = inner_vals[kRays / 2];
    const int disc_in_p25 = disc_in_vals[kRays / 4];
    const int disc_in_med = disc_in_vals[kRays / 2];
    const int disc_out_med = disc_out_vals[kRays / 2];
    const int disc_out_p75 = disc_out_vals[(kRays * 3) / 4];

    if (inner_med > 175) return false;
    if (ring_hits >= 11 || highlight_hits >= 10) return true;
    if (disc_in_med <= 150 &&
        (disc_out_med >= disc_in_med + 6 || disc_out_p75 >= disc_in_p25 + 16)) {
        return true;
    }
    if (disc_in_med <= 125 && disc_in_p25 <= 105) {
        const double w_in = 18.0 * scale;
        const double w_out = 54.0 * scale;
        std::array<int, kRays> win_vals{};
        std::array<int, kRays> wout_vals{};
        for (int i = 0; i < kRays; ++i) {
            const double ang = 2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(kRays);
            const double cx = std::cos(ang);
            const double cy = std::sin(ang);
            win_vals[static_cast<std::size_t>(i)] = luma_at_clamped(
                frame,
                wheel.x + static_cast<int>(std::lround(cx * w_in)),
                wheel.y + static_cast<int>(std::lround(cy * w_in)));
            wout_vals[static_cast<std::size_t>(i)] = luma_at_clamped(
                frame,
                wheel.x + static_cast<int>(std::lround(cx * w_out)),
                wheel.y + static_cast<int>(std::lround(cy * w_out)));
        }
        std::ranges::sort(win_vals);
        std::ranges::sort(wout_vals);
        if (win_vals[kRays / 2] >= 175 && win_vals[kRays / 2] >= wout_vals[kRays / 2] + 25) {
            return true;
        }
    }
    return false;
}

enum class AxeCalibrationState : std::uint8_t { Absent = 0, Matched, MismatchOrInvalid };

AxeCalibrationState match_calibrated_axe(const ServiceContext& ctx, const ImageView& glyph, double scale) {
    if (ctx.resolver == nullptr || ctx.resolver->overrides_root().empty() || scale < 0.25 || scale > 4.0) {
        return AxeCalibrationState::Absent;
    }
    const auto path = ctx.resolver->overrides_root() / "images" / "exploration" / "axe_action_mobile_720.png";
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return AxeCalibrationState::Absent;
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) return AxeCalibrationState::MismatchOrInvalid;
    const auto sz = input.tellg();
    if (sz < 33 || sz > 64 * 1024) return AxeCalibrationState::MismatchOrInvalid;
    input.seekg(0);
    std::vector<std::uint8_t> png(static_cast<std::size_t>(sz));
    if (!input.read(reinterpret_cast<char*>(png.data()), sz) ||
        std::string_view(reinterpret_cast<const char*>(png.data() + 12), 4) != "IHDR" ||
        png[16] || png[17] || png[18] || png[20] || png[21] || png[22] ||
        png[19] < 12 || png[19] > 50 || png[23] < 12 || png[23] > 50) {
        return AxeCalibrationState::MismatchOrInvalid;
    }
    const auto decoded = decode_png_bytes(png.data(), png.size());
    if (!decoded.ok()) return AxeCalibrationState::MismatchOrInvalid;
    const Image gray = to_gray8(decoded.value.view());
    if (patch_gray_std(gray.view()) < 22.0) return AxeCalibrationState::MismatchOrInvalid;
    const Image capture = to_gray8(glyph);
    for (const double adj : {1.0, 0.94, 1.06}) {
        if (ctx.should_stop()) return AxeCalibrationState::MismatchOrInvalid;
        const int w = static_cast<int>(std::lround(static_cast<double>(gray.width()) * scale * adj));
        const int h = static_cast<int>(std::lround(static_cast<double>(gray.height()) * scale * adj));
        if (w < 8 || h < 8 || w > capture.width() || h > capture.height()) continue;
        const Image templ = resize(gray.view(), w, h, InterpMode::Bilinear);
        const MatchResult mr = match_template_best(capture.view(), templ.view(), MatchMethod::CCoeffNormed);
        const int dx = mr.location.x + w / 2 - capture.width() / 2;
        const int dy = mr.location.y + h / 2 - capture.height() / 2;
        if (mr.valid && mr.score >= 0.94 && std::hypot(dx, dy) <= 7.0 * scale) {
            return AxeCalibrationState::Matched;
        }
    }
    return AxeCalibrationState::MismatchOrInvalid;
}

} // namespace

double ToolService::match_rod_template_score(const ImageView& frame,
                                             const ImageView& rod_gray,
                                             double rod_tpl_scale,
                                             const CoordMapper& mapper) {
    if (rod_gray.empty() || frame.empty()) return 0.0;
    const Rect roi = mapper.roi("rod_action").clamped(frame.width(), frame.height());
    if (roi.empty()) return 0.0;
    const double tpl_scale = (std::isfinite(rod_tpl_scale) && rod_tpl_scale > 0.0) ? rod_tpl_scale : 1.0;
    const double s = std::max(0.25, mapper.scale() * tpl_scale);
    const int base_tw = std::max(6, static_cast<int>(std::lround(static_cast<double>(rod_gray.width()) * s)));
    const int base_th = std::max(6, static_cast<int>(std::lround(static_cast<double>(rod_gray.height()) * s)));
    const Image tpl = (base_tw == rod_gray.width() && base_th == rod_gray.height())
                          ? Image::from_view(rod_gray)
                          : resize(rod_gray, base_tw, base_th, s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
    const Image crop = to_gray8(frame.subview(roi));
    if (crop.width() < tpl.width() || crop.height() < tpl.height()) return 0.0;
    // 过场纯白/纯黑或极低对比度渐变块绝不视为钓竿 HUD 图标（std < 12.0）。
    if (patch_gray_std(crop.view()) < 12.0) return 0.0;

    // 720p+ 先 0.5x 面积降采样粗筛，落入边界带 [0.48, 0.66) 时回退全分辨率精校；
    // 紧致 ROI 未命中时扩大 ROI（±32px）+ 6 尺度兜底适配异形屏/安全区偏移。
    static constexpr std::array<double, 6> kMults = {1.15, 1.22, 1.08, 0.90, 0.82, 1.30};
    auto match_crop_fast = [&](const Image& c) -> double {
        if (c.width() >= 80 && c.height() >= 80 && tpl.width() >= 36 && tpl.height() >= 36) {
            const Image crop_h = resize(c.view(), c.width() / 2, c.height() / 2, InterpMode::Area);
            auto match_half = [&](double mult) -> double {
                const double eff = s * mult * 0.5;
                const int tw = std::max(6, static_cast<int>(std::lround(static_cast<double>(rod_gray.width()) * eff)));
                const int th = std::max(6, static_cast<int>(std::lround(static_cast<double>(rod_gray.height()) * eff)));
                if (crop_h.width() < tw || crop_h.height() < th) return 0.0;
                const Image ft = resize(rod_gray, tw, th, InterpMode::Area);
                const MatchResult mr = match_template_best(crop_h.view(), ft.view(), MatchMethod::CCoeffNormed);
                return (mr.valid && std::isfinite(mr.score)) ? std::max(0.0, mr.score) : 0.0;
            };
            double best_h = match_half(1.0);
            double best_mult = 1.0;
            if (best_h >= kRodCcThreshold + 0.04) return best_h;
            for (const double mult : kMults) {
                const double sc = match_half(mult);
                if (sc > best_h) {
                    best_h = sc;
                    best_mult = mult;
                }
                if (best_h >= kRodCcThreshold + 0.04) return best_h;
            }
            if (best_h < kRodCcThreshold - 0.14) return best_h;
            const double eff = s * best_mult;
            const int tw = std::max(6, static_cast<int>(std::lround(static_cast<double>(rod_gray.width()) * eff)));
            const int th = std::max(6, static_cast<int>(std::lround(static_cast<double>(rod_gray.height()) * eff)));
            if (c.width() >= tw && c.height() >= th) {
                const Image ft = resize(rod_gray, tw, th, eff < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
                const MatchResult mr = match_template_best(c.view(), ft.view(), MatchMethod::CCoeffNormed);
                if (mr.valid && std::isfinite(mr.score)) return std::max(0.0, mr.score);
            }
            return best_h;
        }
        const MatchResult res = match_template_best(c.view(), tpl.view(), MatchMethod::CCoeffNormed);
        double best = (res.valid && std::isfinite(res.score)) ? std::max(0.0, res.score) : 0.0;
        if (best >= kRodCcThreshold) return best;
        for (const double mult : kMults) {
            const double eff = s * mult;
            const int tw = std::max(6, static_cast<int>(std::lround(static_cast<double>(rod_gray.width()) * eff)));
            const int th = std::max(6, static_cast<int>(std::lround(static_cast<double>(rod_gray.height()) * eff)));
            if (c.width() < tw || c.height() < th) continue;
            const Image ft = resize(rod_gray, tw, th, eff < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
            const MatchResult mr = match_template_best(c.view(), ft.view(), MatchMethod::CCoeffNormed);
            if (mr.valid && std::isfinite(mr.score) && mr.score > best) {
                best = mr.score;
                if (best >= kRodCcThreshold) return best;
            }
        }
        return best;
    };

    double best = match_crop_fast(crop);
    if (best >= kRodCcThreshold) return best;
    const int pad = std::max(12, static_cast<int>(std::lround(32.0 * mapper.scale())));
    const Rect wide_roi = Rect{roi.x - pad, roi.y - pad, roi.w + 2 * pad, roi.h + 2 * pad}
                              .clamped(frame.width(), frame.height());
    if (wide_roi.w > roi.w || wide_roi.h > roi.h) {
        const Image wide_crop = to_gray8(frame.subview(wide_roi));
        if (wide_crop.width() >= tpl.width() && wide_crop.height() >= tpl.height()) {
            best = std::max(best, match_crop_fast(wide_crop));
        }
    }
    return best;
}

double ToolService::match_rod_template_score(const ImageView& frame, const CoordMapper& mapper) const {
    return match_rod_template_score(frame, rod_gray_.view(), rod_tpl_scale_, mapper);
}

bool ToolService::probe_axe_ready(const ServiceContext& ctx, perception::FramePerception& fp) {
    using namespace std::literals;
    if (!fp.has_frame() || ctx.mapper == nullptr || ctx.should_stop()) return false;
    ensure_frame_cache(fp);
    if (frame_cache_.valid && frame_cache_.axe_computed) {
        (void)fp.get_or_compute_tool([]() { return perception::ToolPerception{}; });
        return frame_cache_.axe_ready;
    }
    ++axe_probe_calls_;
    const ImageView& frame = fp.frame();
    const CoordMapper& mapper = *ctx.mapper;
    auto finish = [&](bool ready) {
        frame_cache_.axe_computed = true;
        frame_cache_.axe_ready = ready;
        sync_tool_perception_slot(fp);
        return ready;
    };
    if ((frame.channels() != 3 && frame.channels() != 4) || frame.stride() / frame.channels() < frame.width() ||
        mapper.frame_width() != frame.width() || mapper.frame_height() != frame.height()) {
        return finish(false);
    }
    const Point action = mapper.point("cast_button");
    const Point wheel = mapper.point("tool_wheel");
    const Rect safe = mapper.safe_rect();
    const double scale = mapper.scale();
    const Rect rod = mapper.roi("rod_action").clamped(frame.width(), frame.height());
    const Rect wheel_c = centered_rect(wheel, std::max(3, static_cast<int>(std::lround(22.0 * scale))));
    if (!rect_inside(centered_rect(action, 1), safe) || !rect_inside(centered_rect(wheel, 1), safe) ||
        rod.empty() || !rect_inside(wheel_c, rod)) {
        return finish(false);
    }
    if ((ctx.is_rod_equipped || !rod_gray_.empty()) && probe_rod_equipped(ctx, fp)) return finish(false);

    const Rect action_roi = centered_rect(action, std::max(15, static_cast<int>(std::lround(62.0 * scale))));
    const Rect centered_glyph = centered_rect(action, std::max(12, static_cast<int>(std::lround(35.0 * scale))));
    if (!rect_inside(action_roi, safe) || !rect_inside(action_roi, Rect{0, 0, frame.width(), frame.height()})) {
        return finish(false);
    }

    bool action_label = false;
    bool tool_label = false;
    bool any_other_text = false;
    if (ctx.ocr.valid()) {
        if (const auto ocr_res = fp.get_ocr_roi(ctx.ocr, action_roi); ocr_res.ok()) {
            for (const OcrHit& hit : ocr_res.value) {
                if (!std::isfinite(hit.score) || hit.score < 0.89 || !rect_inside(hit.box, action_roi) ||
                    static_cast<double>(hit.box.w) < 6.0 * scale || static_cast<double>(hit.box.h) < 6.0 * scale ||
                    static_cast<double>(hit.box.w) > 121.0 * scale || static_cast<double>(hit.box.h) > 44.0 * scale) {
                    continue;
                }
                const std::string text = common::to_lower_ascii(common::trim_ascii_view(hit.text));
                if (text.empty()) continue;
                if (is_one_of(text, std::array{"钓竿"sv, "魚竿"sv, "鱼竿"sv, "釣竿"sv, "抛竿"sv, "拋竿"sv,
                                               "铲子"sv, "鏟子"sv, "捕虫网"sv, "捕蟲網"sv,
                                               "fishing rod"sv, "shovel"sv, "bug net"sv, "cast line"sv})) {
                    return finish(false);
                }
                const bool is_act = is_one_of(
                    text, std::array{"砍树"sv, "砍樹"sv, "挥斧"sv, "揮斧"sv, "伐木"sv, "chop tree"sv, "swing axe"sv});
                const bool sep = hit.box.y >= centered_glyph.bottom() || hit.box.bottom() <= centered_glyph.y;
                const bool is_tl = sep && is_one_of(text, std::array{"斧头"sv, "斧頭"sv, "axe"sv});
                action_label = action_label || is_act;
                tool_label = tool_label || is_tl;
                if (!is_act && !is_tl) any_other_text = true;
            }
        }
    }
    if (ctx.should_stop()) return finish(false);
    const ImageView glyph = frame.subview(centered_glyph);
    if (action_label || (tool_label && has_axe_geometry(glyph))) return finish(true);

    const AxeCalibrationState cal = match_calibrated_axe(ctx, glyph, scale);
    if (cal != AxeCalibrationState::Absent) return finish(cal == AxeCalibrationState::Matched && !ctx.should_stop());
    // 统一 25 类 HUD 轻量模型识别斧头（覆盖全部斧/镐皮肤及雪地/逆光场景，并对高置信非斧工具瞬时否决）。
    if (const auto pred = HudIconTinyClassifier::classify_slot(frame, mapper, HudIconSlot::CastButton);
        pred.has_value()) {
        if (pred->is(HudIconClass::AxeBtn, 0.80f)) {
            return finish(!ctx.should_stop());
        }
        if (pred->confidence >= 0.85f &&
            (pred->label == HudIconClass::RodCastNormal || pred->label == HudIconClass::TongsBtn ||
             pred->label == HudIconClass::NetBtn || pred->label == HudIconClass::ShovelBtn ||
             pred->label == HudIconClass::WateringBtn || pred->label == HudIconClass::TerrainBtn ||
             pred->label == HudIconClass::HandInteract)) {
            return finish(false);
        }
    }
    if (!any_other_text && !tool_label) {
        const Image gray_glyph = to_gray8(glyph);
        if (patch_gray_std(gray_glyph.view()) >= 18.0 &&
            has_action_button_ring_signature(frame, action, wheel, scale) &&
            has_axe_geometry(glyph)) {
            return finish(!ctx.should_stop());
        }
    }
    return finish(false);
}

} // namespace petit::services
