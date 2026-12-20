#include "petit/coastal_ai.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <numeric>
#include <set>
#include <system_error>
#include <utility>

#include "petit/ort_fish_engine.hpp"

namespace petit {

namespace {

constexpr float kInv255 = 1.0f / 255.0f;
constexpr float kLetterboxPadFloat = 114.0f * kInv255;

// 将 BGR/BGRA 紧凑图像按 RGB 顺序写入 NCHW float32 张量，像素缩放到 [0, 1]。
std::vector<float> pack_bgr_to_nchw_rgb_float(const ImageView& img) {
    if (img.empty() || img.channels() < 3) {
        return {};
    }
    const int w = img.width();
    const int h = img.height();
    const int c = img.channels();
    const std::size_t plane = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<float> tensor(3u * plane, 0.0f);
    float* dst_r = tensor.data();
    float* dst_g = dst_r + plane;
    float* dst_b = dst_g + plane;

    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = img.row(y);
        const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(c);
            const std::size_t idx = row_off + static_cast<std::size_t>(x);
            dst_r[idx] = static_cast<float>(p[2]) * kInv255;
            dst_g[idx] = static_cast<float>(p[1]) * kInv255;
            dst_b[idx] = static_cast<float>(p[0]) * kInv255;
        }
    }
    return tensor;
}

double box_area(const FishDetBox& b) noexcept {
    const double w = b.x2 - b.x1;
    const double h = b.y2 - b.y1;
    return (w > 0.0 && h > 0.0) ? (w * h) : 0.0;
}

double compute_iou(const FishDetBox& a, const FishDetBox& b) noexcept {
    const double ix0 = std::max(a.x1, b.x1);
    const double iy0 = std::max(a.y1, b.y1);
    const double ix1 = std::min(a.x2, b.x2);
    const double iy1 = std::min(a.y2, b.y2);
    const double iw = std::max(0.0, ix1 - ix0);
    const double ih = std::max(0.0, iy1 - iy0);
    const double inter = iw * ih;
    const double denom = box_area(a) + box_area(b) - inter;
    return (denom > 1e-12) ? (inter / denom) : 0.0;
}

} // namespace

// ============================================================================
// ReticleClassifierAI
// ============================================================================

const char* reticle_class_to_string(ReticleClass cls) noexcept {
    switch (cls) {
    case ReticleClass::None: return "none";
    case ReticleClass::Miss: return "miss";
    case ReticleClass::Solid: return "solid";
    case ReticleClass::Red: return "red";
    default: return "none";
    }
}

bool ReticleClassifierAI::load(const std::filesystem::path& model_path,
                               int intra_threads,
                               std::string* err_out) {
    return session_.load(model_path, intra_threads, err_out);
}

Image ReticleClassifierAI::extract_crop_replicate(const ImageView& bgr_frame,
                                                  int cx,
                                                  int cy,
                                                  double ui_scale,
                                                  double vertical_scale) {
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return {};
    }
    const int w = bgr_frame.width();
    const int h = bgr_frame.height();
    if (w < 32 || h < 32) {
        return {};
    }

    const double u_scale = (std::isfinite(ui_scale) && ui_scale > 0.0) ? ui_scale : 1.0;
    const double v_scale = std::clamp(std::isfinite(vertical_scale) ? vertical_scale : 1.0, 0.5, 1.5);
    const int crop_w = std::max(32, static_cast<int>(std::lround(static_cast<double>(kBaseCropW) * u_scale)));
    const int crop_h = std::max(32, static_cast<int>(std::lround(static_cast<double>(kBaseCropH) * u_scale * v_scale)));

    const int hw = crop_w / 2;
    const int hh = crop_h / 2;
    const int x0 = cx - hw;
    const int y0 = cy - hh;
    const int x1 = x0 + crop_w;
    const int y1 = y0 + crop_h;

    // 裁剪窗口与原图无交集时直接返回空，不凭空构造全边复制图。
    if (x1 <= 0 || x0 >= w || y1 <= 0 || y0 >= h) {
        return {};
    }

    Image crop(crop_w, crop_h, PixelFormat::BGR24);
    const int sc = bgr_frame.channels();
    for (int dy = 0; dy < crop_h; ++dy) {
        const int sy = std::clamp(y0 + dy, 0, h - 1);
        const std::uint8_t* srow = bgr_frame.row(sy);
        std::uint8_t* drow = crop.row(dy);
        for (int dx = 0; dx < crop_w; ++dx) {
            const int sx = std::clamp(x0 + dx, 0, w - 1);
            const std::uint8_t* sp = srow + static_cast<std::size_t>(sx) * static_cast<std::size_t>(sc);
            std::uint8_t* dp = drow + static_cast<std::size_t>(dx) * 3u;
            dp[0] = sp[0];
            dp[1] = sp[1];
            dp[2] = sp[2];
        }
    }
    return crop;
}

std::vector<float> ReticleClassifierAI::preprocess_crop(const ImageView& bgr_frame,
                                                        int cx,
                                                        int cy,
                                                        double ui_scale,
                                                        double vertical_scale) {
    const Image crop = extract_crop_replicate(bgr_frame, cx, cy, ui_scale, vertical_scale);
    if (crop.empty()) {
        return {};
    }
    const Image resized = resize(crop.view(), kInputSize, kInputSize, InterpMode::Area);
    if (resized.empty()) {
        return {};
    }
    return pack_bgr_to_nchw_rgb_float(resized.view());
}

std::optional<ReticleClassification> ReticleClassifierAI::decode_logits(const float* logits, std::size_t count) {
    if (logits == nullptr || count < 4u) {
        return std::nullopt;
    }
    double vals[4];
    for (int i = 0; i < 4; ++i) {
        vals[i] = static_cast<double>(logits[i]);
        if (!std::isfinite(vals[i])) {
            return std::nullopt;
        }
    }
    const double max_v = std::max({vals[0], vals[1], vals[2], vals[3]});
    double exps[4];
    double sum = 0.0;
    for (int i = 0; i < 4; ++i) {
        exps[i] = std::exp(vals[i] - max_v);
        sum += exps[i];
    }
    const double denom = std::max(sum, 1e-8);

    ReticleClassification out{};
    int best_idx = 0;
    for (int i = 0; i < 4; ++i) {
        out.probs[static_cast<std::size_t>(i)] = exps[i] / denom;
        if (out.probs[static_cast<std::size_t>(i)] > out.probs[static_cast<std::size_t>(best_idx)]) {
            best_idx = i;
        }
    }
    out.label = static_cast<ReticleClass>(best_idx);
    out.confidence = out.probs[static_cast<std::size_t>(best_idx)];
    return out;
}

std::optional<ReticleClassification> ReticleClassifierAI::classify(const ImageView& bgr_frame,
                                                                   int cx,
                                                                   int cy,
                                                                   double ui_scale,
                                                                   double vertical_scale) const {
    if (!ready()) {
        return std::nullopt;
    }
    const std::vector<float> input = preprocess_crop(bgr_frame, cx, cy, ui_scale, vertical_scale);
    if (input.empty()) {
        return std::nullopt;
    }

    const std::vector<int64_t> in_shape = {1, 3, kInputSize, kInputSize};
    std::vector<float> out_data;
    std::vector<int64_t> out_shape;
    if (!session_.run_float("input", input.data(), in_shape, "logits", out_data, out_shape)) {
        return std::nullopt;
    }
    return decode_logits(out_data.data(), out_data.size());
}

// ============================================================================
// CoastalSegmenterAI
// ============================================================================

bool CoastalSegmenterAI::load(const std::filesystem::path& model_path,
                              int intra_threads,
                              std::string* err_out) {
    return session_.load(model_path, intra_threads, err_out);
}

std::vector<float> CoastalSegmenterAI::preprocess_frame(const ImageView& bgr_frame) {
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return {};
    }
    // ImageNet mean/std 已内置于 coastal_seg.onnx 前两层，仅需 INTER_AREA 缩放与 /255。
    const Image resized = resize(bgr_frame, kInputW, kInputH, InterpMode::Area);
    if (resized.empty()) {
        return {};
    }
    return pack_bgr_to_nchw_rgb_float(resized.view());
}

Image CoastalSegmenterAI::morph_open_cross3(const ImageView& mask) {
    if (mask.empty() || mask.channels() != 1) {
        return {};
    }
    const int w = mask.width();
    const int h = mask.height();

    // 3x3 椭圆核（等价 4-邻域十字核）开运算，边界行为严格对齐 OpenCV morphologyEx：
    // 腐蚀越界视为前景(不削掉贴屏边的海岸线)，膨胀越界视为背景。
    Image eroded(w, h, 1, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* r_cur = mask.row(y);
        const std::uint8_t* r_up = (y > 0) ? mask.row(y - 1) : r_cur;
        const std::uint8_t* r_dn = (y + 1 < h) ? mask.row(y + 1) : r_cur;
        std::uint8_t* dst = eroded.row(y);
        for (int x = 0; x < w; ++x) {
            if (r_cur[x] == 0) {
                continue;
            }
            const std::uint8_t left = (x > 0) ? r_cur[x - 1] : 255;
            const std::uint8_t right = (x + 1 < w) ? r_cur[x + 1] : 255;
            if (left != 0 && right != 0 && r_up[x] != 0 && r_dn[x] != 0) {
                dst[x] = 255;
            }
        }
    }

    Image opened(w, h, 1, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* r_cur = eroded.row(y);
        const std::uint8_t* r_up = (y > 0) ? eroded.row(y - 1) : nullptr;
        const std::uint8_t* r_dn = (y + 1 < h) ? eroded.row(y + 1) : nullptr;
        std::uint8_t* dst = opened.row(y);
        for (int x = 0; x < w; ++x) {
            bool on = (r_cur[x] != 0) ||
                      (x > 0 && r_cur[x - 1] != 0) ||
                      (x + 1 < w && r_cur[x + 1] != 0) ||
                      (r_up != nullptr && r_up[x] != 0) ||
                      (r_dn != nullptr && r_dn[x] != 0);
            if (on) {
                dst[x] = 255;
            }
        }
    }
    return opened;
}

Point CoastalSegmenterAI::map_mask_point_to_source(double mask_x,
                                                   double mask_y,
                                                   int mask_w,
                                                   int mask_h,
                                                   int src_w,
                                                   int src_h) noexcept {
    if (mask_w <= 0 || mask_h <= 0 || src_w <= 0 || src_h <= 0) {
        return {0, 0};
    }
    const double sx = ((mask_x + 0.5) * static_cast<double>(src_w) / static_cast<double>(mask_w)) - 0.5;
    const double sy = ((mask_y + 0.5) * static_cast<double>(src_h) / static_cast<double>(mask_h)) - 0.5;
    return {
        std::clamp(static_cast<int>(std::lround(sx)), 0, src_w - 1),
        std::clamp(static_cast<int>(std::lround(sy)), 0, src_h - 1),
    };
}

std::optional<CoastalSegResult> CoastalSegmenterAI::postprocess_logits(const float* logits,
                                                                       int grid_w,
                                                                       int grid_h,
                                                                       int out_w,
                                                                       int out_h,
                                                                       double ocean_thr,
                                                                       double pier_thr) {
    if (logits == nullptr || grid_w <= 0 || grid_h <= 0 || out_w <= 0 || out_h <= 0) {
        return std::nullopt;
    }

    const std::size_t plane = static_cast<std::size_t>(grid_w) * static_cast<std::size_t>(grid_h);
    const float* c0 = logits;
    const float* c1 = logits + plane;
    const float* c2 = logits + 2u * plane;

    Image ocean_grid(grid_w, grid_h, 1, 0);
    Image pier_grid(grid_w, grid_h, 1, 0);
    for (int y = 0; y < grid_h; ++y) {
        std::uint8_t* oc_row = ocean_grid.row(y);
        std::uint8_t* pr_row = pier_grid.row(y);
        const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(grid_w);
        for (int x = 0; x < grid_w; ++x) {
            const std::size_t idx = row_off + static_cast<std::size_t>(x);
            const double l0 = static_cast<double>(c0[idx]);
            const double l1 = static_cast<double>(c1[idx]);
            const double l2 = static_cast<double>(c2[idx]);
            if (!std::isfinite(l0) || !std::isfinite(l1) || !std::isfinite(l2)) {
                continue;
            }
            const double m = std::max({l0, l1, l2});
            const double e0 = std::exp(l0 - m);
            const double e1 = std::exp(l1 - m);
            const double e2 = std::exp(l2 - m);
            const double inv_sum = 1.0 / (e0 + e1 + e2);
            if (e1 * inv_sum >= ocean_thr) {
                oc_row[x] = 255;
            }
            if (e2 * inv_sum >= pier_thr) {
                pr_row[x] = 255;
            }
        }
    }

    const Image ocean_clean = morph_open_cross3(ocean_grid.view());
    const Image pier_clean = morph_open_cross3(pier_grid.view());

    CoastalSegResult res{};
    res.ocean_mask = resize(ocean_clean.view(), out_w, out_h, InterpMode::Nearest);
    res.pier_mask = resize(pier_clean.view(), out_w, out_h, InterpMode::Nearest);
    res.grid_width = grid_w;
    res.grid_height = grid_h;
    int ocean_px = 0;
    int pier_px = 0;
    int land_px = 0;
    for (int y = 0; y < out_h; ++y) {
        const std::uint8_t* orow = res.ocean_mask.row(y);
        const std::uint8_t* prow = res.pier_mask.row(y);
        for (int x = 0; x < out_w; ++x) {
            const bool is_oc = (orow[x] != 0);
            const bool is_pr = (prow[x] != 0);
            if (is_oc) ++ocean_px;
            if (is_pr) ++pier_px;
            if (!is_oc && !is_pr) ++land_px;
        }
    }
    const double total = static_cast<double>(out_w) * static_cast<double>(out_h);
    res.ocean_ratio = static_cast<double>(ocean_px) / total;
    res.pier_ratio = static_cast<double>(pier_px) / total;
    res.land_ratio = static_cast<double>(land_px) / total;
    res.from_onnx = true;
    return res;
}

std::optional<CoastalSegResult> CoastalSegmenterAI::segment(const ImageView& bgr_frame,
                                                            int out_w,
                                                            int out_h,
                                                            double ocean_thr,
                                                            double pier_thr) const {
    if (!ready() || out_w <= 0 || out_h <= 0) {
        return std::nullopt;
    }
    const std::vector<float> input = preprocess_frame(bgr_frame);
    if (input.empty()) {
        return std::nullopt;
    }

    const std::vector<int64_t> in_shape = {1, 3, kInputH, kInputW};
    std::vector<float> out_data;
    std::vector<int64_t> out_shape;
    if (!session_.run_float("images", input.data(), in_shape, "logits", out_data, out_shape)) {
        return std::nullopt;
    }

    int grid_h = 0;
    int grid_w = 0;
    if (out_shape.size() == 4 && out_shape[0] == 1 && out_shape[1] == 3) {
        grid_h = static_cast<int>(out_shape[2]);
        grid_w = static_cast<int>(out_shape[3]);
    } else if (out_shape.size() == 3 && out_shape[0] == 3) {
        grid_h = static_cast<int>(out_shape[1]);
        grid_w = static_cast<int>(out_shape[2]);
    } else {
        return std::nullopt;
    }

    const std::size_t expected = 3u * static_cast<std::size_t>(grid_h) * static_cast<std::size_t>(grid_w);
    if (grid_h <= 0 || grid_w <= 0 || out_data.size() < expected) {
        return std::nullopt;
    }
    auto res = postprocess_logits(out_data.data(), grid_w, grid_h, out_w, out_h, ocean_thr, pier_thr);
    if (res.has_value()) {
        res->src_width = bgr_frame.width();
        res->src_height = bgr_frame.height();
    }
    return res;
}

// ============================================================================
// InlandSegmenterAI
// ============================================================================

bool InlandSegmenterAI::load(const std::filesystem::path& model_path,
                             int intra_threads,
                             std::string* err_out) {
    if (!session_.load(model_path, intra_threads, err_out)) {
        input_w_ = default_input_w_;
        input_h_ = default_input_h_;
        input_tensor_name_ = "input";
        return false;
    }
    input_w_ = default_input_w_;
    input_h_ = default_input_h_;
    // 自动按 ONNX 输入张量 [1, 3, H, W] 探测分辨率，兼容 v6 (480x288) 与 v4 (320x192)。
    const std::vector<int64_t> shape = session_.input_shape(0);
    if (shape.size() == 4 && shape[2] > 0 && shape[3] > 0) {
        input_h_ = static_cast<int>(shape[2]);
        input_w_ = static_cast<int>(shape[3]);
    }
    // 11e P1c：加载期一次性探测唯一输入张量名（"input" 或旧版 "images"），运行期不再因异常无脑重试错误名。
    const std::string probed_name = session_.input_name(0);
    input_tensor_name_ = probed_name.empty() ? std::string("input") : probed_name;
    return true;
}

std::vector<float> InlandSegmenterAI::preprocess_frame(const ImageView& bgr_frame) {
    return preprocess_frame(bgr_frame, kInputW, kInputH);
}

std::vector<float> InlandSegmenterAI::preprocess_frame(const ImageView& bgr_frame,
                                                       int input_w,
                                                       int input_h) {
    if (bgr_frame.empty() || bgr_frame.channels() < 3 || input_w <= 0 || input_h <= 0) {
        return {};
    }
    // ImageNet Sub/Div 已内置于 inland_seg*.onnx 首层，严禁在此重复减均值除方差！
    const Image resized = resize(bgr_frame, input_w, input_h, InterpMode::Area);
    if (resized.empty()) {
        return {};
    }
    return pack_bgr_to_nchw_rgb_float(resized.view());
}

std::optional<InlandSegResult> InlandSegmenterAI::postprocess_logits(const float* logits,
                                                                     int grid_w,
                                                                     int grid_h,
                                                                     int out_w,
                                                                     int out_h,
                                                                     double white_line_thr,
                                                                     double water_thr,
                                                                     int num_classes,
                                                                     double soil_thr) {
    if (logits == nullptr || grid_w <= 0 || grid_h <= 0 || out_w <= 0 || out_h <= 0 ||
        (num_classes != 3 && num_classes != 4)) {
        return std::nullopt;
    }

    const std::size_t plane = static_cast<std::size_t>(grid_w) * static_cast<std::size_t>(grid_h);
    const float* c0 = logits;
    const float* c1 = logits + plane;
    const float* c2 = logits + 2u * plane;
    const float* c3 = (num_classes >= 4) ? (logits + 3u * plane) : nullptr;

    Image wl_grid(grid_w, grid_h, 1, 0);
    Image wa_grid(grid_w, grid_h, 1, 0);
    Image so_grid = (c3 != nullptr) ? Image(grid_w, grid_h, 1, 0) : Image{};
    for (int y = 0; y < grid_h; ++y) {
        std::uint8_t* wl_row = wl_grid.row(y);
        std::uint8_t* wa_row = wa_grid.row(y);
        std::uint8_t* so_row = (c3 != nullptr) ? so_grid.row(y) : nullptr;
        const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(grid_w);
        for (int x = 0; x < grid_w; ++x) {
            const std::size_t idx = row_off + static_cast<std::size_t>(x);
            const double l0 = static_cast<double>(c0[idx]);
            const double l1 = static_cast<double>(c1[idx]);
            const double l2 = static_cast<double>(c2[idx]);
            if (!std::isfinite(l0) || !std::isfinite(l1) || !std::isfinite(l2)) {
                continue;
            }
            if (c3 != nullptr) {
                const double l3 = static_cast<double>(c3[idx]);
                if (!std::isfinite(l3)) {
                    continue;
                }
                const double m = std::max({l0, l1, l2, l3});
                const double e0 = std::exp(l0 - m);
                const double e1 = std::exp(l1 - m);
                const double e2 = std::exp(l2 - m);
                const double e3 = std::exp(l3 - m);
                const double inv_sum = 1.0 / (e0 + e1 + e2 + e3);
                if (e1 * inv_sum >= white_line_thr) {
                    wl_row[x] = 255;
                }
                if (e2 * inv_sum >= water_thr) {
                    wa_row[x] = 255;
                }
                if (e3 * inv_sum >= soil_thr) {
                    so_row[x] = 255;
                }
            } else {
                const double m = std::max({l0, l1, l2});
                const double e0 = std::exp(l0 - m);
                const double e1 = std::exp(l1 - m);
                const double e2 = std::exp(l2 - m);
                const double inv_sum = 1.0 / (e0 + e1 + e2);
                if (e1 * inv_sum >= white_line_thr) {
                    wl_row[x] = 255;
                }
                if (e2 * inv_sum >= water_thr) {
                    wa_row[x] = 255;
                }
            }
        }
    }

    // 仅对水域与耕种土路执行 3x3 十字开运算去孤立噪点；严禁对极细白线 wl_grid 做开运算以防截断拐角。
    Image wa_clean = CoastalSegmenterAI::morph_open_cross3(wa_grid.view());
    Image so_clean = (c3 != nullptr) ? CoastalSegmenterAI::morph_open_cross3(so_grid.view()) : Image{};

    InlandSegResult res{};
    res.white_line_mask_small = std::move(wl_grid);
    res.water_mask_small = std::move(wa_clean);
    res.soil_mask_small = std::move(so_clean);
    res.white_line_mask = (out_w == grid_w && out_h == grid_h)
                              ? res.white_line_mask_small.clone()
                              : resize(res.white_line_mask_small.view(), out_w, out_h, InterpMode::Nearest);
    res.water_mask = (out_w == grid_w && out_h == grid_h)
                         ? res.water_mask_small.clone()
                         : resize(res.water_mask_small.view(), out_w, out_h, InterpMode::Nearest);
    if (!res.soil_mask_small.empty()) {
        res.soil_mask = (out_w == grid_w && out_h == grid_h)
                            ? res.soil_mask_small.clone()
                            : resize(res.soil_mask_small.view(), out_w, out_h, InterpMode::Nearest);
    }
    res.num_classes = num_classes;
    res.grid_width = grid_w;
    res.grid_height = grid_h;

    int wl_px = 0;
    int wa_px = 0;
    int so_px = 0;
    int land_px = 0;
    const bool has_soil = !res.soil_mask.empty();
    for (int y = 0; y < out_h; ++y) {
        std::uint8_t* wl_row = res.white_line_mask.row(y);
        const std::uint8_t* wa_row = res.water_mask.row(y);
        std::uint8_t* so_row = has_soil ? res.soil_mask.row(y) : nullptr;
        for (int x = 0; x < out_w; ++x) {
            const bool is_wa = (wa_row[x] != 0);
            if (is_wa) {
                wl_row[x] = 0;
                if (so_row != nullptr) {
                    so_row[x] = 0;
                }
                ++wa_px;
                continue;
            }
            const bool is_wl = (wl_row[x] != 0);
            const bool is_so = (so_row != nullptr && so_row[x] != 0);
            if (is_wl) ++wl_px;
            if (is_so) ++so_px;
            if (!is_wl && !is_so) ++land_px;
        }
    }
    const double total = static_cast<double>(out_w) * static_cast<double>(out_h);
    res.white_line_px = wl_px;
    res.water_px = wa_px;
    res.soil_px = so_px;
    res.white_line_ratio = static_cast<double>(wl_px) / total;
    res.water_ratio = static_cast<double>(wa_px) / total;
    res.soil_ratio = static_cast<double>(so_px) / total;
    res.land_ratio = static_cast<double>(land_px) / total;
    res.from_onnx = true;
    return res;
}

std::optional<InlandSegResult> InlandSegmenterAI::segment(const ImageView& bgr_frame,
                                                          int out_w,
                                                          int out_h,
                                                          double white_line_thr,
                                                          double water_thr,
                                                          double soil_thr) const {
    if (!ready() || bgr_frame.empty() || bgr_frame.channels() < 3) {
        return std::nullopt;
    }
    const int target_w = (out_w > 0) ? out_w : bgr_frame.width();
    const int target_h = (out_h > 0) ? out_h : bgr_frame.height();
    const std::vector<float> input = preprocess_frame(bgr_frame, input_w_, input_h_);
    if (input.empty()) {
        return std::nullopt;
    }

    const std::vector<int64_t> in_shape = {1, 3, input_h_, input_w_};
    std::vector<float> out_data;
    std::vector<int64_t> out_shape;
    // 11e P1c：使用 load() 期探测到的确定输入张量名，避免失败时无脑二次尝试错误张量名。
    const char* in_name = input_tensor_name_.empty() ? "input" : input_tensor_name_.c_str();
    if (!session_.run_float(in_name, input.data(), in_shape, "logits", out_data, out_shape)) {
        return std::nullopt;
    }

    int num_classes = 0;
    int grid_h = 0;
    int grid_w = 0;
    if (out_shape.size() == 4 && out_shape[0] == 1 && (out_shape[1] == 3 || out_shape[1] == 4)) {
        num_classes = static_cast<int>(out_shape[1]);
        grid_h = static_cast<int>(out_shape[2]);
        grid_w = static_cast<int>(out_shape[3]);
    } else if (out_shape.size() == 3 && (out_shape[0] == 3 || out_shape[0] == 4)) {
        num_classes = static_cast<int>(out_shape[0]);
        grid_h = static_cast<int>(out_shape[1]);
        grid_w = static_cast<int>(out_shape[2]);
    } else {
        return std::nullopt;
    }

    const std::size_t expected =
        static_cast<std::size_t>(num_classes) * static_cast<std::size_t>(grid_h) * static_cast<std::size_t>(grid_w);
    if (grid_h <= 0 || grid_w <= 0 || out_data.size() < expected) {
        return std::nullopt;
    }
    auto res = postprocess_logits(out_data.data(), grid_w, grid_h, target_w, target_h,
                                  white_line_thr, water_thr, num_classes, soil_thr);
    if (res.has_value()) {
        res->src_width = bgr_frame.width();
        res->src_height = bgr_frame.height();
    }
    return res;
}

// ============================================================================
// BeachSegmenterAI
// ============================================================================

BeachSegmenterAI::BeachSegmenterAI(BeachSegmenterAI&& other) noexcept
    : session_(std::move(other.session_)),
      inference_count_(other.inference_count_.exchange(0u, std::memory_order_relaxed)) {}

BeachSegmenterAI& BeachSegmenterAI::operator=(BeachSegmenterAI&& other) noexcept {
    if (this != &other) {
        session_ = std::move(other.session_);
        inference_count_.store(other.inference_count_.exchange(0u, std::memory_order_relaxed),
                               std::memory_order_relaxed);
    }
    return *this;
}

bool BeachSegmenterAI::load(const std::filesystem::path& model_path,
                            int intra_threads,
                            std::string* err_out) {
    inference_count_.store(0u, std::memory_order_relaxed);
    return session_.load(model_path, intra_threads, err_out);
}

void BeachSegmenterAI::reset() noexcept {
    session_.reset();
    inference_count_.store(0u, std::memory_order_relaxed);
}

std::vector<float> BeachSegmenterAI::preprocess_frame(const ImageView& bgr_frame) {
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return {};
    }
    // ImageNet Sub/Div 已内置于 beach_seg.onnx 首层，严禁重复减均值除方差！
    const Image resized = resize(bgr_frame, kInputW, kInputH, InterpMode::Area);
    if (resized.empty()) {
        return {};
    }
    return pack_bgr_to_nchw_rgb_float(resized.view());
}

std::optional<BeachSegResult> BeachSegmenterAI::postprocess_logits(const float* logits,
                                                                   int grid_w,
                                                                   int grid_h,
                                                                   int out_w,
                                                                   int out_h) {
    if (logits == nullptr || grid_w <= 0 || grid_h <= 0) {
        return std::nullopt;
    }
    const int target_w = (out_w > 0) ? out_w : grid_w;
    const int target_h = (out_h > 0) ? out_h : grid_h;
    const std::size_t plane = static_cast<std::size_t>(grid_w) * static_cast<std::size_t>(grid_h);
    const float* c0 = logits;
    const float* c1 = logits + plane;
    const float* c2 = logits + 2u * plane;
    const float* c3 = logits + 3u * plane;

    // 原始 4 类输出直接 argmax，不做 0.50 阈值与强制形态学开运算，保留精细浅滩与沙滩边界。
    Image cls_grid(grid_w, grid_h, 1, kBeachSegOther);
    for (int y = 0; y < grid_h; ++y) {
        std::uint8_t* dst = cls_grid.row(y);
        const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(grid_w);
        for (int x = 0; x < grid_w; ++x) {
            const std::size_t idx = row_off + static_cast<std::size_t>(x);
            const float l0 = c0[idx];
            const float l1 = c1[idx];
            const float l2 = c2[idx];
            const float l3 = c3[idx];
            if (!std::isfinite(l0) || !std::isfinite(l1) || !std::isfinite(l2) || !std::isfinite(l3)) {
                dst[x] = kBeachSegOther;
                continue;
            }
            std::uint8_t best_cls = kBeachSegOther;
            float best_val = l0;
            if (l1 > best_val) {
                best_val = l1;
                best_cls = kBeachSegDeepOcean;
            }
            if (l2 > best_val) {
                best_val = l2;
                best_cls = kBeachSegShallowShoal;
            }
            if (l3 > best_val) {
                best_cls = kBeachSegBeachSand;
            }
            dst[x] = best_cls;
        }
    }

    BeachSegResult res{};
    res.class_mask = (target_w == grid_w && target_h == grid_h)
                         ? std::move(cls_grid)
                         : resize(cls_grid.view(), target_w, target_h, InterpMode::Nearest);
    res.grid_width = grid_w;
    res.grid_height = grid_h;

    int counts[4] = {0, 0, 0, 0};
    for (int y = 0; y < target_h; ++y) {
        const std::uint8_t* row = res.class_mask.row(y);
        for (int x = 0; x < target_w; ++x) {
            const std::uint8_t cls = row[x];
            if (cls < 4u) {
                ++counts[cls];
            } else {
                ++counts[0];
            }
        }
    }
    const double total = static_cast<double>(target_w) * static_cast<double>(target_h);
    res.other_ratio = static_cast<double>(counts[0]) / total;
    res.deep_ocean_ratio = static_cast<double>(counts[1]) / total;
    res.shallow_shoal_ratio = static_cast<double>(counts[2]) / total;
    res.beach_sand_ratio = static_cast<double>(counts[3]) / total;
    res.from_onnx = true;
    return res;
}

std::optional<BeachSegResult> BeachSegmenterAI::segment(const ImageView& bgr_frame,
                                                        int out_w,
                                                        int out_h) const {
    if (!ready() || bgr_frame.empty() || bgr_frame.channels() < 3) {
        return std::nullopt;
    }
    const int target_w = (out_w > 0) ? out_w : kInputW;
    const int target_h = (out_h > 0) ? out_h : kInputH;
    const std::vector<float> input = preprocess_frame(bgr_frame);
    if (input.empty()) {
        return std::nullopt;
    }

    inference_count_.fetch_add(1u, std::memory_order_relaxed);
    const std::vector<int64_t> in_shape = {1, 3, kInputH, kInputW};
    std::vector<float> out_data;
    std::vector<int64_t> out_shape;
    if (!session_.run_float("images", input.data(), in_shape, "logits", out_data, out_shape)) {
        return std::nullopt;
    }

    int grid_h = 0;
    int grid_w = 0;
    if (out_shape.size() == 4 && out_shape[0] == 1 && out_shape[1] == kNumClasses) {
        grid_h = static_cast<int>(out_shape[2]);
        grid_w = static_cast<int>(out_shape[3]);
    } else if (out_shape.size() == 3 && out_shape[0] == kNumClasses) {
        grid_h = static_cast<int>(out_shape[1]);
        grid_w = static_cast<int>(out_shape[2]);
    } else {
        return std::nullopt;
    }

    const std::size_t expected =
        static_cast<std::size_t>(kNumClasses) * static_cast<std::size_t>(grid_h) * static_cast<std::size_t>(grid_w);
    if (grid_h <= 0 || grid_w <= 0 || out_data.size() < expected) {
        return std::nullopt;
    }
    auto res = postprocess_logits(out_data.data(), grid_w, grid_h, target_w, target_h);
    if (res.has_value()) {
        res->src_width = bgr_frame.width();
        res->src_height = bgr_frame.height();
    }
    return res;
}

// ============================================================================
// FishDetectorOnnx
// ============================================================================

bool FishDetectorOnnx::load(const std::filesystem::path& model_path,
                            int intra_threads,
                            std::string* err_out) {
    return session_.load(model_path, intra_threads, err_out);
}

std::optional<Rect> FishDetectorOnnx::compute_ocean_search_roi(const ImageView& ocean_mask_small,
                                                               int src_w,
                                                               int src_h,
                                                               const FishRoiPreprocessOptions& opts) {
    if (ocean_mask_small.empty() || ocean_mask_small.channels() != 1 || src_w < 16 || src_h < 16) {
        return std::nullopt;
    }
    const int mw = ocean_mask_small.width();
    const int mh = ocean_mask_small.height();
    int min_x = mw;
    int max_x = -1;
    int min_y = mh;
    int max_y = -1;
    int nz = 0;
    for (int y = 0; y < mh; ++y) {
        const std::uint8_t* row = ocean_mask_small.row(y);
        for (int x = 0; x < mw; ++x) {
            if (row[x] != 0) {
                ++nz;
                if (x < min_x) min_x = x;
                if (x > max_x) max_x = x;
                if (y < min_y) min_y = y;
                if (y > max_y) max_y = y;
            }
        }
    }
    if (nz <= 0 || max_x < min_x || max_y < min_y) {
        return std::nullopt;
    }
    const double ratio = static_cast<double>(nz) / static_cast<double>(mw * mh);
    if (ratio < std::max(0.0, opts.min_ocean_ratio)) {
        return std::nullopt;
    }

    const double sx = static_cast<double>(src_w) / static_cast<double>(mw);
    const double sy = static_cast<double>(src_h) / static_cast<double>(mh);
    const double scale_720 = std::max(0.25, std::min(static_cast<double>(src_w) / 1280.0,
                                                     static_cast<double>(src_h) / 720.0));
    const int pad = std::max(0, static_cast<int>(std::lround(static_cast<double>(opts.pad_px_720) * scale_720)));

    int rx0 = std::clamp(static_cast<int>(std::floor(static_cast<double>(min_x) * sx)) - pad, 0, src_w);
    int ry0 = std::clamp(static_cast<int>(std::floor(static_cast<double>(min_y) * sy)) - pad, 0, src_h);
    int rx1 = std::clamp(static_cast<int>(std::ceil(static_cast<double>(max_x + 1) * sx)) + pad, rx0, src_w);
    int ry1 = std::clamp(static_cast<int>(std::ceil(static_cast<double>(max_y + 1) * sy)) + pad, ry0, src_h);

    // 防止极窄海带被过度放大失真：按 720p 下限围绕外接框中心对称扩张并钳位。
    const int min_w = std::min(src_w, std::max(64, static_cast<int>(std::lround(opts.min_roi_w_720 * scale_720))));
    const int min_h = std::min(src_h, std::max(64, static_cast<int>(std::lround(opts.min_roi_h_720 * scale_720))));
    if (rx1 - rx0 < min_w) {
        const int cx = (rx0 + rx1) / 2;
        rx0 = std::clamp(cx - min_w / 2, 0, std::max(0, src_w - min_w));
        rx1 = std::min(src_w, rx0 + min_w);
    }
    if (ry1 - ry0 < min_h) {
        const int cy = (ry0 + ry1) / 2;
        ry0 = std::clamp(cy - min_h / 2, 0, std::max(0, src_h - min_h));
        ry1 = std::min(src_h, ry0 + min_h);
    }
    if (rx1 <= rx0 || ry1 <= ry0) {
        return std::nullopt;
    }
    return Rect{rx0, ry0, rx1 - rx0, ry1 - ry0};
}

std::vector<float> FishDetectorOnnx::preprocess_letterbox(const ImageView& bgr_frame,
                                                          FishLetterboxMeta* out_meta,
                                                          const FishDetLutTable* lut) {
    FishLetterboxMeta meta{};
    meta.input_w = kInputW;
    meta.input_h = kInputH;
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        if (out_meta != nullptr) {
            *out_meta = meta;
        }
        return {};
    }

    const int sw = bgr_frame.width();
    const int sh = bgr_frame.height();
    const double scale = std::min(static_cast<double>(kInputW) / static_cast<double>(sw),
                                  static_cast<double>(kInputH) / static_cast<double>(sh));
    const int nw = std::clamp(static_cast<int>(std::lround(static_cast<double>(sw) * scale)), 1, kInputW);
    const int nh = std::clamp(static_cast<int>(std::lround(static_cast<double>(sh) * scale)), 1, kInputH);
    const int pad_x = (kInputW - nw) / 2;
    const int pad_y = (kInputH - nh) / 2;

    meta.src_w = sw;
    meta.src_h = sh;
    meta.resized_w = nw;
    meta.resized_h = nh;
    meta.pad_x = pad_x;
    meta.pad_y = pad_y;
    meta.scale = scale;
    meta.roi_x = 0;
    meta.roi_y = 0;
    meta.roi_w = sw;
    meta.roi_h = sh;
    if (out_meta != nullptr) {
        *out_meta = meta;
    }

    // INTER_LINEAR 缩放，灰边填充 114。
    const Image resized = resize(bgr_frame, nw, nh, InterpMode::Bilinear);
    if (resized.empty()) {
        return {};
    }

    const std::size_t plane = static_cast<std::size_t>(kInputW) * static_cast<std::size_t>(kInputH);
    std::vector<float> tensor(3u * plane, kLetterboxPadFloat);
    float* dst_r = tensor.data();
    float* dst_g = dst_r + plane;
    float* dst_b = dst_g + plane;

    const int rc = resized.channels();
    if (lut != nullptr) {
        const auto& lut_r = lut->lut[0];
        const auto& lut_g = lut->lut[1];
        const auto& lut_b = lut->lut[2];
        for (int y = 0; y < nh; ++y) {
            const std::uint8_t* srow = resized.row(y);
            const std::size_t dst_row =
                static_cast<std::size_t>(pad_y + y) * static_cast<std::size_t>(kInputW) +
                static_cast<std::size_t>(pad_x);
            for (int x = 0; x < nw; ++x) {
                const std::uint8_t* sp =
                    srow + static_cast<std::size_t>(x) * static_cast<std::size_t>(rc);
                const std::size_t idx = dst_row + static_cast<std::size_t>(x);
                dst_r[idx] = lut_r[sp[2]];
                dst_g[idx] = lut_g[sp[1]];
                dst_b[idx] = lut_b[sp[0]];
            }
        }
    } else {
        for (int y = 0; y < nh; ++y) {
            const std::uint8_t* srow = resized.row(y);
            const std::size_t dst_row =
                static_cast<std::size_t>(pad_y + y) * static_cast<std::size_t>(kInputW) +
                static_cast<std::size_t>(pad_x);
            for (int x = 0; x < nw; ++x) {
                const std::uint8_t* sp =
                    srow + static_cast<std::size_t>(x) * static_cast<std::size_t>(rc);
                const std::size_t idx = dst_row + static_cast<std::size_t>(x);
                dst_r[idx] = static_cast<float>(sp[2]) * kInv255;
                dst_g[idx] = static_cast<float>(sp[1]) * kInv255;
                dst_b[idx] = static_cast<float>(sp[0]) * kInv255;
            }
        }
    }
    return tensor;
}

std::vector<float> FishDetectorOnnx::preprocess_letterbox_roi(const ImageView& bgr_frame,
                                                              const Rect& roi_rect,
                                                              FishLetterboxMeta* out_meta,
                                                              const ImageView& water_mask_small,
                                                              const ImageView& pier_mask_small,
                                                              const FishRoiPreprocessOptions& opts,
                                                              const FishDetLutTable* lut) {
    FishLetterboxMeta meta{};
    meta.input_w = kInputW;
    meta.input_h = kInputH;
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        if (out_meta != nullptr) {
            *out_meta = meta;
        }
        return {};
    }

    const int sw = bgr_frame.width();
    const int sh = bgr_frame.height();
    const Rect roi = roi_rect.clamped(sw, sh);
    if (roi.empty()) {
        if (out_meta != nullptr) {
            *out_meta = meta;
        }
        return {};
    }

    double scale = std::min(static_cast<double>(kInputW) / static_cast<double>(roi.w),
                            static_cast<double>(kInputH) / static_cast<double>(roi.h));
    if (opts.max_scale_720 > 0.0) {
        const double scale_720 = std::max(0.25, std::min(static_cast<double>(sw) / 1280.0,
                                                         static_cast<double>(sh) / 720.0));
        const double max_scale = opts.max_scale_720 / scale_720;
        if (scale > max_scale) {
            scale = max_scale;
        }
    }
    const int nw = std::clamp(static_cast<int>(std::lround(static_cast<double>(roi.w) * scale)), 1, kInputW);
    const int nh = std::clamp(static_cast<int>(std::lround(static_cast<double>(roi.h) * scale)), 1, kInputH);
    const int pad_x = (kInputW - nw) / 2;
    const int pad_y = (kInputH - nh) / 2;

    meta.src_w = sw;
    meta.src_h = sh;
    meta.resized_w = nw;
    meta.resized_h = nh;
    meta.pad_x = pad_x;
    meta.pad_y = pad_y;
    meta.scale = scale;
    meta.roi_x = roi.x;
    meta.roi_y = roi.y;
    meta.roi_w = roi.w;
    meta.roi_h = roi.h;
    if (out_meta != nullptr) {
        *out_meta = meta;
    }

    const ImageView sub = bgr_frame.subview(roi);
    const Image resized = resize(sub, nw, nh, InterpMode::Bilinear);
    if (resized.empty()) {
        return {};
    }

    const std::size_t plane = static_cast<std::size_t>(kInputW) * static_cast<std::size_t>(kInputH);
    std::vector<float> tensor(3u * plane, kLetterboxPadFloat);
    float* dst_r = tensor.data();
    float* dst_g = dst_r + plane;
    float* dst_b = dst_g + plane;

    const bool has_water = opts.suppress_non_water && !water_mask_small.empty() && water_mask_small.channels() == 1;
    const bool has_pier = opts.suppress_non_water && !pier_mask_small.empty() && pier_mask_small.channels() == 1;
    const float blend = static_cast<float>(std::clamp(opts.suppress_blend, 0.0, 1.0));
    const bool apply_mask = (has_water || has_pier) && blend > 1e-4f;

    Image dilated_water;
    ImageView water_v = water_mask_small;
    if (apply_mask && has_water && opts.mask_dilate_small_px > 0) {
        const int k = 2 * std::clamp(opts.mask_dilate_small_px, 0, 8) + 1;
        dilated_water = dilate_binary(water_mask_small, make_ellipse_kernel(k, k).view());
        if (!dilated_water.empty()) {
            water_v = dilated_water.view();
        }
    }

    std::vector<int> wx_map;
    std::vector<int> px_map;
    if (apply_mask) {
        if (has_water) {
            const int mw = water_v.width();
            wx_map.resize(static_cast<std::size_t>(nw));
            for (int x = 0; x < nw; ++x) {
                const double src_x =
                    static_cast<double>(roi.x) + (static_cast<double>(x) + 0.5) * static_cast<double>(roi.w) / nw;
                wx_map[static_cast<std::size_t>(x)] =
                    std::clamp(static_cast<int>(std::floor(src_x * static_cast<double>(mw) / sw)), 0, mw - 1);
            }
        }
        if (has_pier) {
            const int pw = pier_mask_small.width();
            px_map.resize(static_cast<std::size_t>(nw));
            for (int x = 0; x < nw; ++x) {
                const double src_x =
                    static_cast<double>(roi.x) + (static_cast<double>(x) + 0.5) * static_cast<double>(roi.w) / nw;
                px_map[static_cast<std::size_t>(x)] =
                    std::clamp(static_cast<int>(std::floor(src_x * static_cast<double>(pw) / sw)), 0, pw - 1);
            }
        }
    }

    const int rc = resized.channels();
    const bool use_lut = (lut != nullptr);
    const float keep = 1.0f - blend;
    const float pad_mix = kLetterboxPadFloat * blend;
    for (int y = 0; y < nh; ++y) {
        const std::uint8_t* srow = resized.row(y);
        const std::size_t dst_row = static_cast<std::size_t>(pad_y + y) * static_cast<std::size_t>(kInputW) +
                                    static_cast<std::size_t>(pad_x);
        const std::uint8_t* wrow = nullptr;
        const std::uint8_t* prow = nullptr;
        if (apply_mask) {
            const double src_y =
                static_cast<double>(roi.y) + (static_cast<double>(y) + 0.5) * static_cast<double>(roi.h) / nh;
            if (has_water) {
                const int mh = water_v.height();
                const int wy =
                    std::clamp(static_cast<int>(std::floor(src_y * static_cast<double>(mh) / sh)), 0, mh - 1);
                wrow = water_v.row(wy);
            }
            if (has_pier) {
                const int ph = pier_mask_small.height();
                const int py =
                    std::clamp(static_cast<int>(std::floor(src_y * static_cast<double>(ph) / sh)), 0, ph - 1);
                prow = pier_mask_small.row(py);
            }
        }

        for (int x = 0; x < nw; ++x) {
            const std::uint8_t* sp = srow + static_cast<std::size_t>(x) * static_cast<std::size_t>(rc);
            const std::size_t idx = dst_row + static_cast<std::size_t>(x);
            float rv = use_lut ? lut->lut[0][sp[2]] : (static_cast<float>(sp[2]) * kInv255);
            float gv = use_lut ? lut->lut[1][sp[1]] : (static_cast<float>(sp[1]) * kInv255);
            float bv = use_lut ? lut->lut[2][sp[0]] : (static_cast<float>(sp[0]) * kInv255);
            if (apply_mask) {
                const bool in_pier = (prow != nullptr && prow[px_map[static_cast<std::size_t>(x)]] != 0);
                const bool in_water = (wrow == nullptr || wrow[wx_map[static_cast<std::size_t>(x)]] != 0);
                if (in_pier || !in_water) {
                    rv = rv * keep + pad_mix;
                    gv = gv * keep + pad_mix;
                    bv = bv * keep + pad_mix;
                }
            }
            dst_r[idx] = rv;
            dst_g[idx] = gv;
            dst_b[idx] = bv;
        }
    }
    return tensor;
}

std::vector<FishDetBox> FishDetectorOnnx::nms_per_class(std::vector<FishDetBox> candidates, double nms_iou) {
    if (candidates.empty()) {
        return {};
    }
    std::stable_sort(candidates.begin(), candidates.end(), [](const FishDetBox& a, const FishDetBox& b) {
        if (a.score != b.score) return a.score > b.score;
        if (a.class_id != b.class_id) return a.class_id < b.class_id;
        if (a.x1 != b.x1) return a.x1 < b.x1;
        return a.y1 < b.y1;
    });

    std::vector<FishDetBox> kept;
    kept.reserve(candidates.size());
    std::vector<std::uint8_t> suppressed(candidates.size(), 0);
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (suppressed[i] != 0) {
            continue;
        }
        kept.push_back(candidates[i]);
        for (std::size_t j = i + 1; j < candidates.size(); ++j) {
            if (suppressed[j] != 0) {
                continue;
            }
            if (candidates[i].class_id != candidates[j].class_id) {
                continue;
            }
            if (compute_iou(candidates[i], candidates[j]) > nms_iou) {
                suppressed[j] = 1;
            }
        }
    }
    return kept;
}

std::vector<FishDetBox> FishDetectorOnnx::decode_output(const float* raw_output,
                                                        const std::vector<int64_t>& out_shape,
                                                        const FishLetterboxMeta& meta,
                                                        double conf_fish,
                                                        double conf_gold,
                                                        double nms_iou) {
    if (raw_output == nullptr || meta.scale <= 0.0 || meta.src_w <= 0 || meta.src_h <= 0) {
        return {};
    }

    int64_t d0 = 0;
    int64_t d1 = 0;
    if (out_shape.size() == 3 && out_shape[0] == 1) {
        d0 = out_shape[1];
        d1 = out_shape[2];
    } else if (out_shape.size() == 2) {
        d0 = out_shape[0];
        d1 = out_shape[1];
    } else {
        return {};
    }
    if (d0 <= 0 || d1 <= 0) {
        return {};
    }

    // 标准 YOLOv8 输出为 [1, 6, 5040] (channels_first=true)，同时兼容微型单测张量 [1, 6, N] 与转置布局 [1, N, 6]。
    bool channels_first = true;
    if (d0 == 6 && d1 != 6) {
        channels_first = true;
    } else if (d1 == 6 && d0 != 6) {
        channels_first = false;
    } else {
        channels_first = (d0 <= d1);
    }
    const std::size_t num_attrs = static_cast<std::size_t>(channels_first ? d0 : d1);
    const std::size_t num_anchors = static_cast<std::size_t>(channels_first ? d1 : d0);
    if (num_attrs < 5u || num_anchors == 0u) {
        return {};
    }
    const std::size_t num_classes = num_attrs - 4u;

    auto at = [&](std::size_t attr, std::size_t anchor) -> double {
        const std::size_t idx = channels_first ? (attr * num_anchors + anchor) : (anchor * num_attrs + attr);
        return static_cast<double>(raw_output[idx]);
    };

    const double max_x = static_cast<double>(meta.src_w);
    const double max_y = static_cast<double>(meta.src_h);
    const bool has_roi = (meta.roi_w > 0 && meta.roi_h > 0);
    const double roi_ox = has_roi ? static_cast<double>(meta.roi_x) : 0.0;
    const double roi_oy = has_roi ? static_cast<double>(meta.roi_y) : 0.0;
    const double clip_x0 = has_roi ? std::clamp(roi_ox, 0.0, max_x) : 0.0;
    const double clip_y0 = has_roi ? std::clamp(roi_oy, 0.0, max_y) : 0.0;
    const double clip_x1 = has_roi ? std::clamp(roi_ox + static_cast<double>(meta.roi_w), clip_x0, max_x) : max_x;
    const double clip_y1 = has_roi ? std::clamp(roi_oy + static_cast<double>(meta.roi_h), clip_y0, max_y) : max_y;
    const double inv_scale = 1.0 / meta.scale;

    std::vector<FishDetBox> candidates;
    for (std::size_t i = 0; i < num_anchors; ++i) {
        int best_cls = -1;
        double best_score = -1.0;
        for (std::size_t c = 0; c < num_classes; ++c) {
            const double s = at(4u + c, i);
            if (std::isfinite(s) && s > best_score) {
                best_score = s;
                best_cls = static_cast<int>(c);
            }
        }
        if (best_cls < 0) {
            continue;
        }
        const bool is_gold = (best_cls == 1);
        const double thr = is_gold ? conf_gold : conf_fish;
        if (best_score < thr) {
            continue;
        }

        const double cx = at(0, i);
        const double cy = at(1, i);
        const double bw = at(2, i);
        const double bh = at(3, i);
        if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(bw) || !std::isfinite(bh) ||
            bw <= 0.0 || bh <= 0.0) {
            continue;
        }

        const double ox = roi_ox + (cx - static_cast<double>(meta.pad_x)) * inv_scale;
        const double oy = roi_oy + (cy - static_cast<double>(meta.pad_y)) * inv_scale;
        const double ow = bw * inv_scale;
        const double oh = bh * inv_scale;

        const double x1 = std::clamp(ox - ow * 0.5, clip_x0, clip_x1);
        const double y1 = std::clamp(oy - oh * 0.5, clip_y0, clip_y1);
        const double x2 = std::clamp(ox + ow * 0.5, clip_x0, clip_x1);
        const double y2 = std::clamp(oy + oh * 0.5, clip_y0, clip_y1);
        if (x2 <= x1 || y2 <= y1) {
            continue;
        }

        FishDetBox box{};
        box.x1 = x1;
        box.y1 = y1;
        box.x2 = x2;
        box.y2 = y2;
        box.score = best_score;
        box.class_id = best_cls;
        box.is_gold = is_gold;
        candidates.push_back(box);
    }

    return nms_per_class(std::move(candidates), nms_iou);
}

std::vector<FishDetBox> FishDetectorOnnx::detect(const ImageView& bgr_frame,
                                                 double conf_fish,
                                                 double conf_gold,
                                                 double nms_iou,
                                                 bool* infer_ok) const {
    if (infer_ok != nullptr) {
        *infer_ok = false;
    }
    if (!ready()) {
        return {};
    }
    FishDetLutTable lut_table{};
    const FishDetLutTable* lut_ptr = nullptr;
    if (lut_controller_.is_enabled()) {
        lut_table = lut_controller_.observe_and_get_lut(bgr_frame, {}, {});
        if (!lut_table.is_identity) {
            lut_ptr = &lut_table;
        }
    }
    FishLetterboxMeta meta{};
    const std::vector<float> input = preprocess_letterbox(bgr_frame, &meta, lut_ptr);
    if (input.empty()) {
        return {};
    }

    const std::vector<int64_t> in_shape = {1, 3, kInputH, kInputW};
    std::vector<float> out_data;
    std::vector<int64_t> out_shape;
    if (!session_.run_float("images", input.data(), in_shape, "output0", out_data, out_shape)) {
        return {};
    }
    if (out_data.empty()) {
        return {};
    }

    std::size_t expected = 1u;
    for (int64_t dim : out_shape) {
        if (dim <= 0) {
            return {};
        }
        expected *= static_cast<std::size_t>(dim);
    }
    if (out_data.size() < expected) {
        return {};
    }
    if (infer_ok != nullptr) {
        *infer_ok = true;
    }
    return decode_output(out_data.data(), out_shape, meta, conf_fish, conf_gold, nms_iou);
}

std::vector<FishDetBox> FishDetectorOnnx::detect_in_roi(const ImageView& bgr_frame,
                                                        const Rect& roi_rect,
                                                        double conf_fish,
                                                        double conf_gold,
                                                        double nms_iou,
                                                        const ImageView& water_mask_small,
                                                        const ImageView& pier_mask_small,
                                                        const FishRoiPreprocessOptions& opts,
                                                        bool* infer_ok) const {
    if (infer_ok != nullptr) {
        *infer_ok = false;
    }
    if (!ready()) {
        return {};
    }
    FishDetLutTable lut_table{};
    const FishDetLutTable* lut_ptr = nullptr;
    if (lut_controller_.is_enabled()) {
        lut_table = lut_controller_.observe_and_get_lut(bgr_frame, roi_rect, water_mask_small);
        if (!lut_table.is_identity) {
            lut_ptr = &lut_table;
        }
    }
    FishLetterboxMeta meta{};
    const std::vector<float> input = preprocess_letterbox_roi(
        bgr_frame, roi_rect, &meta, water_mask_small, pier_mask_small, opts, lut_ptr);
    if (input.empty()) {
        return {};
    }

    const std::vector<int64_t> in_shape = {1, 3, kInputH, kInputW};
    std::vector<float> out_data;
    std::vector<int64_t> out_shape;
    if (!session_.run_float("images", input.data(), in_shape, "output0", out_data, out_shape)) {
        return {};
    }
    if (out_data.empty()) {
        return {};
    }

    std::size_t expected = 1u;
    for (int64_t dim : out_shape) {
        if (dim <= 0) {
            return {};
        }
        expected *= static_cast<std::size_t>(dim);
    }
    if (out_data.size() < expected) {
        return {};
    }
    if (infer_ok != nullptr) {
        *infer_ok = true;
    }
    return decode_output(out_data.data(), out_shape, meta, conf_fish, conf_gold, nms_iou);
}

std::vector<FishDetBox> FishDetectorOnnx::detect_with_ocean_mask(const ImageView& bgr_frame,
                                                                 const ImageView& ocean_mask_small,
                                                                 const ImageView& pier_mask_small,
                                                                 double conf_fish,
                                                                 double conf_gold,
                                                                 double nms_iou,
                                                                 bool fallback_full_frame,
                                                                 const FishRoiPreprocessOptions& opts,
                                                                 Rect* out_used_roi,
                                                                 bool* infer_ok) const {
    if (infer_ok != nullptr) {
        *infer_ok = false;
    }
    if (!ready() || bgr_frame.empty() || bgr_frame.channels() < 3) {
        return {};
    }
    const auto roi = compute_ocean_search_roi(ocean_mask_small, bgr_frame.width(), bgr_frame.height(), opts);
    if (roi.has_value()) {
        if (out_used_roi != nullptr) {
            *out_used_roi = *roi;
        }
        return detect_in_roi(
            bgr_frame, *roi, conf_fish, conf_gold, nms_iou, ocean_mask_small, pier_mask_small, opts, infer_ok);
    }
    if (!fallback_full_frame) {
        if (infer_ok != nullptr) {
            *infer_ok = true;
        }
        return {};
    }
    if (out_used_roi != nullptr) {
        *out_used_roi = Rect{0, 0, bgr_frame.width(), bgr_frame.height()};
    }
    return detect(bgr_frame, conf_fish, conf_gold, nms_iou, infer_ok);
}

// ============================================================================
// BeachDetectorAI (15-class full-frame & crop YOLO detector)
// ============================================================================

const char* beach_class_to_string(int class_id) noexcept {
    switch (class_id) {
    case kBeachClassShrimp: return "shrimp";
    case kBeachClassCrab: return "crab";
    case kBeachClassHermitCrab: return "hermit_crab";
    case kBeachClassSeaUrchin: return "sea_urchin";
    case kBeachClassShell: return "shell";
    case kBeachClassLangoustine: return "langoustine";
    case kBeachClassLangoustineFront: return "langoustine_front";
    case kBeachClassClawedLobster: return "clawed_lobster";
    case kBeachClassClawedLobsterFront: return "clawed_lobster_front";
    case kBeachClassClawedLobsterRaised: return "clawed_lobster_raised";
    case kBeachClassSpinyLobster: return "spiny_lobster";
    case kBeachClassUnknown: return "unknown";
    case kBeachClassOther: return "other";
    case kBeachClassFishShadow: return "fish_shadow";
    case kBeachClassReefRock: return "reef_rock";
    default: return "unknown";
    }
}

BeachDetectorAI::BeachDetectorAI(int default_input_w, int default_input_h) noexcept
    : default_input_w_(std::max(32, default_input_w)),
      default_input_h_(std::max(32, default_input_h)),
      input_w_(std::max(32, default_input_w)),
      input_h_(std::max(32, default_input_h)) {}

bool BeachDetectorAI::load(const std::filesystem::path& model_path,
                           int intra_threads,
                           std::string* err_out) {
    input_w_ = default_input_w_;
    input_h_ = default_input_h_;
    if (!session_.load(model_path, intra_threads, err_out)) {
        return false;
    }
    // 运行时从 ORT 模型输入签名动态读取 H/W（兼容 [1,3,544,960] 与 [1,3,384,384]）。
    const std::vector<int64_t> shape = session_.input_shape(0);
    if (shape.size() == 4u && shape[2] > 0 && shape[3] > 0) {
        input_h_ = static_cast<int>(shape[2]);
        input_w_ = static_cast<int>(shape[3]);
    }
    return true;
}

void BeachDetectorAI::reset() noexcept {
    session_.reset();
    input_w_ = default_input_w_;
    input_h_ = default_input_h_;
}

Rect BeachDetectorAI::compute_crop_rect(int frame_w,
                                        int frame_h,
                                        Point center_xy,
                                        int crop_size) noexcept {
    if (frame_w <= 0 || frame_h <= 0) {
        return {};
    }
    const int min_dim = std::min(frame_w, frame_h);
    const int lo = std::min(128, min_dim);
    const int side = std::clamp(crop_size, lo, min_dim);
    const int cx0 = std::clamp(center_xy.x - side / 2, 0, std::max(0, frame_w - side));
    const int cy0 = std::clamp(center_xy.y - side / 2, 0, std::max(0, frame_h - side));
    return Rect{cx0, cy0, side, side};
}

std::vector<float> BeachDetectorAI::letterbox_bgr(const ImageView& bgr_frame,
                                                  int input_w,
                                                  int input_h,
                                                  BeachLetterboxMeta* out_meta,
                                                  int offset_x,
                                                  int offset_y,
                                                  int clip_w,
                                                  int clip_h) {
    BeachLetterboxMeta meta{};
    meta.input_w = input_w;
    meta.input_h = input_h;
    if (bgr_frame.empty() || bgr_frame.channels() < 3 || input_w <= 0 || input_h <= 0) {
        if (out_meta != nullptr) {
            *out_meta = meta;
        }
        return {};
    }

    const int sw = bgr_frame.width();
    const int sh = bgr_frame.height();
    const double scale = std::min(static_cast<double>(input_w) / static_cast<double>(sw),
                                  static_cast<double>(input_h) / static_cast<double>(sh));
    const int nw = std::clamp(static_cast<int>(std::lround(static_cast<double>(sw) * scale)), 1, input_w);
    const int nh = std::clamp(static_cast<int>(std::lround(static_cast<double>(sh) * scale)), 1, input_h);
    const int pad_x = (input_w - nw) / 2;
    const int pad_y = (input_h - nh) / 2;

    meta.src_w = sw;
    meta.src_h = sh;
    meta.resized_w = nw;
    meta.resized_h = nh;
    meta.pad_x = pad_x;
    meta.pad_y = pad_y;
    meta.scale = scale;
    meta.offset_x = offset_x;
    meta.offset_y = offset_y;
    meta.clip_w = (clip_w > 0) ? clip_w : (offset_x + sw);
    meta.clip_h = (clip_h > 0) ? clip_h : (offset_y + sh);
    if (out_meta != nullptr) {
        *out_meta = meta;
    }

    const Image resized = resize(bgr_frame, nw, nh, InterpMode::Bilinear);
    if (resized.empty()) {
        return {};
    }

    const std::size_t plane = static_cast<std::size_t>(input_w) * static_cast<std::size_t>(input_h);
    std::vector<float> tensor(3u * plane, kLetterboxPadFloat);
    float* dst_r = tensor.data();
    float* dst_g = dst_r + plane;
    float* dst_b = dst_g + plane;

    const int rc = resized.channels();
    for (int y = 0; y < nh; ++y) {
        const std::uint8_t* srow = resized.row(y);
        const std::size_t dst_row = static_cast<std::size_t>(pad_y + y) * static_cast<std::size_t>(input_w) +
                                    static_cast<std::size_t>(pad_x);
        for (int x = 0; x < nw; ++x) {
            const std::uint8_t* sp = srow + static_cast<std::size_t>(x) * static_cast<std::size_t>(rc);
            const std::size_t idx = dst_row + static_cast<std::size_t>(x);
            dst_r[idx] = static_cast<float>(sp[2]) * kInv255;
            dst_g[idx] = static_cast<float>(sp[1]) * kInv255;
            dst_b[idx] = static_cast<float>(sp[0]) * kInv255;
        }
    }
    return tensor;
}

std::vector<BeachDetection> BeachDetectorAI::nms_per_class(std::vector<BeachDetection> candidates, float nms_iou) {
    if (candidates.empty()) {
        return {};
    }
    std::stable_sort(candidates.begin(), candidates.end(), [](const BeachDetection& a, const BeachDetection& b) {
        if (a.confidence != b.confidence) return a.confidence > b.confidence;
        if (a.class_id != b.class_id) return a.class_id < b.class_id;
        if (a.x1 != b.x1) return a.x1 < b.x1;
        return a.y1 < b.y1;
    });

    auto det_iou = [](const BeachDetection& a, const BeachDetection& b) noexcept -> double {
        const double ix0 = std::max(a.x1, b.x1);
        const double iy0 = std::max(a.y1, b.y1);
        const double ix1 = std::min(a.x2, b.x2);
        const double iy1 = std::min(a.y2, b.y2);
        const double iw = std::max(0.0, ix1 - ix0);
        const double ih = std::max(0.0, iy1 - iy0);
        const double inter = iw * ih;
        const double denom = a.width() * a.height() + b.width() * b.height() - inter;
        return (denom > 1e-12) ? (inter / denom) : 0.0;
    };

    std::vector<BeachDetection> kept;
    kept.reserve(candidates.size());
    std::vector<std::uint8_t> suppressed(candidates.size(), 0);
    const double iou_thr = static_cast<double>(nms_iou);
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (suppressed[i] != 0) continue;
        kept.push_back(candidates[i]);
        for (std::size_t j = i + 1; j < candidates.size(); ++j) {
            if (suppressed[j] != 0 || candidates[i].class_id != candidates[j].class_id) continue;
            if (det_iou(candidates[i], candidates[j]) > iou_thr) {
                suppressed[j] = 1;
            }
        }
    }
    return kept;
}

std::vector<BeachDetection> BeachDetectorAI::decode_yolo15(const float* raw_output,
                                                           const std::vector<int64_t>& out_shape,
                                                           const BeachLetterboxMeta& meta,
                                                           float conf,
                                                           float nms_iou) {
    if (raw_output == nullptr || meta.scale <= 0.0 || meta.src_w <= 0 || meta.src_h <= 0) {
        return {};
    }
    int64_t d0 = 0;
    int64_t d1 = 0;
    if (out_shape.size() == 3u && out_shape[0] == 1) {
        d0 = out_shape[1];
        d1 = out_shape[2];
    } else if (out_shape.size() == 2u) {
        d0 = out_shape[0];
        d1 = out_shape[1];
    } else {
        return {};
    }
    if (d0 <= 0 || d1 <= 0) {
        return {};
    }

    // 标准输出为 [1, 19, N] (channels_first=true)，同时兼容微型单测张量 [1, N, 19]。
    constexpr int64_t kExpectedAttrs = 4 + kNumClasses;
    bool channels_first = true;
    if (d0 == kExpectedAttrs && d1 != kExpectedAttrs) {
        channels_first = true;
    } else if (d1 == kExpectedAttrs && d0 != kExpectedAttrs) {
        channels_first = false;
    } else {
        channels_first = (d0 <= d1);
    }

    const std::size_t num_attrs = static_cast<std::size_t>(channels_first ? d0 : d1);
    const std::size_t num_anchors = static_cast<std::size_t>(channels_first ? d1 : d0);
    if (num_attrs < 5u || num_anchors == 0u) {
        return {};
    }
    const std::size_t num_classes = std::min(static_cast<std::size_t>(kNumClasses), num_attrs - 4u);

    auto at = [&](std::size_t attr, std::size_t anchor) -> float {
        const std::size_t idx = channels_first ? (attr * num_anchors + anchor) : (anchor * num_attrs + attr);
        return raw_output[idx];
    };

    const double inv_scale = 1.0 / meta.scale;
    const double ox_base = static_cast<double>(meta.offset_x);
    const double oy_base = static_cast<double>(meta.offset_y);
    const double clip_x0 = std::max(0.0, ox_base);
    const double clip_y0 = std::max(0.0, oy_base);
    const double clip_x1 = static_cast<double>(meta.clip_w > 0 ? meta.clip_w : (meta.offset_x + meta.src_w));
    const double clip_y1 = static_cast<double>(meta.clip_h > 0 ? meta.clip_h : (meta.offset_y + meta.src_h));

    std::vector<BeachDetection> candidates;
    for (std::size_t i = 0; i < num_anchors; ++i) {
        int best_cls = -1;
        float best_score = -1.0f;
        for (std::size_t c = 0; c < num_classes; ++c) {
            const float s = at(4u + c, i);
            if (std::isfinite(s) && s > best_score) {
                best_score = s;
                best_cls = static_cast<int>(c);
            }
        }
        if (best_cls < 0 || best_score < conf) {
            continue;
        }

        const double cx = static_cast<double>(at(0, i));
        const double cy = static_cast<double>(at(1, i));
        const double bw = static_cast<double>(at(2, i));
        const double bh = static_cast<double>(at(3, i));
        if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(bw) || !std::isfinite(bh) ||
            bw <= 0.0 || bh <= 0.0) {
            continue;
        }

        const double ox = ox_base + (cx - static_cast<double>(meta.pad_x)) * inv_scale;
        const double oy = oy_base + (cy - static_cast<double>(meta.pad_y)) * inv_scale;
        const double ow = bw * inv_scale;
        const double oh = bh * inv_scale;

        const double x1 = std::clamp(ox - ow * 0.5, clip_x0, clip_x1);
        const double y1 = std::clamp(oy - oh * 0.5, clip_y0, clip_y1);
        const double x2 = std::clamp(ox + ow * 0.5, clip_x0, clip_x1);
        const double y2 = std::clamp(oy + oh * 0.5, clip_y0, clip_y1);
        if (x2 <= x1 || y2 <= y1) {
            continue;
        }

        BeachDetection det{};
        det.class_id = best_cls;
        det.confidence = best_score;
        det.x1 = x1;
        det.y1 = y1;
        det.x2 = x2;
        det.y2 = y2;
        det.warning_class_id = is_beach_lobster_warning(best_cls) ? best_cls : -1;
        candidates.push_back(det);
    }

    return nms_per_class(std::move(candidates), nms_iou);
}

std::vector<BeachDetection> BeachDetectorAI::detect(const ImageView& bgr_frame,
                                                    float conf,
                                                    float nms_iou) const {
    if (!ready() || bgr_frame.empty() || bgr_frame.channels() < 3) {
        return {};
    }
    BeachLetterboxMeta meta{};
    const std::vector<float> input = letterbox_bgr(
        bgr_frame, input_w_, input_h_, &meta, 0, 0, bgr_frame.width(), bgr_frame.height());
    if (input.empty()) {
        return {};
    }

    const std::vector<int64_t> in_shape = {1, 3, input_h_, input_w_};
    std::vector<float> out_data;
    std::vector<int64_t> out_shape;
    if (!session_.run_float("images", input.data(), in_shape, "output0", out_data, out_shape) || out_data.empty()) {
        return {};
    }
    std::size_t expected = 1u;
    for (int64_t dim : out_shape) {
        if (dim <= 0) return {};
        expected *= static_cast<std::size_t>(dim);
    }
    if (out_data.size() < expected) {
        return {};
    }
    return decode_yolo15(out_data.data(), out_shape, meta, conf, nms_iou);
}

std::vector<BeachDetection> BeachDetectorAI::detect_crop(const ImageView& bgr_frame,
                                                         Point center_xy,
                                                         int crop_size,
                                                         float conf,
                                                         float nms_iou) const {
    if (!ready() || bgr_frame.empty() || bgr_frame.channels() < 3) {
        return {};
    }
    const Rect crop_rect = compute_crop_rect(bgr_frame.width(), bgr_frame.height(), center_xy, crop_size);
    if (crop_rect.empty()) {
        return {};
    }
    const ImageView sub = bgr_frame.subview(crop_rect);
    if (sub.empty()) {
        return {};
    }

    BeachLetterboxMeta meta{};
    const std::vector<float> input = letterbox_bgr(
        sub, input_w_, input_h_, &meta, crop_rect.x, crop_rect.y, bgr_frame.width(), bgr_frame.height());
    if (input.empty()) {
        return {};
    }

    const std::vector<int64_t> in_shape = {1, 3, input_h_, input_w_};
    std::vector<float> out_data;
    std::vector<int64_t> out_shape;
    if (!session_.run_float("images", input.data(), in_shape, "output0", out_data, out_shape) || out_data.empty()) {
        return {};
    }
    std::size_t expected = 1u;
    for (int64_t dim : out_shape) {
        if (dim <= 0) return {};
        expected *= static_cast<std::size_t>(dim);
    }
    if (out_data.size() < expected) {
        return {};
    }
    return decode_yolo15(out_data.data(), out_shape, meta, conf, nms_iou);
}

// ============================================================================
// 模型精度变体解析与 CoastalAiBundle
// ============================================================================

namespace {

constexpr std::uint64_t kMinValidOnnxBytes = 8u;

std::string normalize_model_dir(std::string_view dir) {
    std::string out(dir);
    std::replace(out.begin(), out.end(), '\\', '/');
    while (!out.empty() && out.front() == '/') {
        out.erase(out.begin());
    }
    while (!out.empty() && out.back() == '/') {
        out.pop_back();
    }
    return out;
}

std::string join_model_rel(const std::string& clean_dir, const std::string& filename) {
    if (clean_dir.empty()) {
        return filename;
    }
    return clean_dir + "/" + filename;
}

std::string to_ascii_lower(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char ch : text) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

bool is_valid_onnx_candidate_file(const std::filesystem::path& path) {
    const OnnxModelDescriptor desc = inspect_onnx_model_descriptor(path);
    return desc.exists && desc.size_bytes >= kMinValidOnnxBytes && desc.has_magic_ok;
}

std::vector<std::string> build_precision_candidates(const ResourceResolver& resolver,
                                                    const std::string& clean_dir,
                                                    std::string_view stem,
                                                    ModelPrecision precision) {
    const std::string s(stem);
    std::vector<std::string> names;
    switch (precision) {
    case ModelPrecision::Fp32:
    case ModelPrecision::Auto:
        names.push_back(s + ".onnx");
        names.push_back(s + "_fp32.onnx");
        break;
    case ModelPrecision::Fp16:
        names.push_back(s + "_fp16.onnx");
        names.push_back(s + "_fp16_weights.onnx");
        break;
    case ModelPrecision::Int8: {
        names.push_back(s + "_int8.onnx");
        names.push_back(s + "_int8_qdq_balanced.onnx");
        names.push_back(s + "_int8_qdq_hiacc.onnx");
        names.push_back(s + "_int8_qdq_fast.onnx");

        // 动态补充其余 <stem>_int8*.onnx，按 ASCII 字典序稳定排列，避免不同文件系统枚举顺序漂移。
        const std::string prefix_lower = to_ascii_lower(s + "_int8");
        std::set<std::string> known_lower;
        for (const auto& k : names) {
            known_lower.insert(to_ascii_lower(k));
        }
        std::set<std::string> extra_names;
        for (const auto& dir_path : resolver.model_search_dirs(clean_dir)) {
            std::error_code ec;
            for (const auto& entry : std::filesystem::directory_iterator(dir_path, ec)) {
                if (ec) {
                    break;
                }
                std::error_code f_ec;
                if (!entry.is_regular_file(f_ec) || f_ec) {
                    continue;
                }
                const std::string fname = entry.path().filename().string();
                const std::string fname_lower = to_ascii_lower(fname);
                if (fname_lower.size() > prefix_lower.size() + 5u &&
                    fname_lower.rfind(prefix_lower, 0) == 0 &&
                    fname_lower.compare(fname_lower.size() - 5u, 5u, ".onnx") == 0 &&
                    known_lower.find(fname_lower) == known_lower.end()) {
                    extra_names.insert(fname);
                }
            }
        }
        for (const auto& extra : extra_names) {
            names.push_back(extra);
        }
        break;
    }
    }
    return names;
}

bool try_pick_precision(const ResourceResolver& resolver,
                        const std::string& clean_dir,
                        std::string_view stem,
                        ModelPrecision precision,
                        ResolvedModelVariant& out,
                        bool& saw_corrupt,
                        std::string& corrupt_file) {
    const auto candidates = build_precision_candidates(resolver, clean_dir, stem, precision);
    for (const auto& fname : candidates) {
        const std::string rel = join_model_rel(clean_dir, fname);
        const auto resolved_path = resolver.resolve_model(rel);
        if (!resolved_path.has_value()) {
            continue;
        }
        if (is_valid_onnx_candidate_file(*resolved_path)) {
            out.path = *resolved_path;
            out.rel_path = rel;
            out.filename = fname;
            out.resolved = precision;
            return true;
        }
        saw_corrupt = true;
        if (corrupt_file.empty()) {
            corrupt_file = fname;
        }
    }
    return false;
}

std::string read_env_str_or_default(const char* key, const char* fallback) noexcept {
    const char* v = std::getenv(key);
    return (v != nullptr && v[0] != '\0') ? std::string(v) : std::string(fallback);
}

std::string format_model_status_tag(const CoastalAiModelLoadStatus& st) {
    if (!st.ready) {
        return "absent";
    }
    std::string tag = "ready:";
    tag += st.filename.empty() ? "unknown" : st.filename;
    tag += "(";
    tag += model_precision_to_string(st.resolved);
    tag += ",";
    tag += std::to_string(st.intra_threads);
    tag += "T";
    if (st.fell_back) {
        tag += ",fallback";
    }
    tag += ")";
    return tag;
}

std::vector<std::string> build_search_dirs(std::string_view primary_dir,
                                           const std::vector<std::string_view>& fallback_dirs) {
    std::vector<std::string> dirs;
    auto push_unique = [&](std::string_view raw) {
        std::string clean = normalize_model_dir(raw);
        if (std::find(dirs.begin(), dirs.end(), clean) == dirs.end()) {
            dirs.push_back(std::move(clean));
        }
    };
    push_unique(primary_dir);
    for (std::string_view fb : fallback_dirs) {
        push_unique(fb);
    }
    return dirs;
}

bool try_pick_precision_across_dirs(const ResourceResolver& resolver,
                                    const std::vector<std::string>& search_dirs,
                                    std::string_view stem,
                                    ModelPrecision precision,
                                    ResolvedModelVariant& out,
                                    bool& saw_corrupt,
                                    std::string& corrupt_file) {
    for (const auto& clean_dir : search_dirs) {
        if (try_pick_precision(resolver, clean_dir, stem, precision, out, saw_corrupt, corrupt_file)) {
            return true;
        }
    }
    return false;
}

template <typename ModelT>
bool load_single_model_with_fallback(ModelT& model,
                                     const ResourceResolver& resolver,
                                     const char* model_id,
                                     std::string_view dir,
                                     const std::vector<std::string_view>& fallback_dirs,
                                     std::string_view stem,
                                     std::string_view precision_pref,
                                     int threads,
                                     CoastalAiModelLoadStatus& out_status,
                                     std::vector<std::string>* diag_warnings) {
    out_status = {};
    out_status.model_id = model_id;
    out_status.requested = parse_model_precision(precision_pref);
    out_status.intra_threads = std::max(1, threads);

    const ResolvedModelVariant primary =
        resolve_model_variant(resolver, dir, fallback_dirs, stem, precision_pref);
    if (primary.path.empty()) {
        model.reset();
        out_status.fell_back = primary.fell_back;
        out_status.fallback_reason = primary.fallback_reason;
        if (primary.fell_back && diag_warnings != nullptr) {
            diag_warnings->push_back(std::string(model_id) + " 选定精度 " +
                                     model_precision_to_string(out_status.requested) +
                                     " 不可用(" + primary.fallback_reason + ")，且无可用默认模型");
        }
        return false;
    }

    if (primary.fell_back && diag_warnings != nullptr) {
        diag_warnings->push_back(std::string(model_id) + " 选定精度 " +
                                 model_precision_to_string(out_status.requested) +
                                 " 不可用(" + primary.fallback_reason + ")，已回退 " + primary.filename);
    }

    std::string load_err;
    if (model.load(primary.path, out_status.intra_threads, &load_err)) {
        out_status.resolved = primary.resolved;
        out_status.filename = primary.filename;
        out_status.rel_path = primary.rel_path;
        out_status.ready = true;
        out_status.fell_back = primary.fell_back;
        out_status.fallback_reason = primary.fallback_reason;
        return true;
    }

    // 若所选变体在 ORT 会话构建期加载失败，依次回退同模型其他可用变体（FP32 -> FP16 -> INT8），
    // 兼顾双变体回退 FP32 与仅内置 INT8 标准包下损坏 FP32 覆盖回退 INT8 的安全性。
    const char* fallback_prefs[] = {"fp32", "fp16", "int8"};
    for (const char* fb_pref : fallback_prefs) {
        const ResolvedModelVariant fallback_variant =
            resolve_model_variant(resolver, dir, fallback_dirs, stem, fb_pref);
        if (fallback_variant.path.empty() || fallback_variant.path == primary.path) {
            continue;
        }
        std::string fb_err;
        if (model.load(fallback_variant.path, out_status.intra_threads, &fb_err)) {
            out_status.resolved = fallback_variant.resolved;
            out_status.filename = fallback_variant.filename;
            out_status.rel_path = fallback_variant.rel_path;
            out_status.ready = true;
            out_status.fell_back = true;
            out_status.fallback_reason = "ort_load_failed";
            out_status.load_error = load_err;
            if (diag_warnings != nullptr) {
                diag_warnings->push_back(std::string(model_id) + " 变体 " + primary.filename +
                                         " 加载失败(" + load_err + ")，已回退默认 " + fallback_variant.filename);
            }
            return true;
        }
        load_err += "; fallback(" + fallback_variant.filename + "): " + fb_err;
    }

    model.reset();
    out_status.resolved = primary.resolved;
    out_status.filename = primary.filename;
    out_status.rel_path = primary.rel_path;
    out_status.fell_back = primary.fell_back;
    out_status.fallback_reason = primary.fallback_reason;
    out_status.load_error = load_err;
    if (diag_warnings != nullptr) {
        diag_warnings->push_back(std::string(model_id) + " 模型加载失败(" + primary.filename + "): " + load_err);
    }
    return false;
}

// inland_seg / inland_seg_v4 的 "auto" 核数感知策略：
// - 低核预算（<=1 核）优先 INT8；
// - 高核预算（>1 核）若存在 FP32 扩展（<stem>.onnx）则保持 FP32，若仅内置 INT8（标准包）则无缝加载 INT8 且零警告；
// - 用户显式指定 fp32/fp16/int8 时 100% 尊重原配置。
bool load_inland_seg_with_auto_budget(InlandSegmenterAI& model,
                                      const ResourceResolver& resolver,
                                      std::string_view precision_pref,
                                      int threads,
                                      CoastalAiModelLoadStatus& out_status,
                                      std::vector<std::string>* diag_warnings,
                                      const char* model_id = "inland_seg",
                                      std::string_view stem = "inland_seg") {
    const int safe_threads = std::max(1, threads);
    const ModelPrecision orig_req = parse_model_precision(precision_pref);
    std::string_view effective_pref = precision_pref;
    bool auto_overridden = false;
    if (orig_req == ModelPrecision::Auto) {
        if (safe_threads <= 1) {
            const ResolvedModelVariant int8_probe =
                resolve_model_variant(resolver, "inland", {}, stem, "int8");
            if (!int8_probe.path.empty() && int8_probe.resolved == ModelPrecision::Int8 && !int8_probe.fell_back) {
                effective_pref = "int8";
                auto_overridden = true;
            }
        } else {
            const ResolvedModelVariant fp32_probe =
                resolve_model_variant(resolver, "inland", {}, stem, "fp32");
            if (!fp32_probe.path.empty() && fp32_probe.resolved == ModelPrecision::Fp32 && !fp32_probe.fell_back) {
                effective_pref = "fp32";
                auto_overridden = true;
            }
        }
    }
    const bool ok = load_single_model_with_fallback(
        model, resolver, model_id, "inland", {}, stem,
        effective_pref, safe_threads, out_status, diag_warnings);
    if (auto_overridden) {
        out_status.requested = ModelPrecision::Auto;
    }
    return ok;
}

} // namespace

std::string normalize_inland_line_model(std::string_view raw) {
    std::string norm;
    norm.reserve(raw.size());
    for (unsigned char ch : raw) {
        if (!std::isspace(ch)) {
            norm.push_back(static_cast<char>(std::tolower(ch)));
        }
    }
    if (norm.empty() || norm == "v7") {
        return "v7";
    }
    if (norm == "v6") {
        return "v6";
    }
    if (norm == "v4") {
        return "v4";
    }
    return {};
}

InlandLineModelSpec inland_line_model_spec(std::string_view version) noexcept {
    if (version == "v6" || version == "V6") {
        return InlandLineModelSpec{"v6", "inland_seg", "inland_seg"};
    }
    if (version == "v4" || version == "V4") {
        return InlandLineModelSpec{"v4", "inland_seg_v4", "inland_seg_v4"};
    }
    return InlandLineModelSpec{"v7", "inland_seg_v7", "inland_seg_v7"};
}

ResolvedModelVariant resolve_model_variant(const ResourceResolver& resolver,
                                           std::string_view dir,
                                           std::string_view stem,
                                           std::string_view precision_pref) {
    return resolve_model_variant(resolver, dir, {}, stem, precision_pref);
}

ResolvedModelVariant resolve_model_variant(const ResourceResolver& resolver,
                                           std::string_view primary_dir,
                                           const std::vector<std::string_view>& fallback_dirs,
                                           std::string_view stem,
                                           std::string_view precision_pref) {
    ResolvedModelVariant out{};
    out.requested = parse_model_precision(precision_pref);
    if (stem.empty()) {
        return out;
    }

    const std::vector<std::string> search_dirs = build_search_dirs(primary_dir, fallback_dirs);
    bool saw_corrupt = false;
    std::string corrupt_file;

    if (out.requested == ModelPrecision::Int8 || out.requested == ModelPrecision::Fp16) {
        if (try_pick_precision_across_dirs(resolver, search_dirs, stem, out.requested, out, saw_corrupt, corrupt_file)) {
            return out;
        }
        out.fell_back = true;
        out.fallback_reason = saw_corrupt
                                  ? ("variant_corrupt:" + corrupt_file)
                                  : std::string("variant_missing");

        // 优先回退默认 FP32，再兜底另一可用精度。
        const ModelPrecision other =
            (out.requested == ModelPrecision::Int8) ? ModelPrecision::Fp16 : ModelPrecision::Int8;
        bool ignored_corrupt = false;
        std::string ignored_file;
        if (try_pick_precision_across_dirs(resolver, search_dirs, stem, ModelPrecision::Fp32, out, ignored_corrupt, ignored_file)) {
            return out;
        }
        (void)try_pick_precision_across_dirs(resolver, search_dirs, stem, other, out, ignored_corrupt, ignored_file);
        return out;
    }

    // Auto：默认主力优先 INT8 -> FP16 -> FP32，兼容仅内置 INT8 的标准包与多变体环境（任一命中不标 fell_back）。
    if (out.requested == ModelPrecision::Auto) {
        if (try_pick_precision_across_dirs(resolver, search_dirs, stem, ModelPrecision::Int8, out, saw_corrupt, corrupt_file) ||
            try_pick_precision_across_dirs(resolver, search_dirs, stem, ModelPrecision::Fp16, out, saw_corrupt, corrupt_file) ||
            try_pick_precision_across_dirs(resolver, search_dirs, stem, ModelPrecision::Fp32, out, saw_corrupt, corrupt_file)) {
            return out;
        }
        if (saw_corrupt) {
            out.fell_back = true;
            out.fallback_reason = "variant_corrupt:" + corrupt_file;
        }
        return out;
    }

    // 显式 Fp32：优先 <stem>.onnx > <stem>_fp32.onnx，缺失或损坏时回退 fp16 -> int8。
    if (try_pick_precision_across_dirs(resolver, search_dirs, stem, ModelPrecision::Fp32, out, saw_corrupt, corrupt_file)) {
        return out;
    }

    bool ignored_corrupt = false;
    std::string ignored_file;
    if (try_pick_precision_across_dirs(resolver, search_dirs, stem, ModelPrecision::Fp16, out, ignored_corrupt, ignored_file) ||
        try_pick_precision_across_dirs(resolver, search_dirs, stem, ModelPrecision::Int8, out, ignored_corrupt, ignored_file)) {
        out.fell_back = true;
        out.fallback_reason = saw_corrupt
                                  ? ("variant_corrupt:" + corrupt_file)
                                  : std::string("variant_missing");
        return out;
    }

    if (saw_corrupt) {
        out.fell_back = true;
        out.fallback_reason = "variant_corrupt:" + corrupt_file;
    }
    return out;
}

CoastalAiLoadOptions CoastalAiLoadOptions::from_env(int real_cores_override) noexcept {
    CoastalAiLoadOptions opts{};
    opts.inference = InferenceConfig::from_env(real_cores_override);
    opts.coastal_seg_precision = read_env_str_or_default("PETIT_MODEL_PRECISION_COASTAL_SEG", "auto");
    opts.fish_det_precision = read_env_str_or_default("PETIT_MODEL_PRECISION_FISH_DET", "auto");
    opts.reticle_cls_precision = read_env_str_or_default("PETIT_MODEL_PRECISION_RETICLE_CLS", "auto");
    opts.inland_seg_precision = read_env_str_or_default("PETIT_MODEL_PRECISION_INLAND_SEG", "auto");
    opts.beach_seg_precision = read_env_str_or_default("PETIT_MODEL_PRECISION_BEACH_SEG", "auto");
    opts.beachcombing_det_precision = read_env_str_or_default("PETIT_MODEL_PRECISION_BEACHCOMBING_DET", "auto");
    opts.beachcombing_det_crop_precision =
        read_env_str_or_default("PETIT_MODEL_PRECISION_BEACHCOMBING_DET_CROP", "auto");
    opts.fish_det_lut = fish_det_lut_config_from_env();
    opts.fish_det_lut_enabled = opts.fish_det_lut.enabled;
    return opts;
}

std::string CoastalAiLoadReport::format_diag_summary() const {
    return "real_cores=" + std::to_string(inference.real_cpu_cores) +
           " hard_cap=" + std::to_string(inference.hard_cap_threads) +
           " cfg_threads=" + std::to_string(inference.configured_threads) +
           " budget=" + std::to_string(inference.effective_budget()) +
           " mode=" + std::string(allow_parallel ? "parallel" : "serial") +
           " reticle_cls=" + format_model_status_tag(reticle) +
           " coastal_seg=" + format_model_status_tag(coastal_seg) +
           " fish_det=" + format_model_status_tag(fish_det) +
           " inland_seg=" + format_model_status_tag(inland_seg) +
           (active_inland_version.empty() ? std::string{} : ("[" + active_inland_version + "]")) +
           " beach_seg=" + format_model_status_tag(beach_seg) +
           " beachcombing_det=" + format_model_status_tag(beachcombing_det) +
           " beachcombing_det_crop=" + format_model_status_tag(beachcombing_det_crop);
}

namespace {

bool load_inland_seg_chain(InlandSegmenterAI& model,
                           const ResourceResolver& resolver,
                           std::string_view requested_version,
                           std::string_view precision_pref,
                           int threads,
                           CoastalAiModelLoadStatus& out_status,
                           std::string& active_version_out,
                           std::vector<std::string>* diag_warnings,
                           bool* version_fell_back_out = nullptr) {
    if (version_fell_back_out != nullptr) {
        *version_fell_back_out = false;
    }
    const std::string primary_ver = normalize_inland_line_model(requested_version);
    const std::string req = primary_ver.empty() ? std::string("v7") : primary_ver;

    std::vector<std::string_view> order;
    order.push_back(req);
    for (std::string_view fb : {std::string_view("v7"), std::string_view("v6"), std::string_view("v4")}) {
        if (std::find(order.begin(), order.end(), fb) == order.end()) {
            order.push_back(fb);
        }
    }

    // 切换版本前先释放旧实例，确保单实例按需常驻，避免多版本 ORT 会话并存占内存。
    model.reset();
    active_version_out.clear();

    CoastalAiModelLoadStatus last_status{};
    for (std::size_t i = 0; i < order.size(); ++i) {
        const InlandLineModelSpec spec = inland_line_model_spec(order[i]);
        CoastalAiModelLoadStatus attempt{};
        std::vector<std::string> attempt_warns;
        if (load_inland_seg_with_auto_budget(model,
                                             resolver,
                                             precision_pref,
                                             threads,
                                             attempt,
                                             &attempt_warns,
                                             spec.model_id,
                                             spec.stem)) {
            const bool ver_fell_back = (i > 0);
            if (ver_fell_back) {
                attempt.fell_back = true;
                if (attempt.fallback_reason.empty()) {
                    attempt.fallback_reason = "version_fallback:" + req + "->" + std::string(spec.version);
                }
                if (diag_warnings != nullptr) {
                    diag_warnings->push_back("内陆分割模型 " + req + " 不可用，已自动回退至 " +
                                             std::string(spec.version) + " (" + attempt.filename + ")");
                }
            } else if (diag_warnings != nullptr) {
                for (auto& w : attempt_warns) {
                    diag_warnings->push_back(std::move(w));
                }
            }
            out_status = std::move(attempt);
            active_version_out = spec.version;
            if (version_fell_back_out != nullptr) {
                *version_fell_back_out = ver_fell_back;
            }
            return true;
        }
        if (i == 0) {
            last_status = std::move(attempt);
        }
    }

    out_status = std::move(last_status);
    if (out_status.model_id.empty()) {
        out_status.model_id = inland_line_model_spec(req).model_id;
    }
    return false;
}

} // namespace

bool CoastalAiBundle::load_from_resolver(const ResourceResolver& resolver, int intra_threads) {
    const int threads = std::max(1, intra_threads);
    const bool loaded = load_from_resolver_split(resolver, threads, threads, threads);
    allow_parallel_ = (threads >= 2);
    load_report_.allow_parallel = allow_parallel_;
    return loaded;
}

bool CoastalAiBundle::load_from_resolver_split(const ResourceResolver& resolver,
                                               int seg_threads,
                                               int fish_threads,
                                               int reticle_threads) {
    const int safe_seg = std::max(1, seg_threads);
    const int safe_fish = std::max(1, fish_threads);
    // #836: reticle_cls 为极小分类网络，多核设备上封顶 2 线程以降低线程池同步开销（同时保持 allow_spinning=0）。
    const int safe_reticle = std::min(2, std::max(1, reticle_threads));

    allow_parallel_ = true;
    load_report_ = {};
    load_report_.inference.real_cpu_cores = probe_real_cpu_cores();
    load_report_.inference.hard_cap_threads = std::max(safe_seg + safe_fish, safe_reticle);
    load_report_.inference.configured_threads = load_report_.inference.hard_cap_threads;
    load_report_.allow_parallel = allow_parallel_;
    active_inland_version_.clear();
    deferred_inland_seg_precision_ = "auto";
    deferred_inland_seg_threads_ = safe_seg;

    bool any_loaded = false;
    if (load_single_model_with_fallback(
            reticle, resolver, "reticle_cls", "coastal", {}, "reticle_cls", "auto", safe_reticle, load_report_.reticle, nullptr)) {
        any_loaded = true;
    }
    if (load_single_model_with_fallback(
            segmenter, resolver, "coastal_seg", "coastal", {}, "coastal_seg", "auto", safe_seg, load_report_.coastal_seg, nullptr)) {
        any_loaded = true;
    }
    if (load_single_model_with_fallback(
            fish, resolver, "fish_det", "detect/fishing", {"fishing"}, "fish_det", "auto", safe_fish, load_report_.fish_det, nullptr)) {
        any_loaded = true;
    }
    if (load_inland_seg_chain(
            inland_seg, resolver, "v7", "auto", safe_seg, load_report_.inland_seg, active_inland_version_, nullptr)) {
        load_report_.active_inland_version = active_inland_version_;
        any_loaded = true;
    }
    if (load_single_model_with_fallback(
            beach_seg, resolver, "beach_seg", "coastal", {"beachcombing"}, "beach_seg", "auto", safe_seg, load_report_.beach_seg, nullptr)) {
        any_loaded = true;
    }
    if (load_single_model_with_fallback(
            beach_det, resolver, "beachcombing_det", "detect/beachcombing", {"beachcombing"}, "beachcombing_det", "auto", safe_fish, load_report_.beachcombing_det, nullptr)) {
        any_loaded = true;
    }
    if (load_single_model_with_fallback(
            beach_crop_det, resolver, "beachcombing_det_crop", "detect/beachcombing", {"beachcombing"}, "beachcombing_det_crop", "auto", safe_fish, load_report_.beachcombing_det_crop, nullptr)) {
        any_loaded = true;
    }
    return any_loaded;
}

bool CoastalAiBundle::load_from_resolver_with_options(const ResourceResolver& resolver,
                                                      const CoastalAiLoadOptions& opts,
                                                      std::vector<std::string>* diag_warnings) {
    // 防御性归一化：即使调用方手工构造了超 cap 的 InferenceConfig，仍强制重算 hard_cap 守住 <=50% 红线。
    const InferenceConfig safe_cfg =
        InferenceConfig::from_cores(opts.inference.real_cpu_cores, opts.inference.configured_threads);

    allow_parallel_ = safe_cfg.allow_parallel_dual_model();
    load_report_ = {};
    load_report_.inference = safe_cfg;
    load_report_.allow_parallel = allow_parallel_;
    active_inland_version_.clear();
    deferred_inland_seg_precision_ = opts.inland_seg_precision;
    deferred_inland_seg_threads_ = safe_cfg.effective_budget();
    deferred_beach_det_precision_ = opts.beachcombing_det_precision;
    deferred_beach_crop_precision_ = opts.beachcombing_det_crop_precision;

    bool any_loaded = false;
    // #836: reticle_cls 为极小分类网络，多核设备上封顶 2 线程以降低线程池同步开销（同时保持 allow_spinning=0）。
    const int reticle_threads = std::min(2, safe_cfg.single_model_threads());
    if (load_single_model_with_fallback(reticle,
                                        resolver,
                                        "reticle_cls",
                                        "coastal",
                                        {},
                                        "reticle_cls",
                                        opts.reticle_cls_precision,
                                        reticle_threads,
                                        load_report_.reticle,
                                        diag_warnings)) {
        any_loaded = true;
    }
    if (load_single_model_with_fallback(segmenter,
                                        resolver,
                                        "coastal_seg",
                                        "coastal",
                                        {},
                                        "coastal_seg",
                                        opts.coastal_seg_precision,
                                        safe_cfg.parallel_seg_threads(),
                                        load_report_.coastal_seg,
                                        diag_warnings)) {
        any_loaded = true;
    }
    if (load_single_model_with_fallback(fish,
                                        resolver,
                                        "fish_det",
                                        "detect/fishing",
                                        {"fishing"},
                                        "fish_det",
                                        opts.fish_det_precision,
                                        safe_cfg.parallel_fish_threads(),
                                        load_report_.fish_det,
                                        diag_warnings)) {
        any_loaded = true;
    }
    {
        FishDetLutConfig lut_cfg = opts.fish_det_lut;
        lut_cfg.enabled = opts.fish_det_lut.enabled || opts.fish_det_lut_enabled;
        fish.set_lut_config(lut_cfg);
    }
    if (load_inland_seg_chain(inland_seg,
                              resolver,
                              "v7",
                              opts.inland_seg_precision,
                              safe_cfg.effective_budget(),
                              load_report_.inland_seg,
                              active_inland_version_,
                              diag_warnings)) {
        load_report_.active_inland_version = active_inland_version_;
        any_loaded = true;
    }
    if (opts.enable_beach_seg) {
        if (load_single_model_with_fallback(beach_seg,
                                            resolver,
                                            "beach_seg",
                                            "coastal",
                                            {"beachcombing"},
                                            "beach_seg",
                                            opts.beach_seg_precision,
                                            safe_cfg.effective_budget(),
                                            load_report_.beach_seg,
                                            diag_warnings)) {
            any_loaded = true;
        }
    } else {
        beach_seg.reset();
        load_report_.beach_seg = {};
        load_report_.beach_seg.model_id = "beach_seg";
        load_report_.beach_seg.requested = parse_model_precision(opts.beach_seg_precision);
        load_report_.beach_seg.intra_threads = safe_cfg.effective_budget();
    }
    if (opts.load_beachcombing_detectors) {
        if (load_single_model_with_fallback(beach_det,
                                            resolver,
                                            "beachcombing_det",
                                            "detect/beachcombing",
                                            {"beachcombing"},
                                            "beachcombing_det",
                                            opts.beachcombing_det_precision,
                                            safe_cfg.effective_budget(),
                                            load_report_.beachcombing_det,
                                            diag_warnings)) {
            any_loaded = true;
        }
        if (load_single_model_with_fallback(beach_crop_det,
                                            resolver,
                                            "beachcombing_det_crop",
                                            "detect/beachcombing",
                                            {"beachcombing"},
                                            "beachcombing_det_crop",
                                            opts.beachcombing_det_crop_precision,
                                            safe_cfg.effective_budget(),
                                            load_report_.beachcombing_det_crop,
                                            diag_warnings)) {
            any_loaded = true;
        }
    } else {
        beach_det.reset();
        beach_crop_det.reset();
        load_report_.beachcombing_det = {};
        load_report_.beachcombing_det.model_id = "beachcombing_det";
        load_report_.beachcombing_det.requested = parse_model_precision(opts.beachcombing_det_precision);
        load_report_.beachcombing_det.intra_threads = safe_cfg.effective_budget();

        load_report_.beachcombing_det_crop = {};
        load_report_.beachcombing_det_crop.model_id = "beachcombing_det_crop";
        load_report_.beachcombing_det_crop.requested = parse_model_precision(opts.beachcombing_det_crop_precision);
        load_report_.beachcombing_det_crop.intra_threads = safe_cfg.effective_budget();
    }
    return any_loaded;
}

bool CoastalAiBundle::ensure_beachcombing_detectors_loaded(const ResourceResolver& resolver,
                                                           std::vector<std::string>* diag_warnings) const {
    if (lazy_beach_det_mu_ == nullptr) {
        lazy_beach_det_mu_ = std::make_unique<std::mutex>();
    }
    std::lock_guard<std::mutex> lock(*lazy_beach_det_mu_);
    const int threads = std::max(1, load_report_.inference.effective_budget());
    bool any_ready = beach_det.ready() || beach_crop_det.ready();
    if (!beach_det.ready()) {
        if (load_single_model_with_fallback(beach_det,
                                            resolver,
                                            "beachcombing_det",
                                            "detect/beachcombing",
                                            {"beachcombing"},
                                            "beachcombing_det",
                                            deferred_beach_det_precision_,
                                            threads,
                                            load_report_.beachcombing_det,
                                            diag_warnings)) {
            any_ready = true;
        }
    }
    if (!beach_crop_det.ready()) {
        if (load_single_model_with_fallback(beach_crop_det,
                                            resolver,
                                            "beachcombing_det_crop",
                                            "detect/beachcombing",
                                            {"beachcombing"},
                                            "beachcombing_det_crop",
                                            deferred_beach_crop_precision_,
                                            threads,
                                            load_report_.beachcombing_det_crop,
                                            diag_warnings)) {
            any_ready = true;
        }
    }
    return any_ready;
}

std::string CoastalAiBundle::active_inland_version() const {
    if (lazy_inland_mu_ == nullptr) {
        lazy_inland_mu_ = std::make_unique<std::mutex>();
    }
    std::lock_guard<std::mutex> lock(*lazy_inland_mu_);
    return active_inland_version_;
}

const InlandSegmenterAI* CoastalAiBundle::resolve_inland_segmenter(
    std::string_view line_model,
    const ResourceResolver* resolver,
    bool* used_v4_out,
    std::vector<std::string>* diag_warnings,
    std::string* active_version_out,
    bool* fell_back_out) const {
    if (used_v4_out != nullptr) {
        *used_v4_out = false;
    }
    if (active_version_out != nullptr) {
        active_version_out->clear();
    }
    if (fell_back_out != nullptr) {
        *fell_back_out = false;
    }

    if (lazy_inland_mu_ == nullptr) {
        lazy_inland_mu_ = std::make_unique<std::mutex>();
    }
    std::lock_guard<std::mutex> lock(*lazy_inland_mu_);

    const std::string normalized = normalize_inland_line_model(line_model);
    const std::string requested = normalized.empty() ? std::string("v7") : normalized;

    // 已常驻且正是所选版本时零切换开销直接返回。
    if (inland_seg.ready() && active_inland_version_ == requested) {
        if (used_v4_out != nullptr) {
            *used_v4_out = (active_inland_version_ == "v4");
        }
        if (active_version_out != nullptr) {
            *active_version_out = active_inland_version_;
        }
        return &inland_seg;
    }

    // 有 resolver 时执行单实例按需切换（先释放旧版本再按 所选 -> v7 -> v6 -> v4 回退加载）。
    if (resolver != nullptr) {
        bool ver_fell_back = false;
        const int threads = std::max(1, deferred_inland_seg_threads_);
        if (load_inland_seg_chain(inland_seg,
                                  *resolver,
                                  requested,
                                  deferred_inland_seg_precision_,
                                  threads,
                                  load_report_.inland_seg,
                                  active_inland_version_,
                                  diag_warnings,
                                  &ver_fell_back)) {
            load_report_.active_inland_version = active_inland_version_;
            if (used_v4_out != nullptr) {
                *used_v4_out = (active_inland_version_ == "v4");
            }
            if (active_version_out != nullptr) {
                *active_version_out = active_inland_version_;
            }
            if (fell_back_out != nullptr) {
                *fell_back_out = ver_fell_back;
            }
            return &inland_seg;
        }
        load_report_.active_inland_version.clear();
        return nullptr;
    }

    // 无 resolver 但已有常驻实例时直接复用并标记是否版本回退。
    if (inland_seg.ready()) {
        if (used_v4_out != nullptr) {
            *used_v4_out = (active_inland_version_ == "v4");
        }
        if (active_version_out != nullptr) {
            *active_version_out = active_inland_version_;
        }
        if (fell_back_out != nullptr) {
            *fell_back_out = (!active_inland_version_.empty() && active_inland_version_ != requested);
        }
        return &inland_seg;
    }
    return nullptr;
}

CoastalParallelResult CoastalAiBundle::segment_and_detect_fish_parallel(
    const ImageView& bgr_frame,
    const CoastalSegResult* prev_or_cached_seg,
    const CoastalParallelOptions& opts) const {
    CoastalParallelResult out{};
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return out;
    }

    const auto total_t0 = std::chrono::steady_clock::now();
    const bool has_valid_prev =
        (prev_or_cached_seg != nullptr && !prev_or_cached_seg->ocean_mask.empty() &&
         prev_or_cached_seg->ocean_mask.channels() == 1);

    // 场景 1：静止镜头定点钓鱼复用首帧缓存，零重跑 coastal_seg。
    if (opts.skip_seg_when_cached && has_valid_prev) {
        out.seg = *prev_or_cached_seg;
        out.reused_cached_seg = true;
        if (fish.ready()) {
            const auto ft0 = std::chrono::steady_clock::now();
            Rect used_roi{};
            out.fish_boxes = fish.detect_with_ocean_mask(
                bgr_frame,
                prev_or_cached_seg->ocean_mask.view(),
                prev_or_cached_seg->pier_mask.view(),
                opts.conf_fish,
                opts.conf_gold,
                opts.nms_iou,
                opts.fallback_full_frame_if_no_roi,
                opts.roi_opts,
                &used_roi);
            if (!used_roi.empty()) {
                out.fish_search_roi = used_roi;
            }
            const auto ft1 = std::chrono::steady_clock::now();
            out.fish_ms = std::chrono::duration<double, std::milli>(ft1 - ft0).count();
        }
        const auto total_t1 = std::chrono::steady_clock::now();
        out.total_ms = std::chrono::duration<double, std::milli>(total_t1 - total_t0).count();
        return out;
    }

    const bool can_seg = segmenter.ready();
    const bool can_fish = fish.ready();
    if (!can_seg && !can_fish) {
        return out;
    }

    // 构造供 fish_det 先行推理使用的 t-1 海面 ROI（巡逻/连续帧下放宽边距与膨胀，防止帧间位移裁切边缘真鱼；
    // 汇合后由调用方严格以当前帧 t 的最新 ocean_mask + pier_mask 执行 6px 硬门禁精滤）。
    FishRoiPreprocessOptions prev_roi_opts = opts.roi_opts;
    prev_roi_opts.pad_px_720 = std::max(prev_roi_opts.pad_px_720, 48);
    prev_roi_opts.mask_dilate_small_px = std::max(prev_roi_opts.mask_dilate_small_px, 4);

    std::optional<Rect> prev_roi;
    if (opts.use_prev_mask_roi && has_valid_prev) {
        prev_roi = FishDetectorOnnx::compute_ocean_search_roi(
            prev_or_cached_seg->ocean_mask.view(), bgr_frame.width(), bgr_frame.height(), prev_roi_opts);
    }

    auto run_fish_task = [&]() -> std::pair<std::vector<FishDetBox>, double> {
        const auto ft0 = std::chrono::steady_clock::now();
        std::vector<FishDetBox> boxes;
        if (prev_roi.has_value() && has_valid_prev) {
            boxes = fish.detect_in_roi(bgr_frame,
                                       *prev_roi,
                                       opts.conf_fish,
                                       opts.conf_gold,
                                       opts.nms_iou,
                                       prev_or_cached_seg->ocean_mask.view(),
                                       prev_or_cached_seg->pier_mask.view(),
                                       prev_roi_opts);
        } else if (opts.fallback_full_frame_if_no_roi || !has_valid_prev || !opts.use_prev_mask_roi) {
            boxes = fish.detect(bgr_frame, opts.conf_fish, opts.conf_gold, opts.nms_iou);
        }
        const auto ft1 = std::chrono::steady_clock::now();
        return {std::move(boxes), std::chrono::duration<double, std::milli>(ft1 - ft0).count()};
    };

    if (can_seg && can_fish && allow_parallel_) {
        // 场景 2a：双模型真并行（effective_budget >= 2）：独立工作线程跑 fish_det，当前线程同时跑 coastal_seg，
        // 两者分配核数之和 floor(B/2) + ceil(B/2) == B <= hard_cap。
        auto fish_fut = std::async(std::launch::async, run_fish_task);
        const auto st0 = std::chrono::steady_clock::now();
        out.seg = segmenter.segment(bgr_frame, opts.seg_out_w, opts.seg_out_h, opts.ocean_thr, opts.pier_thr);
        const auto st1 = std::chrono::steady_clock::now();
        out.seg_ms = std::chrono::duration<double, std::milli>(st1 - st0).count();

        auto [boxes, fms] = fish_fut.get();
        out.fish_boxes = std::move(boxes);
        out.fish_ms = fms;
        out.fish_search_roi = prev_roi.has_value()
                                  ? prev_roi
                                  : std::optional<Rect>(Rect{0, 0, bgr_frame.width(), bgr_frame.height()});
        out.ran_in_parallel = true;
    } else if (can_seg && can_fish) {
        // 场景 2b：单核硬上限（effective_budget == 1）禁止 std::async 并发，强制串行：
        // 先 1 核跑 coastal_seg，完成后直接复用本帧最新海面与码头掩膜 1 核跑 fish_det，全程峰值活跃线程严格 = 1。
        const auto st0 = std::chrono::steady_clock::now();
        out.seg = segmenter.segment(bgr_frame, opts.seg_out_w, opts.seg_out_h, opts.ocean_thr, opts.pier_thr);
        const auto st1 = std::chrono::steady_clock::now();
        out.seg_ms = std::chrono::duration<double, std::milli>(st1 - st0).count();

        const auto ft0 = std::chrono::steady_clock::now();
        if (out.seg.has_value() && !out.seg->ocean_mask.empty() && out.seg->ocean_mask.channels() == 1) {
            Rect used_roi{};
            out.fish_boxes = fish.detect_with_ocean_mask(
                bgr_frame,
                out.seg->ocean_mask.view(),
                out.seg->pier_mask.view(),
                opts.conf_fish,
                opts.conf_gold,
                opts.nms_iou,
                opts.fallback_full_frame_if_no_roi,
                opts.roi_opts,
                &used_roi);
            if (!used_roi.empty()) {
                out.fish_search_roi = used_roi;
            }
        } else {
            auto [boxes, fms] = run_fish_task();
            (void)fms;
            out.fish_boxes = std::move(boxes);
            out.fish_search_roi = prev_roi.has_value()
                                      ? prev_roi
                                      : std::optional<Rect>(Rect{0, 0, bgr_frame.width(), bgr_frame.height()});
        }
        const auto ft1 = std::chrono::steady_clock::now();
        out.fish_ms = std::chrono::duration<double, std::milli>(ft1 - ft0).count();
        out.ran_in_parallel = false;
    } else if (can_seg) {
        const auto st0 = std::chrono::steady_clock::now();
        out.seg = segmenter.segment(bgr_frame, opts.seg_out_w, opts.seg_out_h, opts.ocean_thr, opts.pier_thr);
        const auto st1 = std::chrono::steady_clock::now();
        out.seg_ms = std::chrono::duration<double, std::milli>(st1 - st0).count();
    } else {
        auto [boxes, fms] = run_fish_task();
        out.fish_boxes = std::move(boxes);
        out.fish_ms = fms;
        out.fish_search_roi = prev_roi.has_value()
                                  ? prev_roi
                                  : std::optional<Rect>(Rect{0, 0, bgr_frame.width(), bgr_frame.height()});
    }

    const auto total_t1 = std::chrono::steady_clock::now();
    out.total_ms = std::chrono::duration<double, std::milli>(total_t1 - total_t0).count();
    return out;
}

} // namespace petit
