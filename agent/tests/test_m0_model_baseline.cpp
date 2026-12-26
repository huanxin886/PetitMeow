#include "test_framework.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <numeric>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "../src/tasks/woodcutting/chop_tile_ai.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/image.hpp"
#include "petit/ort_session.hpp"
#include "petit/resource_resolver.hpp"

namespace fs = std::filesystem;

namespace {

using Clock = std::chrono::steady_clock;

int read_env_int(const char* key, int fallback, int min_val, int max_val) {
    if (const char* raw = std::getenv(key); raw != nullptr && raw[0] != '\0') {
        char* end = nullptr;
        const long v = std::strtol(raw, &end, 10);
        if (end != raw && *end == '\0') return std::clamp(static_cast<int>(v), min_val, max_val);
    }
    return fallback;
}

std::string read_env_str(const char* key, std::string_view fallback) {
    if (const char* raw = std::getenv(key); raw != nullptr && raw[0] != '\0') return std::string(raw);
    return std::string(fallback);
}

bool read_env_flag(const char* key) {
    if (const char* raw = std::getenv(key); raw != nullptr) {
        const std::string_view sv(raw);
        return sv == "1" || sv == "true" || sv == "TRUE" || sv == "yes";
    }
    return false;
}

// FNV-1a 64-bit 校验和，用于输入帧、输出掩膜与量化张量的确定性指纹比对。
std::uint64_t fnv1a_bytes(const void* data, std::size_t bytes,
                          std::uint64_t seed = 14695981039346656037ull) noexcept {
    const auto* ptr = static_cast<const std::uint8_t*>(data);
    std::uint64_t h = seed;
    for (std::size_t i = 0; i < bytes; ++i) {
        h ^= static_cast<std::uint64_t>(ptr[i]);
        h *= 1099511628211ull;
    }
    return h;
}

std::uint64_t hash_image_fnv1a(const petit::ImageView& view) noexcept {
    if (view.empty()) return 0u;
    std::uint64_t h = 14695981039346656037ull;
    const std::size_t row_bytes = static_cast<std::size_t>(view.width()) * static_cast<std::size_t>(view.channels());
    for (int y = 0; y < view.height(); ++y) h = fnv1a_bytes(view.row(y), row_bytes, h);
    return h;
}

double image_mean_u8(const petit::ImageView& view) noexcept {
    if (view.empty()) return 0.0;
    std::uint64_t sum = 0u;
    const std::size_t row_bytes = static_cast<std::size_t>(view.width()) * static_cast<std::size_t>(view.channels());
    for (int y = 0; y < view.height(); ++y) {
        const std::uint8_t* row = view.row(y);
        for (std::size_t i = 0; i < row_bytes; ++i) sum += row[i];
    }
    return static_cast<double>(sum) / static_cast<double>(row_bytes * static_cast<std::size_t>(view.height()));
}

std::string hex64(std::uint64_t v) {
    std::ostringstream oss;
    oss << std::hex << std::setw(16) << std::setfill('0') << v;
    return oss.str();
}

std::string format_shape(const std::vector<int64_t>& shape) {
    std::ostringstream oss;
    for (std::size_t i = 0; i < shape.size(); ++i) {
        if (i > 0) oss << 'x';
        oss << shape[i];
    }
    return oss.str();
}

struct LatencyStats {
    double p50 = 0.0, p95 = 0.0, mean = 0.0, min_v = 0.0, max_v = 0.0;
};

LatencyStats compute_stats(const std::vector<double>& samples) {
    LatencyStats st{};
    if (samples.empty()) return st;
    std::vector<double> sorted = samples;
    std::sort(sorted.begin(), sorted.end());
    auto quantile = [&](double q) -> double {
        if (sorted.size() == 1u) return sorted[0];
        const double pos = q * static_cast<double>(sorted.size() - 1u);
        const auto lo = static_cast<std::size_t>(std::floor(pos));
        const auto hi = std::min(sorted.size() - 1u, lo + 1u);
        const double frac = pos - static_cast<double>(lo);
        return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
    };
    st.min_v = sorted.front();
    st.max_v = sorted.back();
    st.p50 = quantile(0.50);
    st.p95 = quantile(0.95);
    st.mean = std::accumulate(sorted.begin(), sorted.end(), 0.0) / static_cast<double>(sorted.size());
    return st;
}

struct TensorDigest {
    std::string shape;
    std::size_t count = 0;
    double min_v = 0.0, max_v = 0.0, mean_v = 0.0;
    std::uint64_t q1e3_fnv64 = 0; // round(v * 1000) 量化指纹，容忍跨后端微小浮点舍入
    std::uint64_t raw_fnv64 = 0;  // 原始 IEEE-754 位级指纹
};

TensorDigest compute_tensor_digest(const std::vector<float>& data, const std::vector<int64_t>& shape) {
    TensorDigest d{};
    d.shape = format_shape(shape);
    d.count = data.size();
    if (data.empty()) return d;
    double min_v = std::numeric_limits<double>::infinity();
    double max_v = -std::numeric_limits<double>::infinity();
    double sum = 0.0;
    std::uint64_t qhash = 14695981039346656037ull;
    for (float fv : data) {
        EXPECT_TRUE(std::isfinite(fv));
        const double v = static_cast<double>(fv);
        if (v < min_v) min_v = v;
        if (v > max_v) max_v = v;
        sum += v;
        const auto q = static_cast<std::int64_t>(std::llround(v * 1000.0));
        qhash = fnv1a_bytes(&q, sizeof(q), qhash);
    }
    d.min_v = min_v;
    d.max_v = max_v;
    d.mean_v = sum / static_cast<double>(data.size());
    d.q1e3_fnv64 = qhash;
    d.raw_fnv64 = fnv1a_bytes(data.data(), data.size() * sizeof(float));
    return d;
}

double max_abs_diff(const std::vector<float>& a, const std::vector<float>& b) {
    EXPECT_EQ(a.size(), b.size());
    double md = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        md = std::max(md, std::abs(static_cast<double>(a[i]) - static_cast<double>(b[i])));
    }
    return md;
}

// 场景 1：1280x720 海岸/海面/木码头/鱼影/准星确定性合成图（对齐 test_v7_ort_models）。
petit::Image make_coastal_scene_1280x720() {
    constexpr int kW = 1280, kH = 720;
    petit::Image img(kW, kH, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < kH; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < kW; ++x) {
            std::uint8_t b = 0, g = 0, r = 0;
            if (y < 140) {
                b = 225; g = 185; r = 135;
            } else if (x >= 560) {
                b = static_cast<std::uint8_t>(180 - (y - 140) / 16);
                g = static_cast<std::uint8_t>(110 + (x - 560) / 24);
                r = static_cast<std::uint8_t>(35 + ((x + y) & 15));
            } else {
                b = static_cast<std::uint8_t>(70 + (x & 31));
                g = static_cast<std::uint8_t>(145 + (y & 15));
                r = static_cast<std::uint8_t>(125 + ((x ^ y) & 15));
            }
            if (x >= 520 && x < 740 && y >= 280 && y < 420) { b = 58; g = 96; r = 148; }
            const double fdx = static_cast<double>(x - 900) / 32.0;
            const double fdy = static_cast<double>(y - 360) / 14.0;
            const bool in_tail = (x >= 926 && x <= 944 &&
                                  std::abs(static_cast<double>(y - 360)) <= 2.5 + (x - 926) * 0.55);
            if (fdx * fdx + fdy * fdy <= 1.0 || in_tail) { b = 62; g = 40; r = 18; }
            const int rdx = x - 820, rdy = y - 400, r2 = rdx * rdx + rdy * rdy;
            if (r2 >= 16 * 16 && r2 <= 22 * 22) { b = 240; g = 240; r = 245; }
            row[x * 3 + 0] = b; row[x * 3 + 1] = g; row[x * 3 + 2] = r;
        }
    }
    return img;
}

// 场景 2：1280x720 沙滩/浅滩/深海/礁岩与赶海目标确定性合成图。
petit::Image make_beachcombing_scene_1280x720() {
    constexpr int kW = 1280, kH = 720;
    petit::Image img(kW, kH, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < kH; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < kW; ++x) {
            std::uint8_t b = 145, g = 198, r = 228;
            if (y < 160) {
                b = static_cast<std::uint8_t>(185 - y / 8);
                g = static_cast<std::uint8_t>(112 + (x & 15));
                r = static_cast<std::uint8_t>(42 + ((x + y) & 7));
            } else if (y < 300) {
                b = static_cast<std::uint8_t>(192 - (y - 160) / 4);
                g = static_cast<std::uint8_t>(186 + ((x ^ y) & 15));
                r = static_cast<std::uint8_t>(110 + (y - 160) / 3);
            } else {
                b = static_cast<std::uint8_t>(138 + ((x + y * 3) & 15));
                g = static_cast<std::uint8_t>(192 + ((x ^ y) & 15));
                r = static_cast<std::uint8_t>(220 + (x & 15));
            }
            const int rx = x - 340, ry = y - 280;
            if (rx * rx + ry * ry * 2 < 52 * 52) {
                b = static_cast<std::uint8_t>(68 + (x & 15));
                g = static_cast<std::uint8_t>(74 + (y & 15));
                r = static_cast<std::uint8_t>(82 + ((x + y) & 15));
            }
            const int cx = x - 640, cy = y - 380;
            if (cx * cx + cy * cy * 2 < 26 * 26) { b = 45; g = 76; r = 212; }
            const int sx = x - 820, sy = y - 470;
            if (sx * sx + sy * sy < 20 * 20) { b = 215; g = 225; r = 242; }
            row[x * 3 + 0] = b; row[x * 3 + 1] = g; row[x * 3 + 2] = r;
        }
    }
    return img;
}

// 场景 3：1280x720 内陆草地/白线路径/内陆池塘/耕种土路/砍树沙土砖确定性合成图。
petit::Image make_inland_chop_scene_1280x720() {
    constexpr int kW = 1280, kH = 720;
    petit::Image img(kW, kH, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < kH; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < kW; ++x) {
            std::uint8_t b = static_cast<std::uint8_t>(66 + ((x + y) & 15));
            std::uint8_t g = static_cast<std::uint8_t>(156 + ((x ^ y) & 15));
            std::uint8_t r = static_cast<std::uint8_t>(92 + (x & 15));
            const double wx = static_cast<double>(x - 280) / 160.0;
            const double wy = static_cast<double>(y - 360) / 110.0;
            if (wx * wx + wy * wy <= 1.0) {
                b = static_cast<std::uint8_t>(192 - (y & 15));
                g = static_cast<std::uint8_t>(138 + (x & 15));
                r = static_cast<std::uint8_t>(52 + ((x + y) & 7));
            }
            if (std::abs(x - 640) <= 10 && y >= 120 && y <= 620) { b = 236; g = 240; r = 244; }
            const bool right_tile = (x >= 725 && x < 810 && y >= 330 && y < 405);
            const bool left_tile = (x >= 470 && x < 555 && y >= 330 && y < 405);
            if (right_tile || left_tile) {
                b = static_cast<std::uint8_t>(118 + (x & 7));
                g = static_cast<std::uint8_t>(168 + (y & 7));
                r = static_cast<std::uint8_t>(206 + ((x + y) & 7));
            }
            if (x >= 880 && x < 1060 && y >= 420 && y < 560) {
                b = static_cast<std::uint8_t>(68 + (x & 7));
                g = static_cast<std::uint8_t>(96 + (y & 7));
                r = static_cast<std::uint8_t>(136 + ((x ^ y) & 7));
            }
            row[x * 3 + 0] = b; row[x * 3 + 1] = g; row[x * 3 + 2] = r;
        }
    }
    return img;
}

double raw_max_yolo_class_score(const std::vector<float>& raw,
                                const std::vector<int64_t>& shape,
                                std::size_t num_classes) {
    if (raw.empty() || shape.size() != 3u || shape[0] != 1) return 0.0;
    const auto d0 = static_cast<std::size_t>(shape[1]);
    const auto d1 = static_cast<std::size_t>(shape[2]);
    const bool channels_first = (d0 == 4u + num_classes);
    const std::size_t attrs = channels_first ? d0 : d1;
    const std::size_t anchors = channels_first ? d1 : d0;
    if (attrs < 5u || anchors == 0u) return 0.0;
    const std::size_t cls_n = std::min(num_classes, attrs - 4u);
    float best = -std::numeric_limits<float>::infinity();
    for (std::size_t a = 0; a < anchors; ++a) {
        for (std::size_t c = 0; c < cls_n; ++c) {
            const std::size_t idx = channels_first ? ((4u + c) * anchors + a) : (a * attrs + 4u + c);
            if (idx < raw.size() && std::isfinite(raw[idx]) && raw[idx] > best) best = raw[idx];
        }
    }
    return std::isfinite(best) ? static_cast<double>(best) : 0.0;
}

struct BenchConfig {
    int threads = 2;
    int warmup = 2;
    int iters = 5;
};

struct ModelBenchReport {
    std::string model_id, precision, filename, input_shape, output_shape, semantic_summary;
    int threads = 2;
    bool using_xnnpack = false;
    LatencyStats pre_ms{}, infer_ms{}, post_ms{}, total_ms{};
    TensorDigest raw_digest{};
    double repeat_max_diff = 0.0;
};

void print_model_report_line(const ModelBenchReport& r) {
    std::cout << std::fixed << std::setprecision(3)
              << "[M0_MODEL] id=" << r.model_id << " prec=" << r.precision << " file=" << r.filename
              << " in=" << r.input_shape << " out=" << r.output_shape
              << " thr=" << r.threads << " xnn=" << (r.using_xnnpack ? 1 : 0)
              << " | total_p50=" << r.total_ms.p50 << "ms total_p95=" << r.total_ms.p95 << "ms"
              << " | pre_p50=" << r.pre_ms.p50 << "ms pre_p95=" << r.pre_ms.p95 << "ms"
              << " | infer_p50=" << r.infer_ms.p50 << "ms infer_p95=" << r.infer_ms.p95 << "ms"
              << " | post_p50=" << r.post_ms.p50 << "ms post_p95=" << r.post_ms.p95 << "ms"
              << " | raw_mean=" << std::setprecision(5) << r.raw_digest.mean_v
              << " raw_min=" << r.raw_digest.min_v << " raw_max=" << r.raw_digest.max_v
              << " raw_qhash=" << hex64(r.raw_digest.q1e3_fnv64)
              << " raw_fhash=" << hex64(r.raw_digest.raw_fnv64)
              << " rep_err=" << std::scientific << std::setprecision(2) << r.repeat_max_diff
              << std::fixed << " | sem={" << r.semantic_summary << "}\n";
}

// 统一分阶段基准模板：加载会话 -> warmup + N 轮（预处理/推理/后处理）计时 -> 确定性指纹校验 -> 打印基线行。
template <typename PreFn, typename PostFn, typename SummaryFn>
void run_staged_model_bench(const char* model_id,
                            const petit::ResolvedModelVariant& v,
                            const BenchConfig& cfg,
                            const char* fallback_in_name,
                            const char* output_name,
                            const std::vector<int64_t>& in_shape,
                            PreFn&& pre_fn,
                            PostFn&& post_fn,
                            SummaryFn&& summary_fn) {
    petit::OrtSession sess;
    std::string err;
    if (!sess.load(v.path, cfg.threads, &err)) {
        std::cerr << "[M0_LOAD_ERR] " << model_id << " (" << v.filename << "): " << err << "\n";
    }
    EXPECT_TRUE(sess.loaded());

    std::string in_name = (fallback_in_name != nullptr && fallback_in_name[0] != '\0')
                              ? std::string(fallback_in_name)
                              : sess.input_name(0);
    if (in_name.empty()) in_name = "input";

    std::vector<double> pre_s, inf_s, post_s, tot_s;
    pre_s.reserve(static_cast<std::size_t>(cfg.iters)); inf_s.reserve(static_cast<std::size_t>(cfg.iters));
    post_s.reserve(static_cast<std::size_t>(cfg.iters)); tot_s.reserve(static_cast<std::size_t>(cfg.iters));

    std::vector<float> warmup_raw, first_raw, last_raw;
    std::vector<int64_t> out_shape;
    for (int i = 0; i < cfg.warmup + cfg.iters; ++i) {
        const auto t0 = Clock::now();
        const std::vector<float> inp = pre_fn();
        const auto t1 = Clock::now();
        EXPECT_FALSE(inp.empty());

        std::vector<float> out_data;
        EXPECT_TRUE(sess.run_float(in_name.c_str(), inp.data(), in_shape, output_name, out_data, out_shape, &err));
        const auto t2 = Clock::now();

        post_fn(out_data, out_shape);
        const auto t3 = Clock::now();

        if (i >= cfg.warmup) {
            const double p = std::chrono::duration<double, std::milli>(t1 - t0).count();
            const double f = std::chrono::duration<double, std::milli>(t2 - t1).count();
            const double q = std::chrono::duration<double, std::milli>(t3 - t2).count();
            pre_s.push_back(p); inf_s.push_back(f); post_s.push_back(q); tot_s.push_back(p + f + q);
            if (first_raw.empty()) first_raw = out_data;
            last_raw = std::move(out_data);
        } else {
            warmup_raw = std::move(out_data);
        }
    }

    ModelBenchReport rep{};
    rep.model_id = model_id; rep.precision = petit::model_precision_to_string(v.resolved);
    rep.filename = v.filename; rep.input_shape = format_shape(in_shape); rep.output_shape = format_shape(out_shape);
    rep.threads = sess.intra_threads(); rep.using_xnnpack = sess.using_xnnpack();
    rep.pre_ms = compute_stats(pre_s); rep.infer_ms = compute_stats(inf_s);
    rep.post_ms = compute_stats(post_s); rep.total_ms = compute_stats(tot_s);
    rep.raw_digest = compute_tensor_digest(first_raw, out_shape);
    // 仅在存在至少两轮独立推理输出时做重复误差断言，避免 iters==1 且 warmup==0 时无意义自比。
    if (cfg.iters >= 2) {
        rep.repeat_max_diff = max_abs_diff(first_raw, last_raw);
        EXPECT_TRUE(rep.repeat_max_diff <= 1e-5);
    } else if (!warmup_raw.empty()) {
        rep.repeat_max_diff = max_abs_diff(warmup_raw, first_raw);
        EXPECT_TRUE(rep.repeat_max_diff <= 1e-5);
    } else {
        rep.repeat_max_diff = -1.0;
    }
    rep.semantic_summary = summary_fn(first_raw, out_shape);
    print_model_report_line(rep);
}

void benchmark_resize_and_print(const char* label, const petit::ImageView& src,
                                int dst_w, int dst_h, petit::InterpMode mode, const BenchConfig& cfg) {
    petit::Image last;
    for (int i = 0; i < cfg.warmup; ++i) {
        last = petit::resize(src, dst_w, dst_h, mode);
        EXPECT_FALSE(last.empty());
    }
    std::vector<double> samples;
    samples.reserve(static_cast<std::size_t>(cfg.iters));
    for (int i = 0; i < cfg.iters; ++i) {
        const auto t0 = Clock::now();
        last = petit::resize(src, dst_w, dst_h, mode);
        const auto t1 = Clock::now();
        EXPECT_FALSE(last.empty());
        samples.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }
    const LatencyStats st = compute_stats(samples);
    std::cout << std::fixed << std::setprecision(3)
              << "[M0_RESIZE] op=" << label << " p50=" << st.p50 << "ms p95=" << st.p95 << "ms"
              << " mean=" << st.mean << "ms fnv64=" << hex64(hash_image_fnv1a(last.view()))
              << " mean_u8=" << std::setprecision(4) << image_mean_u8(last.view()) << "\n";
}

// 测算 chop_tile_seg 非空滞后连通域后处理（480x288 logits -> 1280x720 掩膜）耗时基线，
// 供 M2 下沉至 480x288 网格后做性能与掩膜等价性对照。
void benchmark_chop_postprocess_nonempty(const BenchConfig& cfg) {
    constexpr int kGw = petit::ChopTileSegmenterAI::kInputW, kGh = petit::ChopTileSegmenterAI::kInputH;
    constexpr std::size_t kHw = static_cast<std::size_t>(kGw) * static_cast<std::size_t>(kGh);
    std::vector<float> logits(3u * kHw, 0.0f);
    for (std::size_t i = 0; i < kHw; ++i) {
        logits[i] = 2.5f; logits[kHw + i] = -2.0f; logits[2u * kHw + i] = -2.5f;
    }
    auto paint_blob = [&](int cx, int cy, int rxs, int rys, int rxg, int ryg) {
        for (int y = std::max(0, cy - ryg); y <= std::min(kGh - 1, cy + ryg); ++y) {
            for (int x = std::max(0, cx - rxg); x <= std::min(kGw - 1, cx + rxg); ++x) {
                const std::size_t idx = static_cast<std::size_t>(y) * kGw + static_cast<std::size_t>(x);
                const bool in_seed = (std::abs(x - cx) <= rxs && std::abs(y - cy) <= rys);
                logits[idx] = 0.0f; logits[kHw + idx] = in_seed ? 1.6f : -0.55f; logits[2u * kHw + idx] = -6.0f;
            }
        }
    };
    paint_blob(185, 145, 14, 12, 22, 18);
    paint_blob(295, 145, 14, 12, 22, 18);
    for (int y = 175; y < 225; ++y) {
        for (int x = 320; x < 395; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * kGw + static_cast<std::size_t>(x);
            logits[idx] = -1.5f; logits[2u * kHw + idx] = 2.5f;
        }
    }

    std::optional<petit::ChopTileSegResult> last;
    std::vector<double> samples;
    samples.reserve(static_cast<std::size_t>(cfg.iters));
    for (int i = 0; i < cfg.warmup + cfg.iters; ++i) {
        const auto t0 = Clock::now();
        last = petit::ChopTileSegmenterAI::postprocess_logits(
            logits.data(), kGw, kGh, 1280, 720, petit::ChopTileSegmenterAI::kDefaultTileThr,
            petit::ChopTileSegmenterAI::kDefaultSoilThr, true, nullptr, petit::ChopTileSegmenterAI::kDefaultGrowThr);
        const auto t1 = Clock::now();
        EXPECT_TRUE(last.has_value());
        if (i >= cfg.warmup) samples.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }
    EXPECT_TRUE(last->tile_px > 10000 && last->soil_px > 10000);
    const LatencyStats st = compute_stats(samples);
    std::cout << std::fixed << std::setprecision(3)
              << "[M0_POST_SYNTH] op=chop_tile_postprocess_480x288_to_1280x720_nonempty"
              << " p50=" << st.p50 << "ms p95=" << st.p95 << "ms mean=" << st.mean << "ms"
              << " tile_px=" << last->tile_px << " soil_px=" << last->soil_px
              << " tile_hash=" << hex64(hash_image_fnv1a(last->tile_mask.view()))
              << " soil_hash=" << hex64(hash_image_fnv1a(last->soil_mask.view())) << "\n";
}

void run_all_models_for_precision(const petit::ResourceResolver& resolver, const std::string& precision_pref,
                                  const BenchConfig& cfg, const petit::Image& coastal_img,
                                  const petit::Image& beach_img, const petit::Image& inland_img) {
    auto resolve_req = [&](std::string_view dir, std::string_view stem) -> petit::ResolvedModelVariant {
        const auto v = petit::resolve_model_variant(resolver, dir, {}, stem, precision_pref);
        EXPECT_FALSE(v.path.empty());
        EXPECT_FALSE(v.fell_back);
        return v;
    };

    // 1. coastal_seg
    {
        const auto v = resolve_req("coastal", "coastal_seg");
        std::optional<petit::CoastalSegResult> last_res;
        run_staged_model_bench(
            "coastal_seg", v, cfg, "images", "logits",
            {1, 3, petit::CoastalSegmenterAI::kInputH, petit::CoastalSegmenterAI::kInputW},
            [&]() { return petit::CoastalSegmenterAI::preprocess_frame(coastal_img.view()); },
            [&](const std::vector<float>& out, const std::vector<int64_t>&) {
                last_res = petit::CoastalSegmenterAI::postprocess_logits(
                    out.data(), petit::CoastalSegmenterAI::kInputW, petit::CoastalSegmenterAI::kInputH,
                    320, 180, 0.50, 0.50);
                EXPECT_TRUE(last_res.has_value());
            },
            [&](const std::vector<float>&, const std::vector<int64_t>&) {
                petit::CoastalSegmenterAI api;
                EXPECT_TRUE(api.load(v.path, cfg.threads));
                const auto r = api.segment(coastal_img.view(), 320, 180, 0.50, 0.50);
                EXPECT_TRUE(r.has_value());
                EXPECT_EQ(hash_image_fnv1a(r->ocean_mask.view()), hash_image_fnv1a(last_res->ocean_mask.view()));
                EXPECT_EQ(hash_image_fnv1a(r->pier_mask.view()), hash_image_fnv1a(last_res->pier_mask.view()));
                std::ostringstream s;
                s << std::fixed << std::setprecision(4)
                  << "ocean=" << last_res->ocean_ratio << ",pier=" << last_res->pier_ratio
                  << ",land=" << last_res->land_ratio
                  << ",ocean_hash=" << hex64(hash_image_fnv1a(last_res->ocean_mask.view()))
                  << ",pier_hash=" << hex64(hash_image_fnv1a(last_res->pier_mask.view()));
                return s.str();
            });
    }

    // 2. beach_seg
    {
        const auto v = resolve_req("coastal", "beach_seg");
        std::optional<petit::BeachSegResult> last_res;
        run_staged_model_bench(
            "beach_seg", v, cfg, "images", "logits",
            {1, 3, petit::BeachSegmenterAI::kInputH, petit::BeachSegmenterAI::kInputW},
            [&]() { return petit::BeachSegmenterAI::preprocess_frame(beach_img.view()); },
            [&](const std::vector<float>& out, const std::vector<int64_t>&) {
                last_res = petit::BeachSegmenterAI::postprocess_logits(
                    out.data(), petit::BeachSegmenterAI::kInputW, petit::BeachSegmenterAI::kInputH,
                    petit::BeachSegmenterAI::kInputW, petit::BeachSegmenterAI::kInputH);
                EXPECT_TRUE(last_res.has_value());
            },
            [&](const std::vector<float>&, const std::vector<int64_t>&) {
                petit::BeachSegmenterAI api;
                EXPECT_TRUE(api.load(v.path, cfg.threads));
                const auto r = api.segment(beach_img.view());
                EXPECT_TRUE(r.has_value());
                EXPECT_EQ(hash_image_fnv1a(r->class_mask.view()), hash_image_fnv1a(last_res->class_mask.view()));
                std::ostringstream s;
                s << std::fixed << std::setprecision(4)
                  << "other=" << last_res->other_ratio << ",deep=" << last_res->deep_ocean_ratio
                  << ",shoal=" << last_res->shallow_shoal_ratio << ",sand=" << last_res->beach_sand_ratio
                  << ",mask_hash=" << hex64(hash_image_fnv1a(last_res->class_mask.view()));
                return s.str();
            });
    }

    // 3. reticle_cls（默认零磁盘 BuiltinTiny 始终验证；仅当本地存在历史 reticle_cls*.onnx 时追加 ORT A/B 基线对照）
    {
        petit::ReticleClassifierAI api_builtin;
        api_builtin.load_builtin(cfg.threads);
        const auto rb_only = api_builtin.classify(coastal_img.view(), 820, 400, 1.0, 1.0);
        EXPECT_TRUE(rb_only.has_value());
        EXPECT_EQ(rb_only->label, petit::ReticleClass::None);

        const auto v = petit::resolve_model_variant(resolver, "coastal", {}, "reticle_cls", precision_pref);
        if (!v.path.empty() && !v.fell_back) {
            std::optional<petit::ReticleClassification> last_res;
            run_staged_model_bench(
                "reticle_cls", v, cfg, "input", "logits",
                {1, 3, petit::ReticleClassifierAI::kInputSize, petit::ReticleClassifierAI::kInputSize},
                [&]() { return petit::ReticleClassifierAI::preprocess_crop(coastal_img.view(), 820, 400, 1.0, 1.0); },
                [&](const std::vector<float>& out, const std::vector<int64_t>&) {
                    last_res = petit::ReticleClassifierAI::decode_logits(out.data(), out.size());
                    EXPECT_TRUE(last_res.has_value());
                },
                [&](const std::vector<float>&, const std::vector<int64_t>&) {
                    petit::ReticleClassifierAI api_ort;
                    api_ort.set_backend(petit::ReticleClassifierAI::Backend::Ort);
                    EXPECT_TRUE(api_ort.load(v.path, cfg.threads));
                    const auto r = api_ort.classify(coastal_img.view(), 820, 400, 1.0, 1.0);
                    EXPECT_TRUE(r.has_value());
                    EXPECT_EQ(r->label, last_res->label);
                    EXPECT_NEAR(r->confidence, last_res->confidence, 1e-6);

                    EXPECT_EQ(rb_only->label, last_res->label);
                    EXPECT_NEAR(rb_only->confidence, last_res->confidence, 0.02);
                    std::ostringstream s;
                    s << std::fixed << std::setprecision(5)
                      << "cls=" << petit::reticle_class_to_string(last_res->label)
                      << ",conf=" << last_res->confidence
                      << ",builtin_conf=" << rb_only->confidence
                      << ",p=[" << last_res->probs[0] << "," << last_res->probs[1]
                      << "," << last_res->probs[2] << "," << last_res->probs[3] << "]";
                    return s.str();
                });
        }
    }

    auto eq_box = [](double a, double b, double eps) { EXPECT_NEAR(a, b, eps); };
    // 4. fish_det（按模型真实输入尺寸动态基准，兼容 640x384 2类与 960x640 6类 bpp_fishing_v5）
    {
        const auto v = resolve_req("detect/fishing", "fish_det");
        petit::FishDetectorOnnx probe_api;
        EXPECT_TRUE(probe_api.load(v.path, cfg.threads));
        const int fw = probe_api.input_w();
        const int fh = probe_api.input_h();
        petit::FishLetterboxMeta meta{};
        std::vector<petit::FishDetBox> last_boxes;
        run_staged_model_bench(
            "fish_det", v, cfg, "images", "output0",
            {1, 3, fh, fw},
            [&]() { return petit::FishDetectorOnnx::preprocess_letterbox(coastal_img.view(), &meta, nullptr, fw, fh); },
            [&](const std::vector<float>& out, const std::vector<int64_t>& shape) {
                last_boxes = petit::FishDetectorOnnx::decode_output(out.data(), shape, meta, 0.20, 0.26, 0.45);
            },
            [&](const std::vector<float>& raw, const std::vector<int64_t>& shape) {
                const auto api_boxes = probe_api.detect(coastal_img.view(), 0.20, 0.26, 0.45);
                EXPECT_EQ(api_boxes.size(), last_boxes.size());
                for (std::size_t i = 0; i < api_boxes.size(); ++i) {
                    EXPECT_EQ(api_boxes[i].class_id, last_boxes[i].class_id);
                    EXPECT_EQ(api_boxes[i].is_gold, last_boxes[i].is_gold);
                    eq_box(api_boxes[i].score, last_boxes[i].score, 1e-5);
                    eq_box(api_boxes[i].x1, last_boxes[i].x1, 1e-4); eq_box(api_boxes[i].y1, last_boxes[i].y1, 1e-4);
                    eq_box(api_boxes[i].x2, last_boxes[i].x2, 1e-4); eq_box(api_boxes[i].y2, last_boxes[i].y2, 1e-4);
                }
                const std::size_t n_cls = (shape.size() == 3u && shape[1] > 4) ? static_cast<std::size_t>(shape[1] - 4) : 2u;
                std::ostringstream s;
                s << std::fixed << std::setprecision(4)
                  << "in=" << fw << "x" << fh << ",boxes=" << last_boxes.size()
                  << ",raw_max_cls=" << raw_max_yolo_class_score(raw, shape, n_cls);
                if (!last_boxes.empty()) {
                    const auto& b0 = last_boxes[0];
                    s << ",top0=(cls=" << b0.class_id << ",s=" << b0.score << ",xy=["
                      << std::setprecision(1) << b0.x1 << "," << b0.y1 << "," << b0.x2 << "," << b0.y2 << "])";
                }
                return s.str();
            });
    }

    // 5. beachcombing_det (全图 960x544) & 6. beachcombing_det_crop (局部 384x384)
    auto run_beach_det = [&](const char* id, const char* stem, int kW, int kH, bool is_crop) {
        const auto v = resolve_req("detect/beachcombing", stem);
        petit::BeachLetterboxMeta meta{};
        std::vector<petit::BeachDetection> last_boxes;
        const petit::Point center{640, 380};
        run_staged_model_bench(
            id, v, cfg, "images", "output0", {1, 3, kH, kW},
            [&]() {
                if (!is_crop) {
                    return petit::BeachDetectorAI::letterbox_bgr(
                        beach_img.view(), kW, kH, &meta, 0, 0, beach_img.width(), beach_img.height());
                }
                const petit::Rect rect = petit::BeachDetectorAI::compute_crop_rect(
                    beach_img.width(), beach_img.height(), center, petit::BeachDetectorAI::kDefaultCropSize);
                return petit::BeachDetectorAI::letterbox_bgr(
                    beach_img.view().subview(rect), kW, kH, &meta,
                    rect.x, rect.y, beach_img.width(), beach_img.height());
            },
            [&](const std::vector<float>& out, const std::vector<int64_t>& shape) {
                last_boxes = petit::BeachDetectorAI::decode_yolo15(
                    out.data(), shape, meta, petit::BeachDetectorAI::kDefaultConf,
                    petit::BeachDetectorAI::kDefaultNmsIou);
            },
            [&](const std::vector<float>& raw, const std::vector<int64_t>& shape) {
                petit::BeachDetectorAI api(kW, kH);
                EXPECT_TRUE(api.load(v.path, cfg.threads));
                const auto got = is_crop ? api.detect_crop(beach_img.view(), center) : api.detect(beach_img.view());
                EXPECT_EQ(got.size(), last_boxes.size());
                for (std::size_t i = 0; i < got.size(); ++i) {
                    EXPECT_EQ(got[i].class_id, last_boxes[i].class_id);
                    eq_box(got[i].confidence, last_boxes[i].confidence, 1e-5);
                    eq_box(got[i].x1, last_boxes[i].x1, 1e-4); eq_box(got[i].y1, last_boxes[i].y1, 1e-4);
                    eq_box(got[i].x2, last_boxes[i].x2, 1e-4); eq_box(got[i].y2, last_boxes[i].y2, 1e-4);
                }
                std::ostringstream s;
                s << std::fixed << std::setprecision(4)
                  << "boxes=" << last_boxes.size()
                  << ",raw_max_cls=" << raw_max_yolo_class_score(raw, shape, petit::kBeachDetectorNumClasses);
                return s.str();
            });
    };
    run_beach_det("beachcombing_det", "beachcombing_det",
                  petit::BeachDetectorAI::kDefaultFullW, petit::BeachDetectorAI::kDefaultFullH, false);
    run_beach_det("beachcombing_det_crop", "beachcombing_det_crop",
                  petit::BeachDetectorAI::kDefaultCropInputW, petit::BeachDetectorAI::kDefaultCropInputH, true);

    // 7. inland_seg_v7 (480x288 -> 1280x720)
    {
        const auto v = resolve_req("inland", "inland_seg_v7");
        std::optional<petit::InlandSegResult> last_res;
        constexpr int kW = petit::InlandSegmenterAI::kInputW, kH = petit::InlandSegmenterAI::kInputH;
        run_staged_model_bench(
            "inland_seg_v7", v, cfg, "", "logits", {1, 3, kH, kW},
            [&]() { return petit::InlandSegmenterAI::preprocess_frame(inland_img.view(), kW, kH); },
            [&](const std::vector<float>& out, const std::vector<int64_t>& shape) {
                const int nc = (shape.size() == 4u) ? static_cast<int>(shape[1]) : 4;
                const int gh = (shape.size() == 4u) ? static_cast<int>(shape[2]) : kH;
                const int gw = (shape.size() == 4u) ? static_cast<int>(shape[3]) : kW;
                last_res = petit::InlandSegmenterAI::postprocess_logits(
                    out.data(), gw, gh, inland_img.width(), inland_img.height(),
                    petit::InlandSegmenterAI::kDefaultWhiteLineThr, petit::InlandSegmenterAI::kDefaultWaterThr,
                    nc, petit::InlandSegmenterAI::kDefaultSoilThr);
                EXPECT_TRUE(last_res.has_value());
            },
            [&](const std::vector<float>&, const std::vector<int64_t>&) {
                petit::InlandSegmenterAI api;
                EXPECT_TRUE(api.load(v.path, cfg.threads));
                const auto r = api.segment(inland_img.view());
                EXPECT_TRUE(r.has_value());
                EXPECT_EQ(r->white_line_px, last_res->white_line_px);
                EXPECT_EQ(r->water_px, last_res->water_px);
                EXPECT_EQ(r->soil_px, last_res->soil_px);
                EXPECT_EQ(hash_image_fnv1a(r->white_line_mask.view()), hash_image_fnv1a(last_res->white_line_mask.view()));
                EXPECT_EQ(hash_image_fnv1a(r->water_mask.view()), hash_image_fnv1a(last_res->water_mask.view()));
                EXPECT_EQ(hash_image_fnv1a(r->soil_mask.view()), hash_image_fnv1a(last_res->soil_mask.view()));
                std::ostringstream s;
                s << "wl_px=" << last_res->white_line_px << ",water_px=" << last_res->water_px
                  << ",soil_px=" << last_res->soil_px
                  << ",wl_hash=" << hex64(hash_image_fnv1a(last_res->white_line_mask.view()))
                  << ",wa_hash=" << hex64(hash_image_fnv1a(last_res->water_mask.view()));
                return s.str();
            });
    }

    // 8. chop_tile_seg (480x288 -> 1280x720)
    {
        const auto v = resolve_req("tree", "chop_tile_seg");
        std::optional<petit::ChopTileSegResult> last_res;
        constexpr int kW = petit::ChopTileSegmenterAI::kInputW, kH = petit::ChopTileSegmenterAI::kInputH;
        run_staged_model_bench(
            "chop_tile_seg", v, cfg, "", "logits", {1, 3, kH, kW},
            [&]() { return petit::ChopTileSegmenterAI::preprocess_frame(inland_img.view(), kW, kH); },
            [&](const std::vector<float>& out, const std::vector<int64_t>& shape) {
                const int gh = (shape.size() == 4u) ? static_cast<int>(shape[2]) : kH;
                const int gw = (shape.size() == 4u) ? static_cast<int>(shape[3]) : kW;
                last_res = petit::ChopTileSegmenterAI::postprocess_logits(
                    out.data(), gw, gh, inland_img.width(), inland_img.height(),
                    petit::ChopTileSegmenterAI::kDefaultTileThr, petit::ChopTileSegmenterAI::kDefaultSoilThr,
                    true, nullptr, petit::ChopTileSegmenterAI::kDefaultGrowThr);
                EXPECT_TRUE(last_res.has_value());
            },
            [&](const std::vector<float>&, const std::vector<int64_t>&) {
                petit::ChopTileSegmenterAI api;
                EXPECT_TRUE(api.load(v.path, cfg.threads));
                const auto r = api.segment(inland_img.view());
                EXPECT_TRUE(r.has_value());
                EXPECT_EQ(r->tile_px, last_res->tile_px);
                EXPECT_EQ(r->soil_px, last_res->soil_px);
                EXPECT_EQ(hash_image_fnv1a(r->tile_mask.view()), hash_image_fnv1a(last_res->tile_mask.view()));
                EXPECT_EQ(hash_image_fnv1a(r->soil_mask.view()), hash_image_fnv1a(last_res->soil_mask.view()));
                std::ostringstream s;
                s << "tile_px=" << last_res->tile_px << ",soil_px=" << last_res->soil_px
                  << ",tile_hash=" << hex64(hash_image_fnv1a(last_res->tile_mask.view()))
                  << ",soil_hash=" << hex64(hash_image_fnv1a(last_res->soil_mask.view()));
                return s.str();
            });
    }

    // 9. chop_viewgen_seg (480x288 -> 1280x720, 5 类低视角分割)
    {
        const auto v = resolve_req("tree", "chop_viewgen_seg");
        std::optional<petit::ChopViewGenSegResult> last_res;
        constexpr int kW = petit::ChopViewGenSegmenterAI::kInputW, kH = petit::ChopViewGenSegmenterAI::kInputH;
        run_staged_model_bench(
            "chop_viewgen_seg", v, cfg, "", "logits", {1, 3, kH, kW},
            [&]() { return petit::ChopViewGenSegmenterAI::preprocess_frame(inland_img.view(), kW, kH); },
            [&](const std::vector<float>& out, const std::vector<int64_t>& shape) {
                const int gh = (shape.size() == 4u) ? static_cast<int>(shape[2]) : kH;
                const int gw = (shape.size() == 4u) ? static_cast<int>(shape[3]) : kW;
                last_res = petit::ChopViewGenSegmenterAI::postprocess_logits(
                    out.data(), gw, gh, inland_img.width(), inland_img.height());
                EXPECT_TRUE(last_res.has_value());
            },
            [&](const std::vector<float>&, const std::vector<int64_t>&) {
                petit::ChopViewGenSegmenterAI api;
                EXPECT_TRUE(api.load(v.path, cfg.threads));
                const auto r = api.segment(inland_img.view());
                EXPECT_TRUE(r.has_value());
                EXPECT_EQ(r->chop_tile_px, last_res->chop_tile_px);
                EXPECT_EQ(r->soil_px, last_res->soil_px);
                std::ostringstream s;
                s << "wl_px=" << last_res->white_line_px << ",water_px=" << last_res->water_px
                  << ",soil_px=" << last_res->soil_px << ",tile_px=" << last_res->chop_tile_px
                  << ",tile_hash=" << hex64(hash_image_fnv1a(last_res->chop_tile_mask.view()));
                return s.str();
            });
    }
}

} // namespace

PETIT_TEST(M0ResizeAndAll8ModelsGoldenBaseline) {
    const fs::path repo_res(PETIT_REPO_RESOURCE_DIR);
    EXPECT_TRUE(fs::is_directory(repo_res));
    petit::ResourceResolver resolver(repo_res, fs::path{});

    BenchConfig cfg{};
    cfg.threads = read_env_int("PETIT_ORT_THREADS", 2, 1, 16);
    cfg.warmup = read_env_int("PETIT_M0_WARMUP", 2, 0, 50);
    cfg.iters = read_env_int("PETIT_M0_ITERS", 5, 1, 200);
    const std::string prec_mode = read_env_str("PETIT_M0_PRECISION", "fp32");
    const bool require_ort = read_env_flag("PETIT_M0_REQUIRE_ORT");

    const petit::Image coastal_img = make_coastal_scene_1280x720();
    const petit::Image beach_img = make_beachcombing_scene_1280x720();
    const petit::Image inland_img = make_inland_chop_scene_1280x720();
    const petit::Image reticle_crop =
        petit::ReticleClassifierAI::extract_crop_replicate(coastal_img.view(), 820, 400, 1.0, 1.0);
    EXPECT_FALSE(reticle_crop.empty());

    std::cout << "[M0_INPUTS] coastal_1280x720=" << hex64(hash_image_fnv1a(coastal_img.view()))
              << " beach_1280x720=" << hex64(hash_image_fnv1a(beach_img.view()))
              << " inland_1280x720=" << hex64(hash_image_fnv1a(inland_img.view()))
              << " warmup=" << cfg.warmup << " iters=" << cfg.iters << " threads=" << cfg.threads
              << " prec_mode=" << prec_mode << "\n";

    // 1. 纯 CPU 缩放算子与非空滞后后处理基线（供 M1 NEON resize_area 与 M2 网格后处理对照）
    benchmark_resize_and_print("resize_area_1280x720_to_320x192", coastal_img.view(), 320, 192, petit::InterpMode::Area, cfg);
    benchmark_resize_and_print("resize_area_1280x720_to_480x288", inland_img.view(), 480, 288, petit::InterpMode::Area, cfg);
    benchmark_resize_and_print("resize_area_192x144_to_96x96", reticle_crop.view(), 96, 96, petit::InterpMode::Area, cfg);
    benchmark_resize_and_print("resize_bilinear_1280x720_to_640x360", coastal_img.view(), 640, 360, petit::InterpMode::Bilinear, cfg);
    benchmark_resize_and_print("resize_bilinear_1280x720_to_960x540", beach_img.view(), 960, 540, petit::InterpMode::Bilinear, cfg);
    benchmark_chop_postprocess_nonempty(cfg);

    // 2. 全部 8 个现役非 OCR 逻辑 ONNX 模型分阶段耗时与确定性输出基线
    auto& runtime = petit::OrtRuntime::instance();
    if (require_ort) EXPECT_TRUE(runtime.available());
    if (!runtime.available()) {
        std::cout << "[M0_ORT] unavailable (" << runtime.last_error() << "), skipping ORT model loop\n";
        return;
    }

    EXPECT_EQ(runtime.api_version(), std::uint32_t{17});
    std::cout << "[M0_ORT] version=" << runtime.version_string() << " api=" << runtime.api_version() << "\n";

    const std::vector<std::string> precisions =
        (prec_mode == "both" || prec_mode == "all") ? std::vector<std::string>{"fp32", "int8"}
                                                    : std::vector<std::string>{prec_mode};
    for (const auto& prec : precisions) {
        run_all_models_for_precision(resolver, prec, cfg, coastal_img, beach_img, inland_img);
    }
}

int main() {
    int passed = 0, failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
        }
    }
    std::cout << "[test_m0_model_baseline] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
