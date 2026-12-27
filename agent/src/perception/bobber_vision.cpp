#include "petit/water_vision.hpp"
#include "water_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

#include "petit/cast_strategy.hpp"
#include "petit/common/vision/morphology.hpp"
#include "petit/hud_icon_tiny_classifier.hpp"
#include "petit/png_loader.hpp"

namespace petit {

using namespace water_detail;

namespace {
constexpr double kPi = 3.14159265358979323846;

Image make_whiteness_highpass_sigma(const ImageView& bgr, double sigma) {
    if (bgr.empty() || bgr.channels() < 3) return {};
    const int w = bgr.width();
    const int h = bgr.height();
    const int ch = bgr.channels();
    std::vector<float> raw(static_cast<std::size_t>(w * h), 0.0f);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* sp = bgr.row(y);
        float* rp = raw.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x, sp += ch) {
            const int b = sp[0];
            const int g = sp[1];
            const int r = sp[2];
            const int max_v = std::max(b, std::max(g, r));
            const int min_v = std::min(b, std::min(g, r));
            const int diff = max_v - min_v;
            const int s_val = (diff == 0) ? 0 : ((diff * 255 + (max_v >> 1)) / max_v);
            rp[x] = std::max(0.0f, static_cast<float>(max_v) - 0.45f * static_cast<float>(s_val));
        }
    }
    const auto blur = gaussian_blur_1d_sep(raw, w, h, sigma);
    Image out(w, h, 1, 0);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* dr = out.row(y);
        for (int x = 0; x < w; ++x) {
            const auto idx = static_cast<std::size_t>(y * w + x);
            const int val = static_cast<int>(std::lround(raw[idx] - blur[idx]));
            dr[x] = static_cast<std::uint8_t>(std::clamp(val, 0, 255));
        }
    }
    return out;
}
} // namespace

struct BobberDetector::ScaledTplCache {
    struct Entry {
        int tpl_id = 0;
        int tw = 0;
        int th = 0;
        bool downscale = false;
        Image img;
    };
    std::mutex mu;
    std::deque<Entry> entries;
};

CompetitorHit detect_bazaar_competitor(const ImageView& frame_bgr,
                                       const ImageView& canal_mask_small,
                                       std::optional<Point> self_bobber) {
    CompetitorHit hit{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || canal_mask_small.empty()) return hit;
    // 在 640x360 半分辨率保留细鱼线与浮漂细节。
    const int hw = 640, hh = 360;
    const Image half = resize(to_bgr24(frame_bgr).view(), hw, hh, InterpMode::Area);
    const Image hsv = bgr_to_hsv(half.view());
    const Image canal = resize(canal_mask_small, hw, hh, InterpMode::Nearest);
    const double sx = static_cast<double>(frame_bgr.width()) / hw;
    const double sy = static_cast<double>(frame_bgr.height()) / hh;

    Image red_bob(hw, hh, 1, 0);
    Image white_line(hw, hh, 1, 0);
    for (int y = hh * 110 / 720; y < hh * 620 / 720; ++y) {
        const std::uint8_t* br = half.row(y);
        const std::uint8_t* hr = hsv.row(y);
        for (int x = hw * 60 / 1280; x < hw * 1220 / 1280; ++x) {
            if (self_bobber.has_value()) {
                const double dx = x * sx - self_bobber->x;
                const double dy = y * sy - self_bobber->y;
                if (dx * dx + dy * dy <= 48.0 * 48.0) continue;
            }
            const int b = br[x * 3 + 0], g = br[x * 3 + 1], r = br[x * 3 + 2];
            const int s = hr[x * 3 + 1], v = hr[x * 3 + 2];
            // ① 他人珊瑚红浮漂
            if (r >= 150 && (r - b) >= 45 && (r - g) >= 15 && v >= 150) {
                red_bob.row(y)[x] = 255;
            }
            // ② 他人纯白细鱼线
            if (v >= 200 && s <= 85 && r >= 165 && g >= 175 && b >= 175) {
                white_line.row(y)[x] = 255;
            }
        }
    }

    for (const auto& st : connected_components(red_bob.view())) {
        const int a720 = st.area * 4;
        if (a720 < 12 || a720 > 500) continue;
        if (ring_water_ratio(canal.view(), st, 14) >= 0.70) {
            hit.detected = true;
            hit.is_bobber = true;
            hit.center = {static_cast<int>((st.x + st.w * 0.5) * sx),
                          static_cast<int>((st.y + st.h * 0.5) * sy)};
            hit.area_px_720 = a720;
            return hit;
        }
    }
    for (const auto& st : connected_components(white_line.view())) {
        const int a720 = st.area * 4;
        const double diag_720 = std::hypot(st.w * 2.0, st.h * 2.0);
        if (a720 < 36 || a720 > 2600 || diag_720 < 48.0 || st.h * 2 < 28) continue;
        // 细线填充率低（宽胖色块排除）。
        if (static_cast<double>(st.area) / std::max(1, st.w * st.h) > 0.35) continue;
        if (ring_water_ratio(canal.view(), st, 8) >= 0.58) {
            hit.detected = true;
            hit.is_bobber = false;
            hit.center = {static_cast<int>((st.x + st.w * 0.5) * sx),
                          static_cast<int>((st.y + st.h * 0.5) * sy)};
            hit.area_px_720 = a720;
            return hit;
        }
    }
    return hit;
}

Image BobberDetector::make_whiteness_highpass(const ImageView& bgr) {
    return make_whiteness_highpass_sigma(bgr, 2.5);
}

Result<bool> BobberDetector::load_from_resolver(const ResourceResolver& resolver) {
    int loaded = 0;
    if (const auto p = resolver.resolve_image("fishing/cast_bobber_hit.png"); p.has_value()) {
        auto img = load_png_file(*p);
        if (img.ok()) {
            hit_hp_ = make_whiteness_highpass(to_bgr24(img.value.view()).view());
            hit_tpl_scale_ = resolver.resolve_image_scale_factor("fishing/cast_bobber_hit.png");
            ++loaded;
        }
    }
    if (const auto p = resolver.resolve_image("fishing/cast_bobber_miss.png"); p.has_value()) {
        auto img = load_png_file(*p);
        if (img.ok()) {
            miss_hp_ = make_whiteness_highpass(to_bgr24(img.value.view()).view());
            miss_tpl_scale_ = resolver.resolve_image_scale_factor("fishing/cast_bobber_miss.png");
            ++loaded;
        }
    }
    if (loaded == 0) {
        return Result<bool>::failure("未加载到 cast_bobber_hit/miss.png");
    }
    tpl_cache_ = std::make_shared<ScaledTplCache>();
    return Result<bool>::success(true);
}

void BobberDetector::set_templates(const Image& hit_tpl, const Image& miss_tpl) {
    hit_hp_ = hit_tpl.empty() ? Image{} : make_whiteness_highpass(hit_tpl.view());
    miss_hp_ = miss_tpl.empty() ? Image{} : make_whiteness_highpass(miss_tpl.view());
    hit_tpl_scale_ = 1.0;
    miss_tpl_scale_ = 1.0;
    tpl_cache_ = std::make_shared<ScaledTplCache>();
}

BobberState BobberDetector::classify_ring(const ImageView& bgr,
                                          const Point& center,
                                          double scale,
                                          double vertical_scale,
                                          double* out_cov,
                                          int* out_trans,
                                          Point* out_ring_center) {
    const int w = bgr.width();
    const int h = bgr.height();
    const double s = std::max(0.25, scale);
    const double vs = std::clamp(std::isfinite(vertical_scale) ? vertical_scale : 1.0, 0.5, 1.5);

    static const std::array<double, 72> kCos72 = []() {
        std::array<double, 72> arr{};
        for (int i = 0; i < 72; ++i) arr[static_cast<std::size_t>(i)] = std::cos((2.0 * kPi * i) / 72.0);
        return arr;
    }();
    static const std::array<double, 72> kSin72 = []() {
        std::array<double, 72> arr{};
        for (int i = 0; i < 72; ++i) arr[static_cast<std::size_t>(i)] = std::sin((2.0 * kPi * i) / 72.0);
        return arr;
    }();

    auto sample_ring_val = [&](double fx, double fy) -> double {
        const int ix = std::clamp(static_cast<int>(std::lround(fx)), 0, w - 1);
        const int iy = std::clamp(static_cast<int>(std::lround(fy)), 0, h - 1);
        const std::uint8_t* p = bgr.ptr(ix, iy);
        std::uint8_t hh = 0, ss = 0, vv = 0;
        bgr_to_hsv_pixel(p[0], p[1], p[2], hh, ss, vv);
        return std::max(0.0, static_cast<double>(vv) - 0.35 * static_cast<double>(ss));
    };

    bool has_best = false;
    double best_mean_c = -1e9;
    double best_cov = 0.0;
    int best_tr = 72;
    double best_p50 = 0.0;
    Point best_center = center;
    std::array<double, 72> best_contrasts{};
    std::array<double, 72> best_bilateral{};
    std::array<double, 72> best_v_ons{};

    // 真实游戏模板浮标图标位于水面椭圆环心上方 ~8*s*vs px；俯视角下偏心缩短且落点环趋近正圆（ar=0.88~0.96）。
    const double y_offsets[3] = {8.0 * s * vs, 4.0 * s * vs, 0.0};
    constexpr double kRxBases[8] = {42.0, 48.0, 52.0, 56.0, 60.0, 64.0, 68.0, 72.0};
    constexpr double kArBases[7] = {0.48, 0.56, 0.64, 0.72, 0.80, 0.88, 0.96};
    constexpr double kDrOffsets[5] = {-2.0, -1.0, 0.0, 1.0, 2.0};

    std::vector<double> contrasts;
    contrasts.reserve(72);

    for (double y_off : y_offsets) {
        const double cy_ring = static_cast<double>(center.y) + y_off;
        for (double rx_base : kRxBases) {
            const double rx = rx_base * s;
            for (double ar_base : kArBases) {
                const double ar = ar_base * vs;
                const double ry = rx * ar;
                std::uint8_t on[72]{};
                std::array<double, 72> cur_bi{};
                std::array<double, 72> cur_von{};
                contrasts.clear();
                double sum_ct = 0.0;
                int hits = 0;
                for (int i = 0; i < 72; ++i) {
                    const double ca = kCos72[static_cast<std::size_t>(i)];
                    const double sa = kSin72[static_cast<std::size_t>(i)];
                    double v_on = 0.0;
                    for (double dr : kDrOffsets) {
                        const double cur = sample_ring_val(center.x + (rx + dr * s) * ca,
                                                           cy_ring + (ry + dr * s * ar) * sa);
                        if (cur > v_on) v_on = cur;
                    }
                    // 以环内 0.72*rx 纯水面为主局部背景，并额外记录环外 1.24*rx 双翼峰度，
                    // 抑制亮水面反光/波纹填补虚线间隙造成的假实线。
                    const double v_bg = sample_ring_val(center.x + rx * 0.72 * ca,
                                                        cy_ring + ry * 0.72 * sa);
                    const double ox = center.x + rx * 1.24 * ca;
                    const double oy = cy_ring + ry * 1.24 * sa;
                    const double v_out = (ox >= 0.0 && ox < static_cast<double>(w) &&
                                          oy >= 0.0 && oy < static_cast<double>(h))
                                             ? sample_ring_val(ox, oy)
                                             : v_bg;
                    const double ct = v_on - v_bg;
                    contrasts.push_back(ct);
                    cur_bi[static_cast<std::size_t>(i)] = std::min(ct, v_on - v_out);
                    cur_von[static_cast<std::size_t>(i)] = v_on;
                    sum_ct += ct;
                    if (ct >= 32.0 && v_on >= 145.0) {
                        on[i] = 1;
                        ++hits;
                    }
                }
                const double mean_c = sum_ct / 72.0;
                if (!has_best || mean_c > best_mean_c) {
                    int tr = 0;
                    for (int i = 0; i < 72; ++i) {
                        if (on[i] != on[(i + 1) % 72]) ++tr;
                    }
                    has_best = true;
                    best_mean_c = mean_c;
                    best_cov = static_cast<double>(hits) / 72.0;
                    best_tr = tr;
                    best_p50 = median(contrasts);
                    best_center = {center.x, std::clamp(static_cast<int>(std::lround(cy_ring)), 0, h - 1)};
                    for (int i = 0; i < 72; ++i) {
                        best_contrasts[static_cast<std::size_t>(i)] = contrasts[static_cast<std::size_t>(i)];
                        best_bilateral[static_cast<std::size_t>(i)] = cur_bi[static_cast<std::size_t>(i)];
                        best_v_ons[static_cast<std::size_t>(i)] = cur_von[static_cast<std::size_t>(i)];
                    }
                }
            }
        }
    }

    if (out_cov) *out_cov = best_cov;
    if (out_trans) *out_trans = best_tr;
    if (out_ring_center) *out_ring_center = best_center;

    // 环覆盖率或均值对比度不足时视为未确认环（返回 None，交由 AI 兜底或放行红圈检测，绝不强判 Miss/Hit）。
    if (!has_best || best_cov < 0.30 || best_mean_c < 22.0) {
        return BobberState::None;
    }

    // 自适应相对对比度 + 周期性暗隙特征校验：
    // 亮水面/波纹可能抬高虚线间隙绝对亮度（超过固定 32），但虚线亮弧与暗隙之间仍存在显著相对落差与高频周期断口；
    // 实线环即便单侧被浪花/阴影遮挡一段，仍表现为少暗隙段数与长连续亮弧。
    std::array<double, 72> sorted_ct = best_contrasts;
    std::array<double, 72> sorted_bi = best_bilateral;
    std::sort(sorted_ct.begin(), sorted_ct.end());
    std::sort(sorted_bi.begin(), sorted_bi.end());
    const double p85_ct = sorted_ct[61];
    const double p85_bi = sorted_bi[61];
    const double adapt_th = std::max(32.0, 0.45 * p85_ct);
    const double bi_th = (p85_bi >= 40.0) ? std::max(16.0, 0.28 * p85_bi) : -1e9;

    std::uint8_t on_adapt[72]{};
    int adapt_hits = 0;
    for (int i = 0; i < 72; ++i) {
        const auto idx = static_cast<std::size_t>(i);
        if (best_contrasts[idx] >= adapt_th &&
            best_v_ons[idx] >= 145.0 &&
            best_bilateral[idx] >= bi_th) {
            on_adapt[i] = 1;
            ++adapt_hits;
        }
    }
    int adapt_tr = 0;
    for (int i = 0; i < 72; ++i) {
        if (on_adapt[i] != on_adapt[(i + 1) % 72]) ++adapt_tr;
    }
    int longest_adapt_arc = 0;
    int cur_arc = 0;
    for (int i = 0; i < 144; ++i) {
        if (on_adapt[i % 72] != 0) {
            ++cur_arc;
            longest_adapt_arc = std::max(longest_adapt_arc, std::min(72, cur_arc));
        } else {
            cur_arc = 0;
        }
    }
    const int dark_gap_runs = (adapt_hits == 72) ? 0 : ((adapt_hits == 0) ? 1 : (adapt_tr / 2));
    const double adapt_cov = static_cast<double>(adapt_hits) / 72.0;
    const double eff_cov = std::min(best_cov, adapt_cov);
    const int eff_tr = std::max(best_tr, adapt_tr);
    if (out_cov) *out_cov = eff_cov;
    if (out_trans) *out_trans = eff_tr;

    int inner_bright = 0;
    const int r_in = std::max(4, static_cast<int>(std::lround(12.0 * s)));
    for (int y = std::max(0, center.y - r_in); y <= std::min(h - 1, center.y + r_in); ++y) {
        for (int x = std::max(0, center.x - r_in); x <= std::min(w - 1, center.x + r_in); ++x) {
            const std::uint8_t* p = bgr.ptr(x, y);
            std::uint8_t hh = 0, ss = 0, vv = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], hh, ss, vv);
            if (vv >= 200 && ss <= 130) ++inner_bright;
        }
    }
    const double inner_720 = static_cast<double>(inner_bright) / (s * s);

    // 存在高频周期暗隙或最大连续亮弧过短（<110°）时明确判定为虚线 Miss，严禁被中心亮图标误推成 Hit。
    const bool has_dashed_gaps = (eff_tr >= 12) || (dark_gap_runs >= 6) || (longest_adapt_arc < 22);
    if (!has_dashed_gaps &&
        ((eff_cov >= 0.58 && eff_tr <= 10) ||
         (eff_cov >= 0.50 && eff_tr <= 6) ||
         (eff_cov >= 0.45 && eff_tr <= 8 && inner_720 >= 170.0 * vs && best_p50 >= 65.0))) {
        return BobberState::Hit;
    }
    return BobberState::Miss;
}

Image BobberDetector::red_prominence_tophat_13x13(const ImageView& bgr) {
    if (bgr.empty() || bgr.channels() < 3) return {};
    const int w = bgr.width();
    const int h = bgr.height();
    Image red_prom(w, h, 1, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* br = bgr.row(y);
        std::uint8_t* pr = red_prom.row(y);
        for (int x = 0; x < w; ++x) {
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int prom = r - std::max(g, b);
            pr[x] = static_cast<std::uint8_t>(std::clamp(prom, 0, 255));
        }
    }
    // 13x13（radius=6）灰度开运算 = 腐蚀后再膨胀，顶帽 = 原图 - 开运算，
    // 消除大片暖红日落沙滩背景而完整保留 2~4px 细红瞄准环。
    const common::GrayView prom_view{red_prom.data(), w, h, red_prom.stride()};
    const common::GrayBuffer opened = common::open_rect(prom_view, 6);
    Image tophat(w, h, 1, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* pr = red_prom.row(y);
        const std::uint8_t* op = opened.row(y);
        std::uint8_t* dst = tophat.row(y);
        for (int x = 0; x < w; ++x) {
            dst[x] = (pr[x] > op[x]) ? static_cast<std::uint8_t>(pr[x] - op[x]) : 0;
        }
    }
    return tophat;
}

std::optional<BobberHit> BobberDetector::detect_red_land_ring(const ImageView& frame_bgr,
                                                              const CoordMapper& mapper,
                                                              const ReticleClassifierAI* reticle_ai) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return std::nullopt;
    const int hw = std::max(160, frame_bgr.width() / 2);
    const int hh = std::max(90, frame_bgr.height() / 2);
    const Image half = resize(to_bgr24(frame_bgr).view(), hw, hh, InterpMode::Area);
    const Image hsv = bgr_to_hsv(half.view());
    Image hud_valid = build_hud_valid_mask_small(hw, hh, /*bazaar_layout=*/false, &mapper);

    const bool ai_ready = (reticle_ai != nullptr && reticle_ai->ready());
    const double s_ui = std::max(0.25, mapper.scale());
    // 额外屏蔽右侧中下区鱼竿图标/操作按钮带（x >= right-200px, y >= top+270px），
    // 防止鱼竿按钮自带的红白浮漂图标（如 720p (1160,416)）被红圈分支误检为陆地红圈。
    {
        const double hx_scale = static_cast<double>(hw) / static_cast<double>(std::max(1, frame_bgr.width()));
        const double hy_scale = static_cast<double>(hh) / static_cast<double>(std::max(1, frame_bgr.height()));
        const Rect safe_full = mapper.safe_rect();
        const int r_hud_x0 = std::clamp(
            static_cast<int>(std::floor((safe_full.right() - 200.0 * s_ui) * hx_scale)), 0, hw);
        const int r_hud_y0 = std::clamp(
            static_cast<int>(std::floor((safe_full.y + 270.0 * s_ui) * hy_scale)), 0, hh);
        for (int y = r_hud_y0; y < hh; ++y) {
            std::fill_n(hud_valid.row(y) + r_hud_x0, hw - r_hud_x0, std::uint8_t{0});
        }
    }
    const double to_720_x = (static_cast<double>(frame_bgr.width()) / static_cast<double>(hw)) / s_ui;
    const double to_720_y = (static_cast<double>(frame_bgr.height()) / static_cast<double>(hh)) / s_ui;
    const double area_to_720 = to_720_x * to_720_y;
    // 严格复用 mapper.vertical_scale()（20:9/21:9 恒为 1.0，16:10 为 0.9），避免超宽屏下误压 aspect 漏检红圈。
    const double v_scale = std::clamp(mapper.vertical_scale(), 0.5, 1.5);
    const double min_red_px_720 = 90.0 * v_scale;
    // 阴影下 13x13 顶帽叠暗红 HSV 会完整提取红虚线外环与中心红叉（720p 下可达 ~2600px、fill ~0.44），
    // 上限留足余量但仍通过 bw/bh 与 fill<=0.48 严格排除实心红块与大片暖沙。
    const double max_red_px_720 = 3000.0 * v_scale;
    const double min_red_fill = ai_ready ? 0.032 : 0.042;
    const double max_red_fill = 0.48;
    const Image dil_kernel = make_ellipse_kernel(5, 5);

    auto scan_red_mask = [&](const ImageView& red_mask,
                             bool strict_continuity) -> std::optional<BobberHit> {
        const double total_px_720 = static_cast<double>(count_nonzero(red_mask)) * area_to_720;
        if (total_px_720 < min_red_px_720) {
            return std::nullopt;
        }
        std::optional<BobberHit> best_hit;
        const Image dil = dilate_binary(red_mask, dil_kernel.view());
        for (const auto& st : connected_components(dil.view())) {
            const double bw = static_cast<double>(st.w) * to_720_x;
            const double bh = static_cast<double>(st.h) * to_720_y;
            const int px_sub = count_nonzero(red_mask, {st.x, st.y, st.w, st.h});
            const double px_720 = static_cast<double>(px_sub) * area_to_720;
            if (bw > 130.0 || (bh / v_scale) > 115.0 || px_720 > max_red_px_720) {
                continue;
            }
            if (bw < 42.0 || (bh / v_scale) < 32.0) continue;
            const double aspect = (bw * v_scale) / std::max(1.0, bh);
            if (aspect < 0.85 || aspect > 1.68) continue;
            const double fill = static_cast<double>(px_sub) / std::max(1, st.w * st.h);
            if (px_720 < min_red_px_720 || fill < min_red_fill || fill > max_red_fill) continue;

            const double cx = st.x + st.w * 0.5;
            const double cy = st.y + st.h * 0.5;
            const double rx = st.w * 0.43;
            const double ry = st.h * 0.43;
            std::uint8_t ring_on[36]{};
            int ring_hits = 0;
            int mid_hits = 0;
            for (int i = 0; i < 36; ++i) {
                const double ang = (2.0 * kPi * i) / 36.0;
                const double ca = std::cos(ang);
                const double sa = std::sin(ang);
                const int rx_i = std::clamp(static_cast<int>(std::lround(cx + rx * ca)), 0, hw - 1);
                const int ry_i = std::clamp(static_cast<int>(std::lround(cy + ry * sa)), 0, hh - 1);
                bool hit_ring = false;
                for (int dy = -2; dy <= 2 && !hit_ring; ++dy) {
                    const int yy = std::clamp(ry_i + dy, 0, hh - 1);
                    const std::uint8_t* rr = red_mask.row(yy);
                    for (int dx = -2; dx <= 2; ++dx) {
                        const int xx = std::clamp(rx_i + dx, 0, hw - 1);
                        if (rr[xx] != 0) {
                            hit_ring = true;
                            break;
                        }
                    }
                }
                if (hit_ring) {
                    ring_on[i] = 1;
                    ++ring_hits;
                }
                const int mx = std::clamp(static_cast<int>(std::lround(cx + rx * 0.50 * ca)), 0, hw - 1);
                const int my = std::clamp(static_cast<int>(std::lround(cy + ry * 0.50 * sa)), 0, hh - 1);
                if (red_mask.row(my)[mx] != 0) ++mid_hits;
            }

            int transitions = 0;
            int longest_arc = 0;
            int cur_arc = 0;
            for (int i = 0; i < 36; ++i) {
                if (ring_on[i] != ring_on[(i + 1) % 36]) ++transitions;
            }
            for (int i = 0; i < 72; ++i) {
                if (ring_on[i % 36] != 0) {
                    ++cur_arc;
                    longest_arc = std::max(longest_arc, std::min(36, cur_arc));
                } else {
                    cur_arc = 0;
                }
            }

            const int full_cx = static_cast<int>(std::lround(cx * frame_bgr.width() / hw));
            const int full_cy = static_cast<int>(std::lround(cy * frame_bgr.height() / hh));

            if (ai_ready) {
                // 有 ReticleClassifierAI 时常规候选要求 probs[Red] >= 0.65 二次确认（防夕阳暖沙/角色发色误判）；
                // 对黄昏/阴影下低对比度暗红虚线+红叉，仅当几何已满足高完整度闭合红环且 AI 给出明确红色响应
                // （实测阴影真红叉 p_red≈0.37~0.60，而无圈沙滩/发色/图标恒 <=0.025）时允许确认。
                if (ring_hits < 11 || mid_hits > 9) continue;
                auto cls = reticle_ai->classify(frame_bgr, full_cx, full_cy, s_ui, v_scale);
                if (!cls.has_value()) continue;
                double p_red = cls->probs[static_cast<std::size_t>(ReticleClass::Red)];
                const bool strong_ring_geom =
                    (ring_hits >= 24 && mid_hits <= 9 && transitions <= 8 && longest_arc >= 12);
                if (p_red < 0.65 && strong_ring_geom && p_red >= 0.25) {
                    const int up_cy = std::clamp(
                        full_cy - static_cast<int>(std::lround(4.0 * s_ui * v_scale)), 0, frame_bgr.height() - 1);
                    if (const auto cls_up = reticle_ai->classify(frame_bgr, full_cx, up_cy, s_ui, v_scale);
                        cls_up.has_value()) {
                        const double p_red_up = cls_up->probs[static_cast<std::size_t>(ReticleClass::Red)];
                        if (p_red_up > p_red) {
                            cls = cls_up;
                            p_red = p_red_up;
                        }
                    }
                }
                const double p_none = cls->probs[static_cast<std::size_t>(ReticleClass::None)];
                const double p_miss = cls->probs[static_cast<std::size_t>(ReticleClass::Miss)];
                const double p_solid = cls->probs[static_cast<std::size_t>(ReticleClass::Solid)];
                const bool shadow_ring_confirmed =
                    strong_ring_geom && p_red >= 0.35 && p_none < 0.72 && p_red > p_solid && p_red > p_miss;
                if (p_red < 0.65 && !shadow_ring_confirmed) continue;

                BobberHit hit{};
                hit.state = BobberState::Red;
                hit.center = {full_cx, full_cy};
                hit.score = p_red;
                hit.ring_cov = static_cast<double>(ring_hits) / 36.0;
                hit.ring_transitions = transitions;
                hit.ai_used = true;
                hit.ai_label = cls->label;
                hit.ai_confidence = cls->confidence;
                hit.ai_probs = cls->probs;
                if (!best_hit.has_value() || hit.score > best_hit->score) {
                    best_hit = std::move(hit);
                }
                continue;
            }

            const bool ok_ring = strict_continuity
                                     ? (ring_hits >= 18 && mid_hits <= 6 && transitions <= 10 && longest_arc >= 8)
                                     : (ring_hits >= 16 && mid_hits <= 6 && longest_arc >= 8);
            if (ok_ring) {
                BobberHit hit{};
                hit.state = BobberState::Red;
                hit.center = {full_cx, full_cy};
                hit.score = static_cast<double>(ring_hits) / 36.0;
                hit.ring_cov = hit.score;
                hit.ring_transitions = transitions;
                if (!best_hit.has_value() || hit.score > best_hit->score ||
                    (hit.score == best_hit->score && hit.ring_transitions < best_hit->ring_transitions)) {
                    best_hit = std::move(hit);
                }
            }
        }
        return best_hit;
    };

    Image red(hw, hh, 1, 0);
    for (int y = 0; y < hh; ++y) {
        const std::uint8_t* hr = hsv.row(y);
        const std::uint8_t* vr = hud_valid.row(y);
        std::uint8_t* dr = red.row(y);
        for (int x = 0; x < hw; ++x) {
            if (vr[x] == 0) continue;
            const int h = hr[x * 3 + 0], s = hr[x * 3 + 1], v = hr[x * 3 + 2];
            if ((h <= 8 || h >= 172) && s >= 120 && v >= 150) {
                dr[x] = 255;
            }
        }
    }

    if (auto primary = scan_red_mask(red.view(), /*strict_continuity=*/false); primary.has_value()) {
        return primary;
    }

    // 暖夕阳与黄昏/夜晚粉紫沙滩阴影无条件顶帽兜底：主红掩膜未命中时（无论因暖沙过大还是阴影过暗像素不足），
    // 统一启用 13x13 红通道显著度顶帽分离细红虚线+红叉，叠加放宽的暗红 HSV 与 AI / 严格环连续性校验。
    const Image red_th = red_prominence_tophat_13x13(half.view());
    Image red_local(hw, hh, 1, 0);
    for (int y = 0; y < hh; ++y) {
        const std::uint8_t* tr = red_th.row(y);
        const std::uint8_t* hr = hsv.row(y);
        const std::uint8_t* vr = hud_valid.row(y);
        std::uint8_t* dr = red_local.row(y);
        for (int x = 0; x < hw; ++x) {
            if (vr[x] == 0 || tr[x] < 16) continue;
            const int h = hr[x * 3 + 0], s = hr[x * 3 + 1], v = hr[x * 3 + 2];
            if ((h <= 10 || h >= 170) && s >= 75 && v >= 105) {
                dr[x] = 255;
            }
        }
    }
    if (auto fallback = scan_red_mask(red_local.view(), /*strict_continuity=*/true); fallback.has_value()) {
        return fallback;
    }
    return std::nullopt;
}

Rect BobberDetector::full_search_rect(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty()) return {};
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    const double mfw = static_cast<double>(std::max(1, mapper.frame_width()));
    const double mfh = static_cast<double>(std::max(1, mapper.frame_height()));
    const double rx = static_cast<double>(fw) / mfw;
    const double ry = static_cast<double>(fh) / mfh;
    const Rect safe = mapper.safe_rect();
    const double s = std::max(0.25, mapper.scale());

    // 基于 safe_rect 全宽度搜索（保留顶 92*s、底 96*s、左右 24*s 边距），消除 20:9 下 16:9 窄框截断。
    const int x0 = static_cast<int>(std::lround((safe.x + 24.0 * s) * rx));
    const int y0 = static_cast<int>(std::lround((safe.y + 92.0 * s) * ry));
    const int x1 = static_cast<int>(std::lround((safe.right() - 24.0 * s) * rx));
    const int y1 = static_cast<int>(std::lround((safe.bottom() - 96.0 * s) * ry));
    if (x1 > x0 && y1 > y0) {
        const Rect clamped = Rect{x0, y0, x1 - x0, y1 - y0}.clamped(fw, fh);
        if (!clamped.empty()) {
            return clamped;
        }
    }
    const Rect fallback = Rect{
        static_cast<int>(std::lround(safe.x * rx)),
        static_cast<int>(std::lround(safe.y * ry)),
        std::max(1, static_cast<int>(std::lround(safe.w * rx))),
        std::max(1, static_cast<int>(std::lround(safe.h * ry)))
    }.clamped(fw, fh);
    return fallback.empty() ? Rect{0, 0, fw, fh} : fallback;
}

BobberHit BobberDetector::detect(const ImageView& frame_bgr,
                                 const CoordMapper& mapper,
                                 std::optional<Point> predicted_xy,
                                 const ReticleClassifierAI* reticle_ai,
                                 bool use_onnx) const {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return {};

    const ReticleClassifierAI* active_ai =
        use_onnx ? ((reticle_ai != nullptr) ? reticle_ai : reticle_ai_) : nullptr;
    const bool ai_ready = (active_ai != nullptr && active_ai->ready());
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    const double mfw = static_cast<double>(std::max(1, mapper.frame_width()));
    const double mfh = static_cast<double>(std::max(1, mapper.frame_height()));
    const double rx_map = static_cast<double>(fw) / mfw;
    const double ry_map = static_cast<double>(fh) / mfh;
    const double ui_s = std::max(0.25, mapper.scale()) * ry_map;
    const double v_scale = std::clamp(mapper.vertical_scale(), 0.5, 1.5);
    const Rect safe = mapper.safe_rect();

    auto mask_hud_in_crop = [&](Image& hp_crop, const Rect& search, double sx_scale = 1.0, double sy_scale = 1.0) {
        auto zero_frame_rect = [&](int gx0, int gy0, int gx1, int gy1) {
            const int lx0 = std::clamp(static_cast<int>(std::floor((gx0 - search.x) * sx_scale)), 0, hp_crop.width());
            const int ly0 = std::clamp(static_cast<int>(std::floor((gy0 - search.y) * sy_scale)), 0, hp_crop.height());
            const int lx1 = std::clamp(static_cast<int>(std::ceil((gx1 - search.x) * sx_scale)), 0, hp_crop.width());
            const int ly1 = std::clamp(static_cast<int>(std::ceil((gy1 - search.y) * sy_scale)), 0, hp_crop.height());
            if (lx1 <= lx0 || ly1 <= ly0) return;
            for (int y = ly0; y < ly1; ++y) {
                std::fill_n(hp_crop.row(y) + lx0, lx1 - lx0, std::uint8_t{0});
            }
        };
        const double s_raw = std::max(0.25, mapper.scale());
        const int top_y = static_cast<int>(std::lround((safe.y + 90.0 * s_raw) * ry_map));
        const int tl_x = static_cast<int>(std::lround((safe.x + 335.0 * s_raw) * rx_map));
        const int tl_y = static_cast<int>(std::lround((safe.y + 245.0 * s_raw) * ry_map));
        const int bl_x = static_cast<int>(std::lround((safe.x + 390.0 * s_raw) * rx_map));
        const int bl_y = static_cast<int>(std::lround((safe.bottom() - 315.0 * s_raw) * ry_map));
        const int br_x = static_cast<int>(std::lround((safe.right() - 320.0 * s_raw) * rx_map));
        const int br_y = static_cast<int>(std::lround((safe.bottom() - 200.0 * s_raw) * ry_map));
        zero_frame_rect(0, 0, fw, top_y);
        zero_frame_rect(0, 0, tl_x, tl_y);
        zero_frame_rect(0, bl_y, bl_x + 1, fh);
        zero_frame_rect(br_x, br_y, fw, fh);
    };

    // 优先从名义 1.00 尺度由近及远扫描；高分命中直接早退，省去尾部冗余尺度匹配。
    constexpr double kFullScales[6] = {1.00, 0.96, 1.08, 0.88, 1.16, 0.80};
    constexpr double kFastScales[3] = {1.00, 0.96, 1.08};
    constexpr double kMatchEarlyExitScore = 0.80;

    const std::array<std::pair<const Image*, double>, 2> tpl_entries = {{
        {&hit_hp_, hit_tpl_scale_},
        {&miss_hp_, miss_tpl_scale_},
    }};

    auto resolve_scaled_tpl = [&](int tpl_id, const Image& tpl, int tw, int th, bool downscale,
                                  Image& scratch) -> ImageView {
        if (tw == tpl.width() && th == tpl.height()) {
            return tpl.view();
        }
        if (tpl_cache_ != nullptr) {
            {
                std::lock_guard<std::mutex> lk(tpl_cache_->mu);
                for (const auto& e : tpl_cache_->entries) {
                    if (e.tpl_id == tpl_id && e.tw == tw && e.th == th && e.downscale == downscale) {
                        return e.img.view();
                    }
                }
            }
            Image resized = resize(tpl.view(), tw, th, downscale ? InterpMode::Area : InterpMode::Bilinear);
            std::lock_guard<std::mutex> lk(tpl_cache_->mu);
            for (const auto& e : tpl_cache_->entries) {
                if (e.tpl_id == tpl_id && e.tw == tw && e.th == th && e.downscale == downscale) {
                    return e.img.view();
                }
            }
            if (tpl_cache_->entries.size() < 48u) {
                tpl_cache_->entries.push_back(
                    ScaledTplCache::Entry{tpl_id, tw, th, downscale, std::move(resized)});
                return tpl_cache_->entries.back().img.view();
            }
            scratch = std::move(resized);
            return scratch.view();
        }
        scratch = resize(tpl.view(), tw, th, downscale ? InterpMode::Area : InterpMode::Bilinear);
        return scratch.view();
    };

    auto match_fullres_in_crop = [&](const ImageView& hp_view, int ox, int oy, BobberHit& out_best,
                                     bool fast_scales_only) {
        const double* scales = fast_scales_only ? kFastScales : kFullScales;
        const int n_scales = fast_scales_only ? 3 : 6;
        Image scratch;
        for (int si = 0; si < n_scales; ++si) {
            const double sc = scales[si];
            for (int ti = 0; ti < 2; ++ti) {
                const Image* tpl = tpl_entries[static_cast<std::size_t>(ti)].first;
                const double tpl_sc = tpl_entries[static_cast<std::size_t>(ti)].second;
                if (tpl->empty()) continue;
                const double eff_ui = ui_s * tpl_sc;
                const double ratio_x = sc * eff_ui;
                const int tw = std::max(6, static_cast<int>(std::lround(tpl->width() * ratio_x)));
                const int th = std::max(6, static_cast<int>(std::lround(tpl->height() * ratio_x * v_scale)));
                if (tw > hp_view.width() || th > hp_view.height()) continue;
                const ImageView stpl_view = resolve_scaled_tpl(ti, *tpl, tw, th, ratio_x < 1.0, scratch);
                const MatchResult mr = match_template_best(hp_view, stpl_view, MatchMethod::CCoeffNormed);
                if (mr.valid && mr.score > out_best.score) {
                    out_best.score = mr.score;
                    out_best.scale = sc;
                    out_best.center = {ox + static_cast<int>(std::lround(mr.location.x + tw * 0.5)),
                                       oy + static_cast<int>(std::lround(mr.location.y + th * 0.5))};
                }
            }
            if (out_best.score >= kMatchEarlyExitScore) {
                return;
            }
        }
    };

    auto try_white_search = [&](const Rect& search, bool allow_coarse,
                                bool fast_scales_only) -> std::optional<BobberHit> {
        if (search.empty()) return std::nullopt;

        BobberHit cand{};
        const bool coarse = allow_coarse && search.w > 160 && search.h >= 60;
        if (coarse) {
            // 先 2x/3x 降采样再高通（像素量减 4~9x），全分辨率高通仅按需在 2~3 个 76x76 精修窗上运行，
            // 将全屏首帧与红/空帧检测耗时由 ~105ms 压至 ~12ms，同时维持精修段与原路径数值等价。
            const double coarse_div = (search.w > 500) ? 3.0 : 2.0;
            const int work_w = std::max(16, static_cast<int>(std::lround(search.w / coarse_div)));
            const int work_h = std::max(16, static_cast<int>(std::lround(search.h / coarse_div)));
            const Image work_bgr = resize(frame_bgr.subview(search), work_w, work_h, InterpMode::Area);
            Image work_hp = make_whiteness_highpass_sigma(work_bgr.view(), std::max(0.85, 2.5 / coarse_div));
            if (work_hp.empty()) return std::nullopt;
            mask_hud_in_crop(work_hp, search,
                             static_cast<double>(work_w) / static_cast<double>(search.w),
                             static_cast<double>(work_h) / static_cast<double>(search.h));
            struct Peak { double score; int lx; int ly; };
            std::vector<Peak> peaks;
            constexpr double kCoarseFloor = kMatchThreshold - 0.18;
            constexpr double kCoarseScales[3] = {1.00, 0.88, 1.12};
            Image coarse_scratch;
            for (int ti = 0; ti < 2; ++ti) {
                const Image* tpl = tpl_entries[static_cast<std::size_t>(ti)].first;
                const double tpl_sc = tpl_entries[static_cast<std::size_t>(ti)].second;
                if (tpl->empty()) continue;
                const double eff_ui = ui_s * tpl_sc;
                for (double sc : kCoarseScales) {
                    const double ratio_c = sc * eff_ui / coarse_div;
                    const int tw = std::max(6, static_cast<int>(std::lround(tpl->width() * ratio_c)));
                    const int th = std::max(6, static_cast<int>(std::lround(tpl->height() * ratio_c * v_scale)));
                    if (tw > work_hp.width() || th > work_hp.height()) continue;
                    const ImageView stpl_view =
                        resolve_scaled_tpl(ti, *tpl, tw, th, ratio_c < 1.0, coarse_scratch);
                    const MatchResult mr = match_template_best(work_hp.view(), stpl_view, MatchMethod::CCoeffNormed);
                    if (mr.valid && mr.score >= kCoarseFloor) {
                        const int lx = static_cast<int>(std::lround((mr.location.x + tw * 0.5) * coarse_div));
                        const int ly = static_cast<int>(std::lround((mr.location.y + th * 0.5) * coarse_div));
                        peaks.push_back({mr.score, lx, ly});
                    }
                }
            }
            std::sort(peaks.begin(), peaks.end(), [](const Peak& a, const Peak& b) { return a.score > b.score; });
            std::vector<Point> chosen;
            const int min_sep = std::max(16, static_cast<int>(std::lround(28.0 * ui_s)));
            for (const auto& pk : peaks) {
                bool dup = false;
                for (const auto& c : chosen) {
                    if (std::abs(pk.lx - c.x) <= min_sep && std::abs(pk.ly - c.y) <= min_sep) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    chosen.push_back({pk.lx, pk.ly});
                    const std::size_t max_peaks = (search.w <= 480) ? 2u : 3u;
                    if (chosen.size() >= max_peaks) break;
                }
            }
            const int refine_r = std::max(30, static_cast<int>(std::lround(38.0 * ui_s)));
            constexpr int kBlurPad = 8;
            for (const auto& c : chosen) {
                const Rect local_sub = Rect{c.x - refine_r, c.y - refine_r, refine_r * 2, refine_r * 2}
                                           .clamped(search.w, search.h);
                if (local_sub.empty()) continue;
                const Rect sub_abs{search.x + local_sub.x, search.y + local_sub.y, local_sub.w, local_sub.h};
                const Rect padded = Rect{sub_abs.x - kBlurPad, sub_abs.y - kBlurPad,
                                         sub_abs.w + kBlurPad * 2, sub_abs.h + kBlurPad * 2}
                                        .clamped(fw, fh);
                Image sub_hp = make_whiteness_highpass_sigma(frame_bgr.subview(padded), 2.5);
                if (sub_hp.empty()) continue;
                mask_hud_in_crop(sub_hp, padded);
                const Rect inner{sub_abs.x - padded.x, sub_abs.y - padded.y, sub_abs.w, sub_abs.h};
                match_fullres_in_crop(sub_hp.subview(inner), sub_abs.x, sub_abs.y, cand, fast_scales_only);
                if (cand.score >= 0.72) break;
            }
        } else {
            Image crop_hp = make_whiteness_highpass_sigma(frame_bgr.subview(search), 2.5);
            if (crop_hp.empty()) return std::nullopt;
            mask_hud_in_crop(crop_hp, search);
            match_fullres_in_crop(crop_hp.view(), search.x, search.y, cand, fast_scales_only);
        }

        if (cand.score < kMatchThreshold) {
            return std::nullopt;
        }

        Point ring_center = cand.center;
        const BobberState ring_st = classify_ring(frame_bgr, cand.center, cand.scale * ui_s, v_scale,
                                                  &cand.ring_cov, &cand.ring_transitions, &ring_center);
        BobberState resolved = ring_st;

        // 严禁按 best_is_hit_tpl 做 OR 短路（会令中心模板高分的虚线圈误判 Hit 空抛）；
        // 严格融合 classify_ring 与 ReticleClassifierAI。
        const int rcx = cand.center.x;
        const int rcy = std::clamp(
            cand.center.y + static_cast<int>(std::lround(8.0 * ui_s * v_scale)), 0, fh - 1);
        if (ai_ready && (ring_st != BobberState::None || cand.score >= 0.62)) {
            if (const auto cls = active_ai->classify(frame_bgr, rcx, rcy, ui_s, v_scale); cls.has_value()) {
                cand.ai_used = true;
                cand.ai_label = cls->label;
                cand.ai_confidence = cls->confidence;
                cand.ai_probs = cls->probs;
                const double p_none = cls->probs[static_cast<std::size_t>(ReticleClass::None)];
                const double p_miss = cls->probs[static_cast<std::size_t>(ReticleClass::Miss)];
                const double p_solid = cls->probs[static_cast<std::size_t>(ReticleClass::Solid)];
                const double p_red = cls->probs[static_cast<std::size_t>(ReticleClass::Red)];

                if (p_none >= 0.80) {
                    resolved = BobberState::None;
                } else if (ring_st != BobberState::None) {
                    if (p_red >= 0.78) {
                        resolved = BobberState::Red;
                        cand.score = p_red;
                    } else if (p_solid >= 0.72 && p_solid > p_miss) {
                        resolved = BobberState::Hit;
                    } else if (p_miss >= 0.45 ||
                               (cls->label == ReticleClass::Miss && p_solid < 0.50) ||
                               (ring_st == BobberState::Hit && (p_solid < 0.50 || p_miss >= p_solid))) {
                        // AI 判虚线或实线置信显著不足时强制降级 Miss，杜绝灰色地带几何假实线蒙混过关。
                        resolved = BobberState::Miss;
                    }
                } else {
                    // 亮浅水/强反光或俯视池塘低对比度环时的 AI 兜底：
                    // 保持 Hit 实线释放门槛 p_solid >= 0.85 不变，仅适度放宽用于启动闭环推杆的 Miss/Red 准入。
                    if (p_solid >= 0.85) {
                        resolved = BobberState::Hit;
                        cand.ring_cov = p_solid;
                        cand.ring_transitions = 0;
                    } else if (p_miss >= 0.72 && p_none < 0.50) {
                        resolved = BobberState::Miss;
                        cand.ring_cov = p_miss;
                        cand.ring_transitions = 30;
                    } else if (p_red >= 0.70 && p_none < 0.50) {
                        resolved = BobberState::Red;
                        cand.score = p_red;
                        cand.ring_cov = p_red;
                        cand.ring_transitions = 0;
                    } else {
                        resolved = BobberState::None;
                    }
                }
            }
        }

        if (resolved == BobberState::None) {
            return std::nullopt;
        }
        cand.state = resolved;
        cand.center = (ring_st != BobberState::None) ? ring_center : Point{rcx, rcy};
        return cand;
    };

    if (has_templates()) {
        if (predicted_xy.has_value()) {
            // 极速紧框快路径：跟踪与 verify2 期间浮漂帧间位移通常 <=40px，先在 ±58px 紧窗直搜主尺度；
            // 未命中时无缝回退至 380x300 局部粗精搜索与全画面搜索，零召回退化。
            const int tr = static_cast<int>(std::lround(58.0 * ui_s));
            const Rect tight = Rect{predicted_xy->x - tr, predicted_xy->y - tr, tr * 2, tr * 2}.clamped(fw, fh);
            if (auto hit = try_white_search(tight, /*allow_coarse=*/false, /*fast_scales_only=*/true);
                hit.has_value()) {
                return *hit;
            }
            const int rx = static_cast<int>(std::lround(190.0 * ui_s));
            const int ry = static_cast<int>(std::lround(150.0 * ui_s));
            const Rect local = Rect{predicted_xy->x - rx, predicted_xy->y - ry, rx * 2, ry * 2}.clamped(fw, fh);
            if (auto hit = try_white_search(local, /*allow_coarse=*/true, /*fast_scales_only=*/false);
                hit.has_value()) {
                return *hit;
            }
        }
        const Rect full = full_search_rect(frame_bgr, mapper);
        if (auto hit = try_white_search(full, /*allow_coarse=*/true, /*fast_scales_only=*/false); hit.has_value()) {
            return *hit;
        }
    }

    // 白圈未命中或被 AI none>=0.80 否决时，始终放行进入红圈检测分支（避免白圈高分遮蔽陆地红圈）。
    if (const auto red = detect_red_land_ring(frame_bgr, mapper, active_ai); red.has_value()) {
        return *red;
    }
    return {};
}

BobberDetector::CastKnobRedCheck BobberDetector::detect_cast_knob_red_invalid(
    const ImageView& frame_bgr,
    const CoordMapper& mapper,
    std::optional<Point> knob_center_hint) {
    CastKnobRedCheck out{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return out;
    }
    const double s = std::max(0.25, mapper.scale());
    const Point stick_center = mapper.cast_stick_center();
    const Point center = knob_center_hint.value_or(stick_center);
    out.roi_center = center;
    out.threshold_pixels = kCastRedKnobMinPixels720 * s * s;

    // 常驻轻量模型 AimDisc 快速通道：仅在检测锚点位于右下抛竿摇杆盘附近且全图尺寸正常时启用。
    // - 高置信识别为健康蓄力盘 RodAimCharge（>=0.90 且 RodAimRed<0.03）：直接放行免除 ~9 万像素全扫；
    // - 高置信识别为 RodAimRed（>=0.85）：记录 ml_red_invalid，仅在像素扫描亦存在真实红像素（>=80px@720）
    //   的白天半透明漏检灰区兜底提权，严防有效瞄准帧（red_px=0）被 32x32 缩略图暖色背景误判红球。
    const double stick_dist_sq =
        static_cast<double>(center.x - stick_center.x) * static_cast<double>(center.x - stick_center.x) +
        static_cast<double>(center.y - stick_center.y) * static_cast<double>(center.y - stick_center.y);
    const bool near_stick = stick_dist_sq <= (48.0 * s) * (48.0 * s);
    bool ml_red_invalid = false;
    if (near_stick && frame_bgr.width() >= 640 && frame_bgr.height() >= 360) {
        if (const auto pred = HudIconTinyClassifier::classify_slot(frame_bgr, mapper, HudIconSlot::AimDisc);
            pred.has_value()) {
            if (pred->is(HudIconClass::RodAimCharge, 0.90f) &&
                pred->prob(HudIconClass::RodAimRed) < 0.03f) {
                return out;
            }
            if (pred->is(HudIconClass::RodAimRed, 0.85f)) {
                ml_red_invalid = true;
            }
        }
    }

    // 实测全屏拖拽时右下抛竿摇杆红球钳位圆心距 cast_pt 约 112-122px，球体外缘可达 148px；
    // 170*s 扫描半径完整包络外缘红球（537-572px vs 旧 128*s 截半漏检 250-410px），白态噪声仍为 0-4px。
    const double radius = 170.0 * s;
    const double radius_sq = radius * radius;
    const int half = std::max(16, static_cast<int>(std::ceil(radius)));
    const Rect roi = Rect{center.x - half, center.y - half, half * 2 + 1, half * 2 + 1}
                         .clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) {
        return out;
    }

    const int ch = frame_bgr.channels();
    int red_px = 0;
    for (int y = roi.y; y < roi.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        const double dy = static_cast<double>(y - center.y);
        const double dy2 = dy * dy;
        for (int x = roi.x; x < roi.right(); ++x) {
            const double dx = static_cast<double>(x - center.x);
            if (dx * dx + dy2 > radius_sq) {
                continue;
            }
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            const int b = p[0];
            const int g = p[1];
            const int r = p[2];
            // 快速 RGB 门控（全天光照不变）：
            // - 亮背景通道：覆盖白天亮石砖/草地高亮度半透明红球（r>=165, r-g>=65, r-b>=65）；
            // - 暗背景纯红通道：半透明红球叠加在暗蓝夜水/阴影上时实测为 BGR(57,58,106)（占球体 74% 面积），
            //   绝对 R 随背景等比衰减但红度比 R/max(G,B)>=1.60 且纯正红 g-b<=12（排除橙褐木头/暖沙/金环）全天不变。
            const bool bright_red_rgb = (r >= 165 && (r - g) >= 65 && (r - b) >= 65);
            const int max_gb = std::max(g, b);
            const bool dark_crimson_rgb =
                (r >= 95 && (r - g) >= 40 && (r - b) >= 40 &&
                 r * 100 >= max_gb * 160 && (g - b) <= 12);
            if (!bright_red_rgb && !dark_crimson_rgb) {
                continue;
            }
            std::uint8_t hh = 0, ss = 0, vv = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], hh, ss, vv);
            // 实机白天亮石地砖上拖至外圈上沿的半透明实心红球实测为 BGR(117,119,212) (H=0, S=114, V=212)；
            // 夜间暗水面半透明实心红球内部实测为 BGR(57,58,106) (H=0, S=118, V=106)，收紧纯红色相 (H<=5||H>=173) 防橙褐误报。
            if (bright_red_rgb) {
                if ((hh <= 10 || hh >= 170) && ss >= 100 && vv >= 140) {
                    ++red_px;
                }
            } else {
                if ((hh <= 5 || hh >= 173) && ss >= 100 && vv >= 95) {
                    ++red_px;
                }
            }
        }
    }
    out.red_pixels = red_px;
    out.red_pixels_720 = static_cast<double>(red_px) / (s * s);
    out.is_red_invalid = (static_cast<double>(red_px) >= out.threshold_pixels);
    // 双证据门控：仅当 RGB+HSV 已扫出真实边缘红像素（>=80px@720）却因强光半透明未达阈值时，
    // 才由高置信 RodAimRed 兜底提权，杜绝 red_px=0 的正常水面瞄准帧误报红球与 640->640 伪死锁。
    if (ml_red_invalid && !out.is_red_invalid && out.red_pixels_720 >= 80.0) {
        const double floor_720 = std::max(520.0, kCastRedKnobMinPixels720 + 120.0);
        out.red_pixels_720 = std::max(out.red_pixels_720, floor_720);
        out.red_pixels = std::max(out.red_pixels, static_cast<int>(std::lround(out.red_pixels_720 * s * s)));
        out.is_red_invalid = true;
    }
    return out;
}

} // namespace petit
