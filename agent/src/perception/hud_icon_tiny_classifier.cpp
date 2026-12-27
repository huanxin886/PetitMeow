#include "petit/hud_icon_tiny_classifier.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define PETIT_HUD_SIMD_NEON 1
#define PETIT_HUD_SIMD_SSE2 0
#elif defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
#include <xmmintrin.h>
#define PETIT_HUD_SIMD_NEON 0
#define PETIT_HUD_SIMD_SSE2 1
#else
#define PETIT_HUD_SIMD_NEON 0
#define PETIT_HUD_SIMD_SSE2 0
#endif

namespace petit {
namespace {

#include "hud_icon_tiny_weights.inc"

constexpr float kInv255 = 1.0f / 255.0f;

#if PETIT_HUD_SIMD_NEON
using F4 = float32x4_t;
inline F4 f4_load(const float* p) noexcept { return vld1q_f32(p); }
inline void f4_store(float* p, F4 v) noexcept { vst1q_f32(p, v); }
inline F4 f4_splat(float x) noexcept { return vdupq_n_f32(x); }
inline F4 f4_fmadd(F4 a, F4 b, F4 c) noexcept { return vfmaq_f32(c, a, b); }
inline F4 f4_max0(F4 v) noexcept { return vmaxq_f32(v, vdupq_n_f32(0.0f)); }
inline F4 f4_max(F4 a, F4 b) noexcept { return vmaxq_f32(a, b); }
#elif PETIT_HUD_SIMD_SSE2
using F4 = __m128;
inline F4 f4_load(const float* p) noexcept { return _mm_loadu_ps(p); }
inline void f4_store(float* p, F4 v) noexcept { _mm_storeu_ps(p, v); }
inline F4 f4_splat(float x) noexcept { return _mm_set1_ps(x); }
inline F4 f4_fmadd(F4 a, F4 b, F4 c) noexcept { return _mm_add_ps(_mm_mul_ps(a, b), c); }
inline F4 f4_max0(F4 v) noexcept { return _mm_max_ps(v, _mm_setzero_ps()); }
inline F4 f4_max(F4 a, F4 b) noexcept { return _mm_max_ps(a, b); }
#endif

template <int CO>
inline void fma_vec(float* __restrict acc, float s, const float* __restrict w) noexcept {
#if PETIT_HUD_SIMD_NEON || PETIT_HUD_SIMD_SSE2
    const F4 vs = f4_splat(s);
    for (int c = 0; c < CO; c += 4) {
        f4_store(acc + c, f4_fmadd(vs, f4_load(w + c), f4_load(acc + c)));
    }
#else
    for (int c = 0; c < CO; ++c) {
        acc[c] += s * w[c];
    }
#endif
}

template <int CO>
inline void store_relu_vec(float* __restrict dst, const float* __restrict acc) noexcept {
#if PETIT_HUD_SIMD_NEON || PETIT_HUD_SIMD_SSE2
    for (int c = 0; c < CO; c += 4) {
        f4_store(dst + c, f4_max0(f4_load(acc + c)));
    }
#else
    for (int c = 0; c < CO; ++c) {
        dst[c] = acc[c] > 0.0f ? acc[c] : 0.0f;
    }
#endif
}

// 首次调用一次性将静态只读 INT8 权重反量化至连续 FP32 布局，后续前向纯只读零锁零堆分配。
struct UnpackedHudWeights {
    alignas(32) float c0[9 * 3 * 24];
    alignas(32) float c1[9 * 24 * 40];
    alignas(32) float c2[9 * 40 * 64];
    alignas(32) float c3[9 * 64 * 80];
    alignas(32) float fc[80 * 25];
};

const UnpackedHudWeights& get_unpacked_weights() noexcept {
    static UnpackedHudWeights w{};
    static std::once_flag flag;
    std::call_once(flag, [&]() {
        auto unpack = [](const std::int8_t* src, float scale, float* dst, std::size_t n) noexcept {
            for (std::size_t i = 0; i < n; ++i) {
                dst[i] = static_cast<float>(src[i]) * scale;
            }
        };
        unpack(kHudC0W, kHudC0WScale, w.c0, sizeof(kHudC0W));
        unpack(kHudC1W, kHudC1WScale, w.c1, sizeof(kHudC1W));
        unpack(kHudC2W, kHudC2WScale, w.c2, sizeof(kHudC2W));
        unpack(kHudC3W, kHudC3WScale, w.c3, sizeof(kHudC3W));
        unpack(kHudFcW, kHudFcWScale, w.fc, sizeof(kHudFcW));
    });
    return w;
}

template <int CI, int CO>
void conv3x3_s1_relu(const float* __restrict in,
                     int H,
                     const float* __restrict Wkc,
                     const float* __restrict bias,
                     float* __restrict out) noexcept {
    for (int oy = 0; oy < H; ++oy) {
        for (int ox = 0; ox < H; ++ox) {
            alignas(16) float acc[CO];
            std::memcpy(acc, bias, sizeof(acc));
            for (int ky = 0; ky < 3; ++ky) {
                const int iy = oy + ky - 1;
                if (iy < 0 || iy >= H) continue;
                for (int kx = 0; kx < 3; ++kx) {
                    const int ix = ox + kx - 1;
                    if (ix < 0 || ix >= H) continue;
                    const float* __restrict sp = in + (iy * H + ix) * CI;
                    const float* __restrict wb = Wkc + ((ky * 3 + kx) * CI) * CO;
                    for (int ic = 0; ic < CI; ++ic) {
                        fma_vec<CO>(acc, sp[ic], wb + ic * CO);
                    }
                }
            }
            store_relu_vec<CO>(out + (oy * H + ox) * CO, acc);
        }
    }
}

template <int C>
void maxpool2x2(const float* __restrict in, int H, float* __restrict out) noexcept {
    const int OH = H / 2;
    for (int oy = 0; oy < OH; ++oy) {
        const float* __restrict r0 = in + (oy * 2 + 0) * H * C;
        const float* __restrict r1 = in + (oy * 2 + 1) * H * C;
        for (int ox = 0; ox < OH; ++ox) {
            const float* __restrict p00 = r0 + (ox * 2 + 0) * C;
            const float* __restrict p01 = r0 + (ox * 2 + 1) * C;
            const float* __restrict p10 = r1 + (ox * 2 + 0) * C;
            const float* __restrict p11 = r1 + (ox * 2 + 1) * C;
            float* __restrict dst = out + (oy * OH + ox) * C;
#if PETIT_HUD_SIMD_NEON || PETIT_HUD_SIMD_SSE2
            for (int c = 0; c < C; c += 4) {
                const F4 m0 = f4_max(f4_load(p00 + c), f4_load(p01 + c));
                const F4 m1 = f4_max(f4_load(p10 + c), f4_load(p11 + c));
                f4_store(dst + c, f4_max(m0, m1));
            }
#else
            for (int c = 0; c < C; ++c) {
                dst[c] = std::max(std::max(p00[c], p01[c]), std::max(p10[c], p11[c]));
            }
#endif
        }
    }
}

// 线程局部零堆分配工作区（总计约 90 KB，避免挤压 Android 1 MB 线程栈）。
struct HudTlsScratch {
    alignas(32) std::uint8_t rgb32[32 * 32 * 3];
    alignas(32) float b16_24[16 * 16 * 24];
    alignas(32) float b16_40[16 * 16 * 40];
    alignas(32) float b8_40[8 * 8 * 40];
    alignas(32) float b8_64[8 * 8 * 64];
    alignas(32) float b4_64[4 * 4 * 64];
    alignas(32) float b4_80[4 * 4 * 80];
};

HudTlsScratch& tls_hud_scratch() noexcept {
    static thread_local HudTlsScratch sc;
    return sc;
}

// 精确盒式面积重采样（等价于 Pillow BOX / OpenCV INTER_AREA），同时完成 BGR/BGRA -> RGB24 转换。
void extract_and_resize_area_rgb32(const ImageView& frame,
                                   const Rect& roi,
                                   std::uint8_t* __restrict out_rgb32) noexcept {
    const int ch = frame.channels();
    const double sx = static_cast<double>(roi.w) / 32.0;
    const double sy = static_cast<double>(roi.h) / 32.0;

    for (int dy = 0; dy < 32; ++dy) {
        const double fy0 = static_cast<double>(dy) * sy;
        const double fy1 = static_cast<double>(dy + 1) * sy;
        const int iy0 = std::max(0, static_cast<int>(std::floor(fy0)));
        const int iy1 = std::min(roi.h - 1, static_cast<int>(std::ceil(fy1)) - 1);
        const int iy_end = std::max(iy0, iy1);

        for (int dx = 0; dx < 32; ++dx) {
            const double fx0 = static_cast<double>(dx) * sx;
            const double fx1 = static_cast<double>(dx + 1) * sx;
            const int ix0 = std::max(0, static_cast<int>(std::floor(fx0)));
            const int ix1 = std::min(roi.w - 1, static_cast<int>(std::ceil(fx1)) - 1);
            const int ix_end = std::max(ix0, ix1);

            double sum_r = 0.0;
            double sum_g = 0.0;
            double sum_b = 0.0;
            double w_sum = 0.0;
            for (int y = iy0; y <= iy_end; ++y) {
                const double wy = std::max(0.0, std::min(fy1, static_cast<double>(y + 1)) -
                                                    std::max(fy0, static_cast<double>(y)));
                const double eff_wy = (wy > 0.0) ? wy : 1.0;
                const std::uint8_t* row = frame.row(roi.y + y);
                for (int x = ix0; x <= ix_end; ++x) {
                    const double wx = std::max(0.0, std::min(fx1, static_cast<double>(x + 1)) -
                                                        std::max(fx0, static_cast<double>(x)));
                    const double eff_wx = (wx > 0.0) ? wx : 1.0;
                    const double wt = eff_wy * eff_wx;
                    const std::uint8_t* p =
                        row + static_cast<std::size_t>(roi.x + x) * static_cast<std::size_t>(ch);
                    sum_b += static_cast<double>(p[0]) * wt;
                    sum_g += static_cast<double>(p[1]) * wt;
                    sum_r += static_cast<double>(p[2]) * wt;
                    w_sum += wt;
                }
            }
            const double inv = (w_sum > 1e-9) ? (1.0 / w_sum) : 1.0;
            std::uint8_t* dst = out_rgb32 + (dy * 32 + dx) * 3;
            dst[0] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(sum_r * inv)), 0, 255));
            dst[1] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(sum_g * inv)), 0, 255));
            dst[2] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(sum_b * inv)), 0, 255));
        }
    }
}

void run_forward_rgb32(const std::uint8_t* __restrict rgb32,
                       HudTlsScratch& sc,
                       float out25[25]) noexcept {
    const UnpackedHudWeights& W = get_unpacked_weights();

    // Conv0: 32x32x3 -> stride 2, pad 1 -> 16x16x24 + ReLU
    for (int oy = 0; oy < 16; ++oy) {
        const int iy0 = oy * 2 - 1;
        for (int ox = 0; ox < 16; ++ox) {
            const int ix0 = ox * 2 - 1;
            alignas(16) float acc[24];
            std::memcpy(acc, kHudC0B, sizeof(acc));
            for (int ky = 0; ky < 3; ++ky) {
                const int iy = iy0 + ky;
                if (iy < 0 || iy >= 32) continue;
                const std::uint8_t* __restrict srow = rgb32 + iy * 32 * 3;
                for (int kx = 0; kx < 3; ++kx) {
                    const int ix = ix0 + kx;
                    if (ix < 0 || ix >= 32) continue;
                    const std::uint8_t* __restrict sp = srow + ix * 3;
                    const float r = static_cast<float>(sp[0]) * kInv255;
                    const float g = static_cast<float>(sp[1]) * kInv255;
                    const float b = static_cast<float>(sp[2]) * kInv255;
                    const float* __restrict wb = W.c0 + ((ky * 3 + kx) * 3) * 24;
                    fma_vec<24>(acc, r, wb);
                    fma_vec<24>(acc, g, wb + 24);
                    fma_vec<24>(acc, b, wb + 48);
                }
            }
            store_relu_vec<24>(sc.b16_24 + (oy * 16 + ox) * 24, acc);
        }
    }

    conv3x3_s1_relu<24, 40>(sc.b16_24, 16, W.c1, kHudC1B, sc.b16_40);
    maxpool2x2<40>(sc.b16_40, 16, sc.b8_40);
    conv3x3_s1_relu<40, 64>(sc.b8_40, 8, W.c2, kHudC2B, sc.b8_64);
    maxpool2x2<64>(sc.b8_64, 8, sc.b4_64);
    conv3x3_s1_relu<64, 80>(sc.b4_64, 4, W.c3, kHudC3B, sc.b4_80);

    // GAP over 4x4 = 16 spatial cells
    alignas(16) float gap[80] = {};
    for (int p = 0; p < 16; ++p) {
        const float* __restrict sp = sc.b4_80 + p * 80;
        for (int c = 0; c < 80; ++c) {
            gap[c] += sp[c];
        }
    }
    for (int c = 0; c < 80; ++c) {
        gap[c] *= (1.0f / 16.0f);
    }

    std::memcpy(out25, kHudFcB, 25 * sizeof(float));
    for (int c = 0; c < 80; ++c) {
        const float v = gap[c];
        const float* __restrict wr = W.fc + c * 25;
        for (int o = 0; o < 25; ++o) {
            out25[o] += v * wr[o];
        }
    }
}

std::optional<HudIconPrediction> decode_logits(const float logits[25]) noexcept {
    float max_v = logits[0];
    for (int i = 0; i < 25; ++i) {
        if (!std::isfinite(logits[i])) return std::nullopt;
        if (logits[i] > max_v) max_v = logits[i];
    }
    HudIconPrediction pred{};
    float sum = 0.0f;
    for (int i = 0; i < 25; ++i) {
        pred.logits[static_cast<std::size_t>(i)] = logits[i];
        const float e = std::exp(logits[i] - max_v);
        pred.probs[static_cast<std::size_t>(i)] = e;
        sum += e;
    }
    if (!(sum > 0.0f) || !std::isfinite(sum)) return std::nullopt;
    const float inv = 1.0f / sum;
    int best_i = 0;
    float best_p = -1.0f;
    for (int i = 0; i < 25; ++i) {
        pred.probs[static_cast<std::size_t>(i)] *= inv;
        if (pred.probs[static_cast<std::size_t>(i)] > best_p) {
            best_p = pred.probs[static_cast<std::size_t>(i)];
            best_i = i;
        }
    }
    pred.label = static_cast<HudIconClass>(best_i);
    pred.confidence = best_p;
    return pred;
}

Rect centered_square_clamped(int w, int h, double cx, double cy, double rad) noexcept {
    const int x0 = std::max(0, static_cast<int>(std::lround(cx - rad)));
    const int y0 = std::max(0, static_cast<int>(std::lround(cy - rad)));
    const int x1 = std::min(w, static_cast<int>(std::lround(cx + rad)));
    const int y1 = std::min(h, static_cast<int>(std::lround(cy + rad)));
    if (x1 <= x0 || y1 <= y0) return Rect{};
    return Rect{x0, y0, x1 - x0, y1 - y0};
}

double top_bar_scale(const ImageView& frame) noexcept {
    return std::min(static_cast<double>(frame.width()) / 1280.0,
                    static_cast<double>(frame.height()) / 720.0);
}

} // namespace

std::size_t HudIconTinyClassifier::static_weight_bytes() noexcept {
    return kHudStaticWeightBytes;
}

void HudIconTinyClassifier::warmup() noexcept {
    (void)get_unpacked_weights();
}

std::string_view HudIconTinyClassifier::class_name(HudIconClass cls) noexcept {
    static constexpr std::array<std::string_view, kNumClasses> kNames = {
        "bg_empty",
        "rod_cast_normal",
        "rod_bite_yellow",
        "rod_reel_wheel",
        "rod_aim_charge",
        "rod_aim_red",
        "tongs_btn",
        "axe_btn",
        "net_btn",
        "shovel_btn",
        "watering_btn",
        "terrain_btn",
        "hand_interact",
        "sprint_btn",
        "jump_btn",
        "wheel_rod_badge",
        "top_phone",
        "top_online",
        "top_backpack",
        "top_planet_build",
        "top_luomi_footprint",
        "top_starbay",
        "top_starboat",
        "top_activity",
        "ui_close_btn",
    };
    const auto idx = static_cast<std::size_t>(cls);
    return idx < kNumClasses ? kNames[idx] : "unknown";
}

std::optional<HudIconPrediction> HudIconTinyClassifier::classify_rgb32(
    const std::uint8_t* rgb32) noexcept {
    if (rgb32 == nullptr) return std::nullopt;
    HudTlsScratch& sc = tls_hud_scratch();
    float logits[25];
    run_forward_rgb32(rgb32, sc, logits);
    return decode_logits(logits);
}

std::optional<HudIconPrediction> HudIconTinyClassifier::classify_rect_bgr(
    const ImageView& bgr_frame,
    const Rect& roi) noexcept {
    if (bgr_frame.empty() || (bgr_frame.channels() != 3 && bgr_frame.channels() != 4)) {
        return std::nullopt;
    }
    const Rect clamped = roi.clamped(bgr_frame.width(), bgr_frame.height());
    if (clamped.w < 4 || clamped.h < 4) {
        return std::nullopt;
    }
    HudTlsScratch& sc = tls_hud_scratch();
    extract_and_resize_area_rgb32(bgr_frame, clamped, sc.rgb32);
    // 零对比度纯单色物理防线：纯黑/纯白/均匀过渡帧物理上不可能包含任何 UI 图标，直接返回高置信 BgEmpty。
    std::uint8_t min_v = 255;
    std::uint8_t max_v = 0;
    for (std::size_t i = 0; i < sizeof(sc.rgb32); ++i) {
        if (sc.rgb32[i] < min_v) min_v = sc.rgb32[i];
        if (sc.rgb32[i] > max_v) max_v = sc.rgb32[i];
    }
    if (static_cast<int>(max_v) - static_cast<int>(min_v) < 18) {
        HudIconPrediction flat{};
        flat.label = HudIconClass::BgEmpty;
        flat.confidence = 1.0f;
        flat.probs[0] = 1.0f;
        return flat;
    }
    float logits[25];
    run_forward_rgb32(sc.rgb32, sc, logits);
    return decode_logits(logits);
}

Rect HudIconTinyClassifier::slot_roi(const ImageView& bgr_frame,
                                     const CoordMapper& mapper,
                                     HudIconSlot slot) noexcept {
    if (bgr_frame.empty()) return Rect{};
    const int w = bgr_frame.width();
    const int h = bgr_frame.height();
    const double s = std::max(0.25, mapper.scale());
    const double ts = std::max(0.25, top_bar_scale(bgr_frame));

    switch (slot) {
    case HudIconSlot::CastButton: {
        const Point c = mapper.point("cast_button");
        return centered_square_clamped(w, h, static_cast<double>(c.x), static_cast<double>(c.y), 90.0 * s);
    }
    case HudIconSlot::AimDisc: {
        const Point c = mapper.point("cast_stick_center");
        return centered_square_clamped(w, h, static_cast<double>(c.x), static_cast<double>(c.y), 156.0 * s);
    }
    case HudIconSlot::ToolWheel: {
        const Point c = mapper.bottom_anchored_point("tool_wheel");
        return centered_square_clamped(w, h, static_cast<double>(c.x), static_cast<double>(c.y), 52.0 * s);
    }
    case HudIconSlot::SprintButton: {
        const Point c = mapper.point("sprint_button");
        return centered_square_clamped(w, h, static_cast<double>(c.x), static_cast<double>(c.y), 52.0 * s);
    }
    case HudIconSlot::JumpButton: {
        const Point c = mapper.point("jump_button");
        return centered_square_clamped(w, h, static_cast<double>(c.x), static_cast<double>(c.y), 64.0 * s);
    }
    case HudIconSlot::TopPhone:
        return centered_square_clamped(w, h, 61.0 * ts, 48.0 * ts, 35.0 * ts);
    case HudIconSlot::TopOnline:
        return centered_square_clamped(w, h, 143.0 * ts, 49.0 * ts, 35.0 * ts);
    case HudIconSlot::TopBackpack:
        return centered_square_clamped(w, h, static_cast<double>(w) - 53.0 * ts, 49.0 * ts, 35.0 * ts);
    }
    return Rect{};
}

std::optional<HudIconPrediction> HudIconTinyClassifier::classify_slot(
    const ImageView& bgr_frame,
    const CoordMapper& mapper,
    HudIconSlot slot) noexcept {
    const Rect r = slot_roi(bgr_frame, mapper, slot);
    if (r.empty()) return std::nullopt;
    return classify_rect_bgr(bgr_frame, r);
}

HudFishingSnapshot HudIconTinyClassifier::probe_fishing_hud(
    const ImageView& bgr_frame,
    const CoordMapper& mapper) noexcept {
    HudFishingSnapshot snap{};
    if (bgr_frame.empty() || (bgr_frame.channels() != 3 && bgr_frame.channels() != 4) ||
        bgr_frame.width() < 320 || bgr_frame.height() < 240) {
        return snap;
    }
    const auto c = classify_slot(bgr_frame, mapper, HudIconSlot::CastButton);
    const auto w = classify_slot(bgr_frame, mapper, HudIconSlot::ToolWheel);
    const auto sp = classify_slot(bgr_frame, mapper, HudIconSlot::SprintButton);
    if (!c.has_value() || !w.has_value() || !sp.has_value()) {
        return snap;
    }
    snap.valid = true;
    snap.cast = *c;
    snap.wheel = *w;
    snap.sprint = *sp;
    return snap;
}

std::optional<Point> HudIconTinyClassifier::scan_top_bar_icon(
    const ImageView& bgr_frame,
    const CoordMapper& mapper,
    HudIconClass target,
    float min_conf,
    HudIconPrediction* out_pred) noexcept {
    if (bgr_frame.empty() || (bgr_frame.channels() != 3 && bgr_frame.channels() != 4) ||
        bgr_frame.width() < 320 || bgr_frame.height() < 240) {
        return std::nullopt;
    }
    (void)mapper;
    const int w = bgr_frame.width();
    const int h = bgr_frame.height();
    const double ts = std::max(0.25, top_bar_scale(bgr_frame));

    auto eval_center = [&](double cx, double cy, double rad) noexcept -> std::optional<HudIconPrediction> {
        const Rect r = centered_square_clamped(w, h, cx, cy, rad);
        if (r.empty()) return std::nullopt;
        return classify_rect_bgr(bgr_frame, r);
    };

    if (target == HudIconClass::TopPhone || target == HudIconClass::TopOnline) {
        const double cx = (target == HudIconClass::TopPhone ? 61.0 : 143.0) * ts;
        const double cy = (target == HudIconClass::TopPhone ? 48.0 : 49.0) * ts;
        const auto pred = eval_center(cx, cy, 35.0 * ts);
        if (pred.has_value() && pred->is(target, min_conf)) {
            if (out_pred != nullptr) *out_pred = *pred;
            return Point{static_cast<int>(std::lround(cx)), static_cast<int>(std::lround(cy))};
        }
        return std::nullopt;
    }

    if (target == HudIconClass::UiCloseBtn) {
        // 关闭按钮存在两类真实尺度：
        // 1) 地图/种植/拍照暗底大圆白 X（约 64px，TR -68/-53, +50, r=35）；
        // 2) 背包/好友/总结页浅底深棕小 X（约 26-28px，TR -66/-56, +49, r=23）。
        struct CloseCand {
            double dx720;
            double dy720;
            double rad720;
        };
        static constexpr std::array<CloseCand, 5> kCloseCands = {{
            {-68.0, 50.0, 35.0},
            {-53.0, 49.0, 35.0},
            {-66.0, 34.0, 19.0},
            {-56.0, 34.0, 19.0},
            {-66.0, 49.0, 22.0},
        }};
        float best_conf = min_conf;
        std::optional<Point> best_pt;
        HudIconPrediction best_pred{};
        for (const auto& c : kCloseCands) {
            const double cx = static_cast<double>(w) + c.dx720 * ts;
            const double cy = c.dy720 * ts;
            const auto pred = eval_center(cx, cy, c.rad720 * ts);
            if (pred.has_value() && pred->label == target && pred->confidence >= best_conf) {
                best_conf = pred->confidence;
                best_pred = *pred;
                best_pt = Point{static_cast<int>(std::lround(cx)), static_cast<int>(std::lround(cy))};
            }
        }
        if (best_pt.has_value() && out_pred != nullptr) {
            *out_pred = best_pred;
        }
        return best_pt;
    }

    // 顶部右侧标准 6 槽按 82.5px 步进扫描（自动兼容未解锁星球建设右移 1 格及进屋右移 2 格场景）。
    static constexpr std::array<double, 6> kTopRightDx720 = {-53.0, -136.0, -219.0, -302.0, -384.0, -467.0};
    const double rad = 35.0 * ts;
    float best_conf = min_conf;
    std::optional<Point> best_pt;
    HudIconPrediction best_pred{};

    for (std::size_t i = 0; i < kTopRightDx720.size(); ++i) {
        const double cx = static_cast<double>(w) + kTopRightDx720[i] * ts;
        const double cy = 49.0 * ts;
        const auto pred = eval_center(cx, cy, rad);
        if (pred.has_value() && pred->label == target && pred->confidence >= best_conf) {
            best_conf = pred->confidence;
            best_pred = *pred;
            best_pt = Point{static_cast<int>(std::lround(cx)), static_cast<int>(std::lround(cy))};
        }
    }
    if (best_pt.has_value() && out_pred != nullptr) {
        *out_pred = best_pred;
    }
    return best_pt;
}

} // namespace petit
