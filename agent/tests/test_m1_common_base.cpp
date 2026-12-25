#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "petit/common/input/input_guards.hpp"
#include "petit/common/json/json_extract.hpp"
#include "petit/common/runtime/error.hpp"
#include "petit/common/runtime/log.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/common/vision/resize_area.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/maa_agent_adapters.hpp"
#include "petit/maa_agent_runtime.hpp"
#include "petit/maa_api_dispatch.hpp"
#include "petit/task_custom_sequence.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"

namespace {

int g_failures = 0;

void expect_true(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

void expect_eq_str(const std::string& got, const std::string& want, const char* msg) {
    if (got != want) {
        std::cerr << "[FAIL] " << msg << " got='" << got << "' want='" << want << "'\n";
        ++g_failures;
    }
}

// 原始标量双精度参考实现，用于逐像素验证优化后的 resize_area 误差 <= 1 LSB。
petit::Image resize_area_reference_double(const petit::ImageView& src, int dst_w, int dst_h) {
    const int sw = src.width();
    const int sh = src.height();
    const int c = src.channels();
    petit::Image dst(dst_w, dst_h, c);
    const double sx = static_cast<double>(sw) / static_cast<double>(dst_w);
    const double sy = static_cast<double>(sh) / static_cast<double>(dst_h);

    struct Span {
        int start = 0;
        int end = 0;
        std::vector<double> weights;
    };
    auto build_spans = [](int src_len, int dst_len, double scale) {
        std::vector<Span> spans(static_cast<std::size_t>(dst_len));
        for (int i = 0; i < dst_len; ++i) {
            const double f0 = i * scale;
            const double f1 = std::min(static_cast<double>(src_len), (i + 1) * scale);
            const int s0 = std::clamp(static_cast<int>(std::floor(f0)), 0, src_len - 1);
            const int s1 = std::clamp(static_cast<int>(std::ceil(f1)), s0 + 1, src_len);
            Span sp;
            sp.start = s0;
            sp.end = s1;
            double wsum = 0.0;
            for (int s = s0; s < s1; ++s) {
                const double ov = std::min(f1, static_cast<double>(s + 1)) - std::max(f0, static_cast<double>(s));
                const double w = std::max(0.0, ov);
                sp.weights.push_back(w);
                wsum += w;
            }
            if (wsum > 0.0) {
                for (double& w : sp.weights) w /= wsum;
            } else if (!sp.weights.empty()) {
                sp.weights[0] = 1.0;
            }
            spans[static_cast<std::size_t>(i)] = std::move(sp);
        }
        return spans;
    };
    const auto x_spans = build_spans(sw, dst_w, sx);
    const auto y_spans = build_spans(sh, dst_h, sy);

    for (int y = 0; y < dst_h; ++y) {
        const Span& ys = y_spans[static_cast<std::size_t>(y)];
        std::uint8_t* drow = dst.row(y);
        for (int x = 0; x < dst_w; ++x) {
            const Span& xs = x_spans[static_cast<std::size_t>(x)];
            double acc[4] = {0.0, 0.0, 0.0, 0.0};
            for (int sy_i = ys.start; sy_i < ys.end; ++sy_i) {
                const double wy = ys.weights[static_cast<std::size_t>(sy_i - ys.start)];
                const std::uint8_t* srow = src.row(sy_i);
                for (int sx_i = xs.start; sx_i < xs.end; ++sx_i) {
                    const double w = wy * xs.weights[static_cast<std::size_t>(sx_i - xs.start)];
                    const std::uint8_t* p = srow + sx_i * c;
                    for (int k = 0; k < c; ++k) {
                        acc[k] += p[k] * w;
                    }
                }
            }
            for (int k = 0; k < c; ++k) {
                const double v = std::clamp(acc[k], 0.0, 255.0);
                drow[x * c + k] = static_cast<std::uint8_t>(std::lround(v));
            }
        }
    }
    return dst;
}

petit::Image make_patterned_image(int w, int h, int c) {
    petit::Image img(w, h, c);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < w; ++x) {
            const std::uint32_t hash =
                (static_cast<std::uint32_t>(x) * 73856093u) ^ (static_cast<std::uint32_t>(y) * 19349663u);
            for (int k = 0; k < c; ++k) {
                const int grad = ((x * 255) / std::max(1, w - 1) + (y * 255) / std::max(1, h - 1)) / 2;
                const int ripple = static_cast<int>((hash >> (k * 7)) & 0x3Fu) - 32;
                row[x * c + k] = static_cast<std::uint8_t>(std::clamp(grad + ripple, 0, 255));
            }
        }
    }
    return img;
}

void verify_resize_accuracy(int sw, int sh, int dw, int dh, int c, const char* label) {
    const petit::Image src = make_patterned_image(sw, sh, c);
    const petit::Image ref = resize_area_reference_double(src.view(), dw, dh);
    const petit::Image fast = petit::resize(src.view(), dw, dh, petit::InterpMode::Area);
    expect_true(fast.width() == dw && fast.height() == dh && fast.channels() == c, label);

    int max_diff = 0;
    std::int64_t sum_diff = 0;
    const std::int64_t total = static_cast<std::int64_t>(dw) * dh * c;
    for (int y = 0; y < dh; ++y) {
        const std::uint8_t* r = ref.row(y);
        const std::uint8_t* f = fast.row(y);
        for (int i = 0; i < dw * c; ++i) {
            const int d = std::abs(static_cast<int>(r[i]) - static_cast<int>(f[i]));
            max_diff = std::max(max_diff, d);
            sum_diff += d;
        }
    }
    const double mae = static_cast<double>(sum_diff) / static_cast<double>(std::max<std::int64_t>(1, total));
    if (max_diff > 1 || mae >= 0.5) {
        std::cerr << "[FAIL] resize_area accuracy " << label << " max_diff=" << max_diff
                  << " mae=" << mae << "\n";
        ++g_failures;
    }
}

void test_resize_area_precision() {
    verify_resize_accuracy(1280, 720, 320, 192, 3, "1280x720->320x192 BGR24 (4x)");
    verify_resize_accuracy(1280, 720, 480, 288, 3, "1280x720->480x288 BGR24 (rational)");
    verify_resize_accuracy(192, 144, 96, 96, 3, "192x144->96x96 BGR24 (2x)");
    verify_resize_accuracy(320, 240, 320, 120, 1, "320x240->320x120 Gray8 (1x)");
    verify_resize_accuracy(137, 97, 53, 41, 4, "137x97->53x41 BGRA32 (prime)");
    // 补测 NEON 非整除尾块（2x: 74->37, 4x: 76->19）、混合缩放（横放大纵缩小）、1x1 及 2 通道通用路径。
    verify_resize_accuracy(74, 58, 37, 29, 3, "74x58->37x29 BGR24 (2x odd tail)");
    verify_resize_accuracy(76, 44, 19, 11, 3, "76x44->19x11 BGR24 (4x odd tail)");
    verify_resize_accuracy(64, 180, 128, 60, 3, "64x180->128x60 BGR24 (mixed scale)");
    verify_resize_accuracy(37, 29, 1, 1, 3, "37x29->1x1 BGR24 (1x1 target)");
    verify_resize_accuracy(63, 45, 25, 19, 2, "63x45->25x19 2ch (generic channel)");

    // 非连续 src_stride / dst_stride 带行填充验证。
    {
        const petit::Image tight_src = make_patterned_image(64, 48, 3);
        const petit::Image tight_dst = petit::resize(tight_src.view(), 32, 24, petit::InterpMode::Area);
        const int pad_src_stride = 64 * 3 + 17;
        const int pad_dst_stride = 32 * 3 + 13;
        std::vector<std::uint8_t> pad_src(static_cast<std::size_t>(pad_src_stride) * 48u, 0xAAu);
        for (int y = 0; y < 48; ++y) {
            std::copy_n(tight_src.row(y), 64 * 3, pad_src.data() + static_cast<std::size_t>(y) * pad_src_stride);
        }
        std::vector<std::uint8_t> pad_dst(static_cast<std::size_t>(pad_dst_stride) * 24u, 0x55u);
        expect_true(petit::common::resize_area_u8(
                        pad_src.data(), 64, 48, pad_src_stride, 3,
                        pad_dst.data(), 32, 24, pad_dst_stride),
                    "resize_area_u8 padded stride returns true");
        bool stride_match = true;
        for (int y = 0; y < 24 && stride_match; ++y) {
            const std::uint8_t* pd = pad_dst.data() + static_cast<std::size_t>(y) * pad_dst_stride;
            const std::uint8_t* td = tight_dst.row(y);
            for (int i = 0; i < 32 * 3; ++i) {
                if (pd[i] != td[i]) stride_match = false;
            }
            for (int i = 32 * 3; i < pad_dst_stride; ++i) {
                if (pd[i] != 0x55u) stride_match = false; // 哨兵字节不可被踩写
            }
        }
        expect_true(stride_match, "resize_area_u8 respects non-contiguous stride without overwriting padding");
    }

    // 非法入参与 int 乘法溢出护栏必须安全返回 false。
    {
        std::uint8_t dummy[16]{};
        expect_true(!petit::common::resize_area_u8(nullptr, 4, 4, 12, 3, dummy, 2, 2, 6), "null src rejected");
        expect_true(!petit::common::resize_area_u8(dummy, 0, 4, 12, 3, dummy, 2, 2, 6), "zero width rejected");
        expect_true(!petit::common::resize_area_u8(dummy, 1000000000, 1, 1000000000, 4, dummy, 2, 1, 8),
                    "int stride multiplication overflow rejected");
    }

    // 常数图像直流守恒验证：任意像素值 v 下采样后仍须严格等于 v。
    for (std::uint8_t v : {std::uint8_t{0}, std::uint8_t{1}, std::uint8_t{127}, std::uint8_t{255}}) {
        petit::Image solid(257, 145, 3, v);
        const petit::Image out = petit::resize(solid.view(), 93, 51, petit::InterpMode::Area);
        bool all_exact = true;
        for (int y = 0; y < out.height() && all_exact; ++y) {
            const std::uint8_t* row = out.row(y);
            for (int i = 0; i < out.width() * 3; ++i) {
                if (row[i] != v) {
                    all_exact = false;
                    break;
                }
            }
        }
        expect_true(all_exact, "resize_area DC preservation");
    }
}

bool images_byte_equal(const petit::Image& a, const petit::Image& b) {
    if (a.width() != b.width() || a.height() != b.height() || a.channels() != b.channels()) {
        return false;
    }
    const int row_bytes = a.width() * a.channels();
    for (int y = 0; y < a.height(); ++y) {
        if (!std::equal(a.row(y), a.row(y) + row_bytes, b.row(y))) {
            return false;
        }
    }
    return true;
}

void test_resize_area_exact_8to3_and_tls_cache() {
    // Exact8to3 多通道主尺寸（1280x720->480x288）及 NEON 8 组尾块边界（groups = 1, 3, 8, 11）。
    verify_resize_accuracy(1280, 720, 480, 288, 1, "Exact8to3 1280x720->480x288 Gray8");
    verify_resize_accuracy(1280, 720, 480, 288, 4, "Exact8to3 1280x720->480x288 BGRA32");
    verify_resize_accuracy(8, 8, 3, 3, 3, "Exact8to3 8x8->3x3 BGR24 (min group=1)");
    verify_resize_accuracy(24, 16, 9, 6, 1, "Exact8to3 24x16->9x6 Gray8 (groups=3)");
    verify_resize_accuracy(24, 16, 9, 6, 3, "Exact8to3 24x16->9x6 BGR24 (groups=3)");
    verify_resize_accuracy(24, 16, 9, 6, 4, "Exact8to3 24x16->9x6 BGRA32 (groups=3)");
    verify_resize_accuracy(64, 32, 24, 12, 1, "Exact8to3 64x32->24x12 Gray8 (groups=8)");
    verify_resize_accuracy(64, 32, 24, 12, 3, "Exact8to3 64x32->24x12 BGR24 (groups=8)");
    verify_resize_accuracy(64, 32, 24, 12, 4, "Exact8to3 64x32->24x12 BGRA32 (groups=8)");
    verify_resize_accuracy(88, 32, 33, 12, 1, "Exact8to3 88x32->33x12 Gray8 (groups=11 tail=3)");
    verify_resize_accuracy(88, 32, 33, 12, 3, "Exact8to3 88x32->33x12 BGR24 (groups=11 tail=3)");
    verify_resize_accuracy(88, 32, 33, 12, 4, "Exact8to3 88x32->33x12 BGRA32 (groups=11 tail=3)");
    verify_resize_accuracy(160, 64, 60, 24, 2, "Exact8to3 160x64->60x24 2ch (generic)");

    // 非连续 padded stride（奇数填充）与行尾哨兵字节校验，覆盖 c=1, 3, 4。
    for (int ch : {1, 3, 4}) {
        const petit::Image tight_src = make_patterned_image(1280, 720, ch);
        const petit::Image tight_dst = petit::resize(tight_src.view(), 480, 288, petit::InterpMode::Area);
        const int src_row_bytes = 1280 * ch;
        const int dst_row_bytes = 480 * ch;
        const int pad_src_stride = src_row_bytes + 19;
        const int pad_dst_stride = dst_row_bytes + 17;
        std::vector<std::uint8_t> pad_src(static_cast<std::size_t>(pad_src_stride) * 720u, 0xAAu);
        for (int y = 0; y < 720; ++y) {
            std::copy_n(tight_src.row(y), src_row_bytes,
                        pad_src.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(pad_src_stride));
        }
        std::vector<std::uint8_t> pad_dst(static_cast<std::size_t>(pad_dst_stride) * 288u, 0x55u);
        expect_true(petit::common::resize_area_u8(
                        pad_src.data(), 1280, 720, pad_src_stride, ch,
                        pad_dst.data(), 480, 288, pad_dst_stride),
                    "Exact8to3 padded stride returns true");
        bool match = true;
        for (int y = 0; y < 288 && match; ++y) {
            const std::uint8_t* pd = pad_dst.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(pad_dst_stride);
            const std::uint8_t* td = tight_dst.row(y);
            for (int i = 0; i < dst_row_bytes; ++i) {
                if (pd[i] != td[i]) {
                    match = false;
                    break;
                }
            }
            for (int i = dst_row_bytes; i < pad_dst_stride; ++i) {
                if (pd[i] != 0x55u) {
                    match = false;
                    break;
                }
            }
        }
        expect_true(match, "Exact8to3 respects non-contiguous stride without overwriting sentinels");
    }

    // Exact8to3 直流守恒验证。
    for (std::uint8_t v : {std::uint8_t{0}, std::uint8_t{1}, std::uint8_t{127}, std::uint8_t{255}}) {
        petit::Image solid(1280, 720, 3, v);
        const petit::Image out = petit::resize(solid.view(), 480, 288, petit::InterpMode::Area);
        bool exact = true;
        for (int y = 0; y < out.height() && exact; ++y) {
            const std::uint8_t* row = out.row(y);
            for (int i = 0; i < out.width() * 3; ++i) {
                if (row[i] != v) {
                    exact = false;
                    break;
                }
            }
        }
        expect_true(exact, "Exact8to3 DC preservation");
    }

    // 跨尺寸连续切换验证 thread_local span 缓存与行缓冲失效安全（含放大与通用通道切换后回到原尺寸）。
    const petit::Image src_1280_c3 = make_patterned_image(1280, 720, 3);
    const petit::Image ref_480_c3 = resize_area_reference_double(src_1280_c3.view(), 480, 288);
    const petit::Image first_480_c3 = petit::resize(src_1280_c3.view(), 480, 288, petit::InterpMode::Area);
    {
        int max_diff = 0;
        std::int64_t sum_diff = 0;
        for (int y = 0; y < 288; ++y) {
            const std::uint8_t* r = ref_480_c3.row(y);
            const std::uint8_t* f = first_480_c3.row(y);
            for (int i = 0; i < 480 * 3; ++i) {
                const int d = std::abs(static_cast<int>(r[i]) - static_cast<int>(f[i]));
                max_diff = std::max(max_diff, d);
                sum_diff += d;
            }
        }
        const double mae = static_cast<double>(sum_diff) / static_cast<double>(480 * 288 * 3);
        expect_true(max_diff <= 1 && mae < 0.5, "Exact8to3 1280x720->480x288 BGR24 vs double box reference");
    }

    verify_resize_accuracy(1280, 720, 320, 192, 3, "TLS switch 1280x720->320x192 c=3");
    verify_resize_accuracy(320, 240, 120, 90, 3, "TLS switch 320x240->120x90 c=3 (Exact8to3)");
    verify_resize_accuracy(192, 144, 96, 96, 4, "TLS switch 192x144->96x96 c=4 (Exact2x)");
    verify_resize_accuracy(137, 97, 53, 41, 3, "TLS switch 137x97->53x41 c=3 (General)");
    verify_resize_accuracy(63, 45, 25, 19, 2, "TLS switch 63x45->25x19 c=2 (General)");
    {
        // petit::resize(..., Area) 放大路径会改走 Bilinear，此处直调 resize_area_u8 验证放大场景 TLS 缓存与盒式精度。
        const petit::Image src_up = make_patterned_image(48, 36, 3);
        const petit::Image ref_up = resize_area_reference_double(src_up.view(), 160, 120);
        petit::Image got_up(160, 120, 3);
        expect_true(petit::common::resize_area_u8(
                        src_up.data(), 48, 36, src_up.stride(), 3,
                        got_up.data(), 160, 120, got_up.stride()),
                    "TLS switch 48x36->160x120 c=3 (upscale) returns true");
        int max_diff = 0;
        std::int64_t sum_diff = 0;
        for (int y = 0; y < 120; ++y) {
            const std::uint8_t* r = ref_up.row(y);
            const std::uint8_t* g = got_up.row(y);
            for (int i = 0; i < 160 * 3; ++i) {
                const int d = std::abs(static_cast<int>(r[i]) - static_cast<int>(g[i]));
                max_diff = std::max(max_diff, d);
                sum_diff += d;
            }
        }
        const double mae = static_cast<double>(sum_diff) / static_cast<double>(160 * 120 * 3);
        expect_true(max_diff <= 1 && mae < 0.5, "TLS switch 48x36->160x120 c=3 (upscale)");
    }

    const petit::Image second_480_c3 = petit::resize(src_1280_c3.view(), 480, 288, petit::InterpMode::Area);
    expect_true(images_byte_equal(first_480_c3, second_480_c3),
                "Exact8to3 result identical after cross-size TLS cache churn");

    // 双线程交错不同尺寸与通道调用，验证 thread_local 隔离零串扰。
    const petit::Image src_1280_c1 = make_patterned_image(1280, 720, 1);
    const petit::Image expect_480_c1 = petit::resize(src_1280_c1.view(), 480, 288, petit::InterpMode::Area);
    const petit::Image src_137_c4 = make_patterned_image(137, 97, 4);
    const petit::Image expect_53_c4 = petit::resize(src_137_c4.view(), 53, 41, petit::InterpMode::Area);
    const petit::Image src_192_c3 = make_patterned_image(192, 144, 3);
    const petit::Image expect_96_c3 = petit::resize(src_192_c3.view(), 96, 96, petit::InterpMode::Area);
    std::atomic<bool> mt_ok{true};
    std::thread t1([&]() {
        for (int i = 0; i < 8; ++i) {
            if (!images_byte_equal(petit::resize(src_1280_c3.view(), 480, 288, petit::InterpMode::Area), first_480_c3) ||
                !images_byte_equal(petit::resize(src_192_c3.view(), 96, 96, petit::InterpMode::Area), expect_96_c3)) {
                mt_ok.store(false, std::memory_order_relaxed);
            }
        }
    });
    std::thread t2([&]() {
        for (int i = 0; i < 8; ++i) {
            if (!images_byte_equal(petit::resize(src_1280_c1.view(), 480, 288, petit::InterpMode::Area), expect_480_c1) ||
                !images_byte_equal(petit::resize(src_137_c4.view(), 53, 41, petit::InterpMode::Area), expect_53_c4)) {
                mt_ok.store(false, std::memory_order_relaxed);
            }
        }
    });
    t1.join();
    t2.join();
    expect_true(mt_ok.load(std::memory_order_relaxed), "resize_area_u8 TLS cache thread-safe across concurrent sizes");
}

void test_error_codes_and_result() {
    using petit::ErrorCode;
    const std::array<std::pair<ErrorCode, const char*>, 25> kCodes = {{
        {ErrorCode::EnvResourceMissing, "ENV_RESOURCE_MISSING"},
        {ErrorCode::EnvRuntimeUnavailable, "ENV_RUNTIME_UNAVAILABLE"},
        {ErrorCode::ModelFileMissing, "MODEL_FILE_MISSING"},
        {ErrorCode::ModelLoadFailed, "MODEL_LOAD_FAILED"},
        {ErrorCode::ModelShapeMismatch, "MODEL_SHAPE_MISMATCH"},
        {ErrorCode::ModelInferFailed, "MODEL_INFER_FAILED"},
        {ErrorCode::ModelInferSlow, "MODEL_INFER_SLOW"},
        {ErrorCode::ModelEpFallback, "MODEL_EP_FALLBACK"},
        {ErrorCode::ModelEpCircuitOpen, "MODEL_EP_CIRCUIT_OPEN"},
        {ErrorCode::PerceptionEmptyFrame, "PERCEPTION_EMPTY_FRAME"},
        {ErrorCode::PerceptionStaleFrame, "PERCEPTION_STALE_FRAME"},
        {ErrorCode::PerceptionOcrFailed, "PERCEPTION_OCR_FAILED"},
        {ErrorCode::GuardNetworkCircuitOpen, "GUARD_NETWORK_CIRCUIT_OPEN"},
        {ErrorCode::GuardPaymentRiskBlocked, "GUARD_PAYMENT_RISK_BLOCKED"},
        {ErrorCode::GuardOverlayTimeout, "GUARD_OVERLAY_TIMEOUT"},
        {ErrorCode::GuardEatBlocked, "GUARD_EAT_BLOCKED"},
        {ErrorCode::GuardToolBroken, "GUARD_TOOL_BROKEN"},
        {ErrorCode::GuardBaitExhausted, "GUARD_BAIT_EXHAUSTED"},
        {ErrorCode::StorageIoFailed, "STORAGE_IO_FAILED"},
        {ErrorCode::StorageDualCorruption, "STORAGE_DUAL_CORRUPTION"},
        {ErrorCode::TaskInvalidConfig, "TASK_INVALID_CONFIG"},
        {ErrorCode::TaskTimeout, "TASK_TIMEOUT"},
        {ErrorCode::TaskCancelled, "TASK_CANCELLED"},
        {ErrorCode::TaskPreconditionFailed, "TASK_PRECONDITION_FAILED"},
        {ErrorCode::TaskInternalError, "TASK_INTERNAL_ERROR"},
    }};
    for (const auto& [code, name] : kCodes) {
        expect_eq_str(std::string(petit::error_code_to_string(code)), name, "error_code_to_string");
    }

    const auto ok_r = petit::Result<int>::success(42);
    expect_true(ok_r.ok() && ok_r.value == 42 && ok_r.code == ErrorCode::None, "Result<int>::success");

    const auto fail_r = petit::Result<int>::failure(ErrorCode::ModelLoadFailed, "bad graph");
    expect_true(!fail_r.ok() && fail_r.code == ErrorCode::ModelLoadFailed && fail_r.error == "bad graph",
                "Result<int>::failure(code, msg)");

    const auto fail_default_msg = petit::Result<int>::failure(ErrorCode::StorageIoFailed);
    expect_true(!fail_default_msg.ok() && fail_default_msg.error == "STORAGE_IO_FAILED",
                "Result<int>::failure(code) populates error string");

    const auto void_ok = petit::Result<void>::success();
    const auto void_err = petit::Result<void>::failure(ErrorCode::TaskCancelled, "stopped");
    expect_true(void_ok.ok() && !void_err.ok() && void_err.code == ErrorCode::TaskCancelled, "Result<void>");
}

void test_log_rate_limiter() {
    petit::common::LogRateLimiter limiter(5.0);
    const auto d1 = limiter.check("ModelRunner", petit::ErrorCode::ModelInferSlow, 10.0);
    expect_true(d1.emit && d1.repeat_count == 1, "LogRateLimiter first hit emits immediately");

    const auto d2 = limiter.check("ModelRunner", petit::ErrorCode::ModelInferSlow, 11.0);
    const auto d3 = limiter.check("ModelRunner", petit::ErrorCode::ModelInferSlow, 14.9);
    expect_true(!d2.emit && !d3.emit, "LogRateLimiter suppresses within 5s window");

    // 不同错误码维度彼此独立，必须立刻放行。
    const auto d_other = limiter.check("ModelRunner", petit::ErrorCode::ModelEpFallback, 12.0);
    expect_true(d_other.emit && d_other.repeat_count == 1, "LogRateLimiter isolates (module, error_code)");

    const auto d4 = limiter.check("ModelRunner", petit::ErrorCode::ModelInferSlow, 15.0);
    expect_true(d4.emit && d4.repeat_count == 3, "LogRateLimiter aggregates repeat_count after 5s");

    (void)limiter.check("ModelRunner", petit::ErrorCode::ModelInferSlow, 16.0);
    (void)limiter.check("ModelRunner", petit::ErrorCode::ModelInferSlow, 17.0);
    const auto flushed = limiter.flush_suppressed(18.0, true);
    expect_true(flushed.size() == 1u && flushed[0].suppressed_count == 2 &&
                    flushed[0].error_code == "MODEL_INFER_SLOW",
                "LogRateLimiter flush_suppressed reports suppressed_count");
    expect_eq_str(petit::common::LogRateLimiter::format_suppressed_suffix(1),
                  " (suppressed_repeat_count=1)",
                  "format_suppressed_suffix preserves count=1");

    // 4 线程并发压测验证线程安全与无计数丢失。
    petit::common::LogRateLimiter mt_limiter(5.0);
    std::atomic<int> emitted_total{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&, t]() {
            for (int i = 0; i < 200; ++i) {
                const auto d = mt_limiter.check("MT", petit::ErrorCode::ModelInferSlow, 100.0 + t * 0.001 + i * 0.0001);
                if (d.emit) emitted_total.fetch_add(d.repeat_count, std::memory_order_relaxed);
            }
        });
    }
    for (auto& w : workers) w.join();
    int flushed_total = 0;
    for (const auto& rec : mt_limiter.flush_suppressed(102.0, true)) {
        flushed_total += rec.suppressed_count;
    }
    expect_true(emitted_total.load() + flushed_total == 800,
                "LogRateLimiter concurrent check + flush preserves exact total count (800)");

    // 补测 format_pi_config_ack_line 敏感字段脱敏。
    const auto redacted_ack = petit::common::format_pi_config_ack_line(
        "PetitVisitStarCode",
        R"({"_petit_stamp":{"sessionId":"s1","taskName":"visit","configHash":"h1"},"star_code":"SECRET123","visit_star_code":"SECRET456"})");
    expect_true(redacted_ack.has_value() &&
                    redacted_ack->find("SECRET123") == std::string::npos &&
                    redacted_ack->find("SECRET456") == std::string::npos &&
                    redacted_ack->find("[REDACTED_SECRET]") != std::string::npos,
                "format_pi_config_ack_line redacts star_code and visit_star_code");

    // 补测 ThrottleTimer 时钟回拨恢复。
    petit::common::ThrottleTimer tt(5.0);
    expect_true(tt.try_acquire(10.0) && !tt.ready(12.0) && tt.ready(8.0) && tt.try_acquire(8.0),
                "ThrottleTimer recovers on clock rollback");
}

void test_coord_mapper_720_and_custom_sequence_regression() {
    petit::CoordMapper mapper(1920, 1080);
    const petit::Rect r = mapper.map_720(100.0, 200.0, 300.0, 100.0);
    expect_true(r.x == 150 && r.y == 300 && r.w == 450 && r.h == 150, "CoordMapper::map_720 1080p");
    const petit::Point pt = mapper.map_pt_720(100.0, 200.0);
    expect_true(pt.x == 150 && pt.y == 300, "CoordMapper::map_pt_720 1080p");
    expect_true(std::abs(mapper.to_720_x(150.0) - 100.0) < 1e-6 &&
                    std::abs(mapper.to_720_y(300.0) - 200.0) < 1e-6,
                "CoordMapper::to_720_x/y");

    class FakeClock final : public petit::IClock {
    public:
        double now = 0.0;
        double now_s() const override { return now; }
        void sleep_s(double seconds) override {
            if (seconds > 0.0) now += seconds;
        }
    };

    class DummyTouch final : public petit::ITouchBackend {
    public:
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };

    FakeClock clock;
    clock.now = 1000.0;
    DummyTouch touch_be;
    petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::TaskContext ctx{};
    ctx.clock = &clock;
    ctx.touch = &touch;
    ctx.mapper = &mapper;

    // 回归原 test_custom_sequence 死循环场景：多段 wait 叠加引发 IEEE-754 尾数残余。
    const auto cfg_r = petit::CustomSequenceConfig::from_json(
        R"({"display_id":2,"schemaVersion":1,"steps":[{"id":"w1","type":"wait","durationMs":350},{"id":"w2","type":"wait","durationMs":150}]})");
    expect_true(cfg_r.ok(), "CustomSequenceConfig::from_json ok");
    if (cfg_r.ok()) {
        const auto res = petit::run_custom_sequence(ctx, cfg_r.value);
        expect_true(res.ok && res.steps_executed == 2, "CustomSequence wait regression finishes cleanly");
    }
}

// ---- Mock MaaApiTable 驱动全量 37 Action TASK_RESULT 与 MaaFrameSource 日志路由验证 ----

struct FakeMaaState {
    std::vector<std::uint8_t> frame_bgr;
    std::string controller_info_json;
    int ctrl_info_calls = 0;
    bool return_controller = false;
    int fake_tasker_dummy = 1;
    int fake_ctrl_dummy = 2;
    int fake_ctx_dummy = 3;
};

FakeMaaState g_maa;

MaaCtrlId MAA_CALL m_ctrl_ok_4(MaaController*, int32_t, int32_t, int32_t, int32_t) { return 1; }
MaaCtrlId MAA_CALL m_ctrl_ok_1(MaaController*, int32_t) { return 1; }
MaaCtrlId MAA_CALL m_ctrl_swipe(MaaController*, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t) { return 1; }
MaaCtrlId MAA_CALL m_ctrl_str(MaaController*, const char*) { return 1; }
MaaCtrlId MAA_CALL m_ctrl_sc(MaaController*) { return 1; }
MaaStatus MAA_CALL m_ctrl_wait(const MaaController*, MaaCtrlId) { return MaaStatus_Succeeded; }
MaaBool MAA_CALL m_ctrl_cached_img(const MaaController*, MaaImageBuffer*) { return g_maa.frame_bgr.empty() ? 0 : 1; }
MaaBool MAA_CALL m_ctrl_res(const MaaController*, int32_t* w, int32_t* h) {
    if (w) *w = 1280;
    if (h) *h = 720;
    return 1;
}
MaaBool MAA_CALL m_ctrl_info(const MaaController*, MaaStringBuffer*) {
    ++g_maa.ctrl_info_calls;
    return g_maa.controller_info_json.empty() ? 0 : 1;
}
MaaImageBuffer* MAA_CALL m_img_create(void) { return reinterpret_cast<MaaImageBuffer*>(&g_maa.frame_bgr); }
void MAA_CALL m_img_destroy(MaaImageBuffer*) {}
MaaBool MAA_CALL m_img_empty(const MaaImageBuffer*) { return g_maa.frame_bgr.empty() ? 1 : 0; }
int32_t MAA_CALL m_img_w(const MaaImageBuffer*) { return 16; }
int32_t MAA_CALL m_img_h(const MaaImageBuffer*) { return 16; }
int32_t MAA_CALL m_img_c(const MaaImageBuffer*) { return 3; }
void* MAA_CALL m_img_raw(const MaaImageBuffer*) { return g_maa.frame_bgr.empty() ? nullptr : g_maa.frame_bgr.data(); }
MaaBool MAA_CALL m_img_set_raw(MaaImageBuffer*, void*, int32_t, int32_t, int32_t) { return 1; }
MaaStringBuffer* MAA_CALL m_str_create(void) { return reinterpret_cast<MaaStringBuffer*>(&g_maa.controller_info_json); }
void MAA_CALL m_str_destroy(MaaStringBuffer*) {}
MaaBool MAA_CALL m_str_empty(const MaaStringBuffer*) { return g_maa.controller_info_json.empty() ? 1 : 0; }
const char* MAA_CALL m_str_get(const MaaStringBuffer*) { return g_maa.controller_info_json.c_str(); }
MaaSize MAA_CALL m_str_size(const MaaStringBuffer*) { return g_maa.controller_info_json.size(); }
MaaTasker* MAA_CALL m_ctx_tasker(const MaaContext*) { return reinterpret_cast<MaaTasker*>(&g_maa.fake_tasker_dummy); }
MaaRecoId MAA_CALL m_ctx_reco(MaaContext*, const char*, const char*, const MaaImageBuffer*) { return 0; }
MaaController* MAA_CALL m_tasker_ctrl(const MaaTasker*) {
    return g_maa.return_controller ? reinterpret_cast<MaaController*>(&g_maa.fake_ctrl_dummy) : nullptr;
}
MaaResource* MAA_CALL m_tasker_res(const MaaTasker*) { return nullptr; }
MaaBool MAA_CALL m_tasker_detail(const MaaTasker*, MaaRecoId, MaaStringBuffer*, MaaStringBuffer*,
                                 MaaBool*, MaaRect*, MaaStringBuffer*, MaaImageBuffer*, MaaImageListBuffer*) { return 0; }
MaaTaskId MAA_CALL m_tasker_stop(MaaTasker*) { return 1; }
MaaBool MAA_CALL m_tasker_stopping(const MaaTasker*) { return 0; }
MaaBool MAA_CALL m_res_opt(MaaResource*, MaaResOption, MaaOptionValue, MaaOptionValueSize) { return 1; }

petit::MaaApiTable make_mock_api() {
    petit::MaaApiTable t{};
    t.ControllerPostTouchDown = m_ctrl_ok_4;
    t.ControllerPostTouchMove = m_ctrl_ok_4;
    t.ControllerPostTouchUp = m_ctrl_ok_1;
    t.ControllerPostSwipeV2 = m_ctrl_swipe;
    t.ControllerPostClickKey = m_ctrl_ok_1;
    t.ControllerPostInputText = m_ctrl_str;
    t.ControllerPostStartApp = m_ctrl_str;
    t.ControllerPostScreencap = m_ctrl_sc;
    t.ControllerWait = m_ctrl_wait;
    t.ControllerCachedImage = m_ctrl_cached_img;
    t.ControllerGetResolution = m_ctrl_res;
    t.ControllerGetInfo = m_ctrl_info;
    t.ImageBufferCreate = m_img_create;
    t.ImageBufferDestroy = m_img_destroy;
    t.ImageBufferIsEmpty = m_img_empty;
    t.ImageBufferWidth = m_img_w;
    t.ImageBufferHeight = m_img_h;
    t.ImageBufferChannels = m_img_c;
    t.ImageBufferGetRawData = m_img_raw;
    t.ImageBufferSetRawData = m_img_set_raw;
    t.StringBufferCreate = m_str_create;
    t.StringBufferDestroy = m_str_destroy;
    t.StringBufferIsEmpty = m_str_empty;
    t.StringBufferGet = m_str_get;
    t.StringBufferSize = m_str_size;
    t.StringBufferSet = [](MaaStringBuffer*, const char*) -> MaaBool { return 1; };
    t.ContextGetTasker = m_ctx_tasker;
    t.ContextRunRecognitionDirect = m_ctx_reco;
    t.ContextRunRecognition = m_ctx_reco;
    t.TaskerGetController = m_tasker_ctrl;
    t.TaskerGetResource = m_tasker_res;
    t.TaskerGetRecognitionDetail = m_tasker_detail;
    t.TaskerPostStop = m_tasker_stop;
    t.TaskerStopping = m_tasker_stopping;
    t.ResourceSetOption = m_res_opt;
    return t;
}

void test_frame_source_log_routing() {
    const petit::MaaApiTable api = make_mock_api();
    g_maa.frame_bgr.assign(16u * 16u * 3u, 80u);
    petit::FrameStamp stale_stamp{};
    stale_stamp.protocol_version = petit::kFrameStampProtocolVersion;
    stale_stamp.generation = 1;
    stale_stamp.monotonic_ns = 1000000000LL;
    stale_stamp.frame_seq = 9;
    stale_stamp.blank_seeded = false;
    g_maa.controller_info_json = petit::serialize_frame_stamp_json(stale_stamp);

    auto* ctrl = reinterpret_cast<MaaController*>(&g_maa.fake_ctrl_dummy);
    petit::agent_rt::MaaFrameSource src(api, ctrl);
    std::vector<std::string> logs;
    src.set_log_callback([&](std::string_view line) { logs.emplace_back(line); });

    petit::FrameFreshnessPolicy policy{};
    policy.min_generation = 2; // 强制触发代次不匹配陈旧帧拒绝。
    policy.max_age_ns = 500000000LL;

    for (int i = 0; i < 5; ++i) {
        const auto r = src.capture_fresh(1000000000LL + static_cast<std::int64_t>(i) * 100000000LL, policy);
        expect_true(!r.ok() && r.code == petit::ErrorCode::PerceptionStaleFrame,
                    "MaaFrameSource::capture_fresh rejects stale frame with PerceptionStaleFrame");
    }
    expect_true(logs.size() == 1u, "MaaFrameSource routes stale warning to log callback and rate-limits burst");
    if (!logs.empty()) {
        expect_true(logs[0].find("PERCEPTION_STALE_FRAME") != std::string::npos,
                    "MaaFrameSource log contains PERCEPTION_STALE_FRAME");
    }

    // 超过 5 秒窗口后再次触发，应携带 repeat_count=5 汇总输出；再触发 2 次后析构冲刷 suppressed_repeat_count=2。
    const auto r_after = src.capture_fresh(6500000000LL, policy);
    expect_true(!r_after.ok(), "stale frame after 5s still rejected");
    expect_true(logs.size() == 2u && logs[1].find("repeat_count=5") != std::string::npos,
                "MaaFrameSource stale warning carries repeat_count after 5s");
    (void)src.capture_fresh(6600000000LL, policy);
    (void)src.capture_fresh(6700000000LL, policy);
    src.flush_suppressed_logs();
    expect_true(logs.size() == 3u && logs[2].find("suppressed_repeat_count=2") != std::string::npos,
                "MaaFrameSource flush_suppressed_logs emits remaining suppressed count");
}

void test_frame_source_capture_hotpath_and_pool() {
    const petit::MaaApiTable api = make_mock_api();
    g_maa.frame_bgr.assign(16u * 16u * 3u, 64u);
    g_maa.ctrl_info_calls = 0;

    petit::FrameStamp valid_stamp{};
    valid_stamp.protocol_version = petit::kFrameStampProtocolVersion;
    valid_stamp.generation = 7;
    valid_stamp.monotonic_ns = 2'000'000'000LL;
    valid_stamp.frame_seq = 123;
    valid_stamp.blank_seeded = false;
    g_maa.controller_info_json = petit::serialize_frame_stamp_json(valid_stamp);

    auto* ctrl = reinterpret_cast<MaaController*>(&g_maa.fake_ctrl_dummy);
    petit::Image surviving_after_source_destroy;
    {
        petit::agent_rt::MaaFrameSource src(api, ctrl);
        int observer_calls = 0;
        src.set_frame_observer([&](const petit::ImageView& v) {
            if (v.width() == 16 && v.height() == 16 && v.channels() == 3) {
                ++observer_calls;
            }
        });

        // 1. capture() 不得调用 ControllerGetInfo 解析后丢弃 FrameStamp，且单帧释放后复用缓冲地址。
        const std::uint8_t* first_buf_addr = nullptr;
        {
            auto r1 = src.capture();
            expect_true(r1.ok(), "MaaFrameSource::capture succeeds");
            expect_true(g_maa.ctrl_info_calls == 0,
                        "MaaFrameSource::capture skips ControllerGetInfo JSON query");
            expect_true(observer_calls == 1, "MaaFrameSource::capture triggers frame observer");
            first_buf_addr = r1.value.data();
            expect_true(first_buf_addr != g_maa.frame_bgr.data(),
                        "MaaFrameSource::capture returns owned Image rather than raw MaaImageBuffer view");
        }

        // 第 2 帧应在缓冲归还后复用同一块内存，同时支持多帧并发持有且互不覆写。
        g_maa.frame_bgr[0] = 11u;
        auto r2 = src.capture();
        expect_true(r2.ok() && g_maa.ctrl_info_calls == 0,
                    "second capture succeeds without ControllerGetInfo");
        expect_true(r2.value.data() == first_buf_addr,
                    "MaaFrameSource reuses recycled frame buffer after prior Image destruction");
        expect_true(r2.value.data()[0] == 11u, "second capture has updated pixel data");

        g_maa.frame_bgr[0] = 22u;
        auto r3 = src.capture();
        expect_true(r3.ok(), "concurrent third capture succeeds");
        expect_true(r3.value.data() != r2.value.data(),
                    "concurrently live frames own distinct buffers without cross-frame overwrite");
        expect_true(r2.value.data()[0] == 11u && r3.value.data()[0] == 22u,
                    "prior live frame remains intact after next capture");

        // 2. capture_stamped() 保留完整 FrameStamp 解析语义。
        g_maa.frame_bgr[0] = 33u;
        auto rs = src.capture_stamped();
        expect_true(rs.ok(), "MaaFrameSource::capture_stamped succeeds");
        expect_true(g_maa.ctrl_info_calls == 1,
                    "MaaFrameSource::capture_stamped queries ControllerGetInfo once");
        expect_true(rs.value.stamp.is_known() && rs.value.stamp.generation == 7 &&
                        rs.value.stamp.frame_seq == 123,
                    "MaaFrameSource::capture_stamped parses FrameStamp accurately");
        surviving_after_source_destroy = std::move(rs.value.image);
    }

    // 3. MaaFrameSource 销毁后，此前返回的池化 Image 仍完整可读且析构安全（零 UAF）。
    expect_true(!surviving_after_source_destroy.empty() &&
                    surviving_after_source_destroy.data()[0] == 33u,
                "captured Image remains valid after MaaFrameSource destruction");
}

void test_all_37_actions_emit_task_result() {
    std::size_t action_count = 0;
    const auto* actions = petit::agent_rt::get_registered_actions(action_count);
    expect_true(actions != nullptr && action_count == 50u, "All 50 actions are registered");

    const petit::MaaApiTable api = make_mock_api();
    g_maa.return_controller = false;
    g_maa.frame_bgr.clear();
    g_maa.controller_info_json.clear();

    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto tmp_dir = std::filesystem::temp_directory_path() /
                         ("petit_m1_task_result_" + std::to_string(stamp));
    std::filesystem::create_directories(tmp_dir);
    auto cleanup_guard = petit::common::make_scope_guard([&]() {
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir, ec);
    });

    std::vector<std::string> captured_lines;
    auto log_cb = [](const char* line, int, void* ud) {
        if (line && ud) {
            static_cast<std::vector<std::string>*>(ud)->emplace_back(line);
        }
    };

    petit::agent_rt::AgentRuntime rt{};
    rt.api = &api;
    rt.log_sink = {log_cb, &captured_lines};
    rt.result_dir = tmp_dir;

    auto* fake_ctx = reinterpret_cast<MaaContext*>(&g_maa.fake_ctx_dummy);

    for (std::size_t i = 0; i < action_count; ++i) {
        captured_lines.clear();
        const std::string action_name = actions[i].name;
        const std::string result_file = "res_" + std::to_string(i) + ".json";
        {
            std::ofstream ofs(tmp_dir / "active_task.json", std::ios::binary | std::ios::trunc);
            ofs << R"({"executionId":"exec-m1","taskInstanceId":"inst-)" << i
                << R"(","taskAttempt":1,"displayGeneration":7,"taskName":")" << action_name
                << R"(","entry":")" << action_name
                << R"(","resultFile":")" << result_file << R"("})";
        }

        const MaaBool ret = actions[i].cb(fake_ctx, 1, "node", action_name.c_str(), "{}", 0, nullptr, &rt);
        expect_true(ret == 0, "Action returns 0 when controller unavailable");

        std::vector<std::string> tr_lines;
        std::size_t task_timing_lines = 0u;
        for (const auto& line : captured_lines) {
            if (line.rfind("@@PETIT:TASK_RESULT@@ ", 0) == 0) {
                tr_lines.push_back(line.substr(std::string_view("@@PETIT:TASK_RESULT@@ ").size()));
            }
            if (line.rfind("@@PETIT:METRIC@@ ", 0) == 0 &&
                line.find("\"event\":\"task_timing\"") != std::string::npos) {
                ++task_timing_lines;
            }
        }
        const bool is_declarative_leaf =
            (action_name == "PetitGuardInterruptAction" || action_name == "PetitMaskedInputAction");
        if (is_declarative_leaf) {
            // 声明式 Pipeline 薄叶子动作严禁发射 TASK_RESULT 或 task_timing，防止劫持外层任务终态与原生遥测。
            expect_true(tr_lines.empty(), "Declarative leaf action must emit 0 TASK_RESULT lines");
            expect_true(task_timing_lines == 0u, "Declarative leaf action must emit 0 task_timing lines");
            expect_true(!std::filesystem::exists(tmp_dir / result_file),
                        "Declarative leaf action must not overwrite outer TASK_RESULT file");
            continue;
        }
        if (tr_lines.size() != 1u) {
            std::cerr << "[FAIL] action=" << action_name << " emitted " << tr_lines.size()
                      << " TASK_RESULT lines (expected exactly 1)\n";
            ++g_failures;
            continue;
        }

        const auto parsed = petit::parse_json(tr_lines[0]);
        expect_true(parsed.ok() && parsed.value.is_object(), "TASK_RESULT is valid JSON object");
        if (parsed.ok() && parsed.value.is_object()) {
            const auto& o = parsed.value;
            expect_eq_str(o.find("action") ? o.find("action")->as_string() : "", action_name, "TASK_RESULT.action");
            expect_true(o.find("ok") != nullptr && !o.find("ok")->as_bool(true), "TASK_RESULT.ok == false");
            expect_true(o.find("success") != nullptr && !o.find("success")->as_bool(true), "TASK_RESULT.success == false");
            expect_true(o.find("error_code") != nullptr && !o.find("error_code")->as_string().empty(),
                        "TASK_RESULT.error_code non-empty");
            expect_true(o.find("stage") != nullptr && !o.find("stage")->as_string().empty(),
                        "TASK_RESULT.stage non-empty");
            const std::string want_mat(petit::common::task_maturity_to_string(
                petit::common::action_maturity(action_name)));
            expect_eq_str(o.find("maturity") ? o.find("maturity")->as_string() : "",
                          want_mat, "TASK_RESULT.maturity matches 37-action table");
            expect_eq_str(o.find("executionId") ? o.find("executionId")->as_string() : "",
                          "exec-m1", "TASK_RESULT.executionId");
        }
        expect_true(std::filesystem::exists(tmp_dir / result_file),
                    "TASK_RESULT atomic file written for every action");
    }

    // 额外验证 config_ack 语义哈希不匹配时通过 run_guarded_action 发出 TASK_INVALID_CONFIG。
    g_maa.return_controller = true;
    g_maa.frame_bgr.assign(16u * 16u * 3u, 50u);
    captured_lines.clear();
    const char* bad_ack_param =
        R"({"_petit_stamp":{"sessionId":"s1","taskName":"mail","configHash":"h1","semanticHash":"deadbeef"}})";
    const MaaBool ack_ret = petit::agent_rt::run_guarded_action(
        fake_ctx, bad_ack_param, &rt, "PetitClaimMail", false,
        [](petit::TaskContext&, std::string_view) { return true; },
        true);
    expect_true(ack_ret == 0, "config_ack mismatch blocks action execution");
    bool saw_invalid_cfg = false;
    for (const auto& line : captured_lines) {
        if (line.rfind("@@PETIT:TASK_RESULT@@ ", 0) == 0 &&
            line.find("TASK_INVALID_CONFIG") != std::string::npos) {
            saw_invalid_cfg = true;
        }
    }
    expect_true(saw_invalid_cfg, "config_ack mismatch emits TASK_INVALID_CONFIG");

    // 额外验证正常成功路径（run_guarded_action 返回 1，发出 ok=true / SUCCEEDED / is_fallback=true）。
    captured_lines.clear();
    const MaaBool ok_ret = petit::agent_rt::run_guarded_action(
        fake_ctx, "{}", &rt, "PetitClaimMail", false,
        [](petit::TaskContext&, std::string_view) { return true; },
        true);
    expect_true(ok_ret == 1, "run_guarded_action success returns 1");
    bool saw_succeeded = false;
    for (const auto& line : captured_lines) {
        if (line.rfind("@@PETIT:TASK_RESULT@@ ", 0) == 0) {
            const auto p = petit::parse_json(line.substr(22));
            if (p.ok() && p.value.find("ok") && p.value.find("ok")->as_bool(false) &&
                p.value.find("is_fallback") && p.value.find("is_fallback")->as_bool(false) &&
                p.value.find("outcome") && p.value.find("outcome")->as_string() == "SUCCEEDED") {
                saw_succeeded = true;
            }
        }
    }
    expect_true(saw_succeeded, "run_guarded_action success emits ok=true SUCCEEDED is_fallback=true");

    // 额外验证异常路径（is_fallback=false / stage=exception）与非用户取消无错误码回落 TASK_INTERNAL_ERROR。
    captured_lines.clear();
    const MaaBool exc_ret = petit::agent_rt::run_guarded_action(
        fake_ctx, "{}", &rt, "PetitClaimMail", false,
        [](petit::TaskContext&, std::string_view) -> bool { throw std::runtime_error("boom"); },
        true);
    expect_true(exc_ret == 0, "run_guarded_action exception returns 0");
    bool saw_exc = false;
    for (const auto& line : captured_lines) {
        if (line.rfind("@@PETIT:TASK_RESULT@@ ", 0) == 0) {
            const auto p = petit::parse_json(line.substr(22));
            if (p.ok() && p.value.find("stage") && p.value.find("stage")->as_string() == "exception" &&
                p.value.find("is_fallback") && !p.value.find("is_fallback")->as_bool(true)) {
                saw_exc = true;
            }
        }
    }
    expect_true(saw_exc, "run_guarded_action exception emits stage=exception is_fallback=false");

    captured_lines.clear();
    rt.stop_requested.store(true);
    {
        std::ofstream ofs(tmp_dir / "stop_signal.json", std::ios::binary | std::ios::trunc);
        ofs << R"({"executionId":"exec-m1","stopOrigin":"GUARD_CIRCUIT","errorCode":"","reason":"guard stop"})";
    }
    const MaaBool stop_ret = petit::agent_rt::run_guarded_action(
        fake_ctx, "{}", &rt, "PetitClaimMail", false,
        [](petit::TaskContext&, std::string_view) { return false; },
        true);
    rt.stop_requested.store(false);
    expect_true(stop_ret == 0, "run_guarded_action non-user-cancel returns 0");
    bool saw_non_user_failed = false;
    for (const auto& line : captured_lines) {
        if (line.rfind("@@PETIT:TASK_RESULT@@ ", 0) == 0) {
            const auto p = petit::parse_json(line.substr(22));
            if (p.ok() && p.value.find("outcome") && p.value.find("outcome")->as_string() == "FAILED" &&
                p.value.find("error_code") && p.value.find("error_code")->as_string() == "TASK_INTERNAL_ERROR") {
                saw_non_user_failed = true;
            }
        }
    }
    expect_true(saw_non_user_failed, "non-user cancel with empty errorCode maps to FAILED + TASK_INTERNAL_ERROR");
}

} // namespace

int main() {
    test_resize_area_precision();
    test_resize_area_exact_8to3_and_tls_cache();
    test_error_codes_and_result();
    test_log_rate_limiter();
    test_coord_mapper_720_and_custom_sequence_regression();
    test_frame_source_log_routing();
    test_frame_source_capture_hotpath_and_pool();
    test_all_37_actions_emit_task_result();

    if (g_failures > 0) {
        std::cerr << "[SUMMARY] test_m1_common_base FAILED (" << g_failures << " failures)\n";
        return 1;
    }
    std::cout << "[SUMMARY] test_m1_common_base PASSED (all 37 actions + resize_area + L0 base verified)\n";
    return 0;
}
