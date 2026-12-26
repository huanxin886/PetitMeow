#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// 物理验证 L0 独立静态库 petit_common 零向上依赖 petit_core（本测试仅链接 petit_common）。
#include "petit/common/input/input_guards.hpp"
#include "petit/common/input/touch_actions.hpp"
#include "petit/common/json/json_extract.hpp"
#include "petit/common/math/angle.hpp"
#include "petit/common/math/geometry.hpp"
#include "petit/common/runtime/error.hpp"
#include "petit/common/runtime/log.hpp"
#include "petit/common/runtime/log_context.hpp"
#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/number_parse.hpp"
#include "petit/common/text/sha256.hpp"
#include "petit/common/text/utf8.hpp"
#include "petit/common/vision/color.hpp"
#include "petit/common/vision/connected_components.hpp"
#include "petit/common/vision/mask_ops.hpp"
#include "petit/common/vision/morphology.hpp"
#include "petit/common/vision/resize_area.hpp"
#include "petit/image.hpp"

namespace {

int g_failures = 0;

void expect_true(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

struct MockClock {
    double now = 0.0;
    bool stalled = false;
    int sleep_calls = 0;
    double now_s() const { return now; }
    void sleep_s(double s) {
        ++sleep_calls;
        if (!stalled && s > 0.0) {
            now += s;
        }
    }
};

struct MockTouch {
    int downs = 0;
    int moves = 0;
    int ups = 0;
    int clicks = 0;
    int releases = 0;
    int last_x = 0;
    int last_y = 0;

    bool down(int, int x, int y) {
        ++downs;
        last_x = x;
        last_y = y;
        return true;
    }
    bool move(int, int x, int y) {
        ++moves;
        last_x = x;
        last_y = y;
        return true;
    }
    bool up(int) {
        ++ups;
        return true;
    }
    bool click(int x, int y, int = 0) {
        ++clicks;
        last_x = x;
        last_y = y;
        return true;
    }
    void release_all() noexcept { ++releases; }
};

void test_text_math_json() {
    using namespace petit::common;
    expect_true(trim_ascii(" \t hello \r\n ") == "hello", "trim_ascii");
    expect_true(to_lower_ascii("Petit_A1Z") == "petit_a1z", "to_lower_ascii");
    expect_true(starts_with("abcdef", "abc") && ends_with("abcdef", "def"), "starts/ends_with");
    expect_true(contains_any("hello world", {"foo", "wor"}), "contains_any");
    expect_true(utf8_codepoint_count("你好A鱼") == 4u, "utf8_codepoint_count");

    expect_true(parse_int("  +42 ") == 42, "parse_int +42");
    expect_true(parse_int("-17") == -17, "parse_int -17");
    expect_true(!parse_int("12abc").has_value(), "parse_int rejects trailing garbage");
    expect_true(parse_double("3.25").has_value() && std::abs(*parse_double("3.25") - 3.25) < 1e-9, "parse_double");
    expect_true(!parse_double("nan").has_value(), "parse_double rejects nan");
    expect_true(parse_bool("TRUE") == true && parse_bool("off") == false, "parse_bool");

    expect_true(std::abs(normalize_deg_180(190.0) - (-170.0)) < 1e-9, "normalize_deg_180");
    expect_true(std::abs(angle_diff_deg(10.0, 350.0) - 20.0) < 1e-9, "angle_diff_deg wrap");

    struct R { int x, y, w, h; };
    struct B { double x1, y1, x2, y2; };
    expect_true(std::abs(rect_iou(R{0, 0, 10, 10}, R{5, 0, 10, 10}) - (50.0 / 150.0)) < 1e-9, "rect_iou");
    expect_true(std::abs(box_iou(B{0, 0, 10, 10}, B{0, 0, 10, 10}) - 1.0) < 1e-9, "box_iou");

    const auto parsed = petit::parse_json(R"({"n":"15","d":"1.5","b":"true","s":"ok"})");
    expect_true(parsed.ok(), "parse_json");
    expect_true(json_int(parsed.value, "n", 0) == 15, "json_int from string");
    expect_true(std::abs(json_double(parsed.value, "d", 0.0) - 1.5) < 1e-9, "json_double from string");
    expect_true(json_bool(parsed.value, "b", false), "json_bool from string");
    expect_true(json_string(parsed.value, "s") == "ok", "json_string");
}

void test_vision_l0() {
    using namespace petit::common;
    expect_true(std::abs(luma_rec601(0, 0, 255) - 76.245) < 0.01, "luma_rec601 red");
    expect_true(luma_rec601_u8(255, 255, 255) == 255u, "luma_rec601_u8 white");

    petit::Image white_splash(160, 90, petit::PixelFormat::BGR24, 245);
    const SplashFrameStats ws = sample_splash_frame_stats(white_splash.view(), 90);
    expect_true(ws.sampled_pixels > 0 && ws.white_ratio >= 0.99 && ws.black_ratio <= 0.01 &&
                    ws.center_std < 0.01 && ws.is_black_or_white(),
                "sample_splash_frame_stats white splash");
    petit::Image dark_splash(160, 90, petit::PixelFormat::BGR24, 10);
    const SplashFrameStats ds = sample_splash_frame_stats(dark_splash.view(), 60);
    expect_true(ds.sampled_pixels > 0 && ds.black_ratio >= 0.99 && ds.is_black_or_white(),
                "sample_splash_frame_stats dark splash");

    // 雪地高曝有纹理不误判为白屏（亮像素占比 ~80% 但中心纹理方差显著 >= 10）。
    petit::Image snowy_world(160, 90, petit::PixelFormat::BGR24, 245);
    for (int y = 24; y < 66; ++y) {
        std::uint8_t* row = snowy_world.row(y);
        for (int x = 44; x < 116; ++x) {
            if (((x / 8) + (y / 8)) % 3 == 0) {
                row[x * 3 + 0] = 75;
                row[x * 3 + 1] = 115;
                row[x * 3 + 2] = 95;
            }
        }
    }
    const SplashFrameStats snow = sample_splash_frame_stats(snowy_world.view(), 90);
    expect_true(snow.white_ratio >= 0.72 && snow.center_std >= 20.0 && !snow.is_black_or_white(),
                "textured bright snow frame is never misclassified as blank white splash");

    GrayBuffer img(9, 9, 0);
    img.row(4)[4] = 255;
    const GrayBuffer dil = dilate_rect(img.view(), 1, 1);
    int nz = 0;
    for (std::uint8_t v : dil.data) {
        if (v != 0) ++nz;
    }
    expect_true(nz == 9, "dilate_rect 3x3 single pixel -> 9 pixels");
    const GrayBuffer er = erode_rect(dil.view(), 1, 1);
    expect_true(er.row(4)[4] == 255 && er.row(3)[4] == 0, "erode_rect recovers center");

    GrayBuffer cc_img(6, 6, 0);
    cc_img.row(1)[1] = 255;
    cc_img.row(2)[2] = 255;
    const auto c4 = find_connected_components(cc_img.view(), Connectivity::Four);
    const auto c8 = find_connected_components(cc_img.view(), Connectivity::Eight);
    expect_true(c4.size() == 2u && c8.size() == 1u, "connected_components 4 vs 8");

    std::vector<std::uint8_t> src(8 * 8 * 3, 123u);
    std::vector<std::uint8_t> dst(2 * 2 * 3, 0u);
    expect_true(resize_area_u8(src.data(), 8, 8, 8 * 3, 3, dst.data(), 2, 2, 2 * 3), "resize_area_u8");
    for (std::uint8_t v : dst) {
        expect_true(v == 123u, "resize_area_u8 constant preservation");
    }
}

void ref_bgr_to_hsv_pixel_double(std::uint8_t b, std::uint8_t g, std::uint8_t r,
                                 std::uint8_t& out_h, std::uint8_t& out_s, std::uint8_t& out_v) {
    const int max_v = std::max({static_cast<int>(b), static_cast<int>(g), static_cast<int>(r)});
    const int min_v = std::min({static_cast<int>(b), static_cast<int>(g), static_cast<int>(r)});
    const int diff = max_v - min_v;
    out_v = static_cast<std::uint8_t>(max_v);
    if (max_v == 0 || diff == 0) {
        out_s = 0u;
        out_h = 0u;
        return;
    }
    const double s_d = 255.0 * static_cast<double>(diff) / static_cast<double>(max_v);
    out_s = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(s_d)), 0, 255));
    double h = 0.0;
    if (max_v == r) {
        h = 60.0 * static_cast<double>(static_cast<int>(g) - static_cast<int>(b)) / static_cast<double>(diff);
    } else if (max_v == g) {
        h = 120.0 + 60.0 * static_cast<double>(static_cast<int>(b) - static_cast<int>(r)) / static_cast<double>(diff);
    } else {
        h = 240.0 + 60.0 * static_cast<double>(static_cast<int>(r) - static_cast<int>(g)) / static_cast<double>(diff);
    }
    if (h < 0.0) h += 360.0;
    int h8 = static_cast<int>(std::lround(h * 0.5));
    if (h8 >= 180) h8 -= 180;
    out_h = static_cast<std::uint8_t>(std::clamp(h8, 0, 179));
}

void test_image_hsv_lut_to_bgr24_and_pool() {
    // 1. 全 256^3 色域（16,777,216 像素）穷举验证定点 LUT HSV 与 double 参考实现误差严格 <= 1。
    int max_dh = 0;
    int max_ds = 0;
    int max_dv = 0;
    std::uint64_t diff_pixels = 0u;
    for (int r = 0; r < 256; ++r) {
        for (int g = 0; g < 256; ++g) {
            for (int b = 0; b < 256; ++b) {
                std::uint8_t fh = 0, fs = 0, fv = 0;
                std::uint8_t rh = 0, rs = 0, rv = 0;
                petit::bgr_to_hsv_pixel(static_cast<std::uint8_t>(b),
                                        static_cast<std::uint8_t>(g),
                                        static_cast<std::uint8_t>(r),
                                        fh, fs, fv);
                ref_bgr_to_hsv_pixel_double(static_cast<std::uint8_t>(b),
                                            static_cast<std::uint8_t>(g),
                                            static_cast<std::uint8_t>(r),
                                            rh, rs, rv);
                const int raw_dh = std::abs(static_cast<int>(fh) - static_cast<int>(rh));
                const int dh = std::min(raw_dh, 180 - raw_dh);
                const int ds = std::abs(static_cast<int>(fs) - static_cast<int>(rs));
                const int dv = std::abs(static_cast<int>(fv) - static_cast<int>(rv));
                if (dh > max_dh) max_dh = dh;
                if (ds > max_ds) max_ds = ds;
                if (dv > max_dv) max_dv = dv;
                if (dh != 0 || ds != 0 || dv != 0) ++diff_pixels;
            }
        }
    }
    std::cout << "  [HSV 256^3 exhaustive] max_dh=" << max_dh << " max_ds=" << max_ds
              << " max_dv=" << max_dv << " diff_pixels=" << diff_pixels << "/16777216\n";
    expect_true(max_dh == 0 && max_ds == 0 && max_dv == 0 && diff_pixels == 0u,
                "bgr_to_hsv_pixel fixed-point LUT bit-exact across all 16,777,216 BGR values");

    // 2. bgr_to_hsv 整图 BGR24 与 BGRA32（含非紧凑 subview）逐像素一致。
    petit::Image bgr(32, 16, petit::PixelFormat::BGR24);
    petit::Image bgra(32, 16, petit::PixelFormat::BGRA32);
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 32; ++x) {
            const auto bv = static_cast<std::uint8_t>((x * 7 + y * 13) & 255);
            const auto gv = static_cast<std::uint8_t>((x * 11 + y * 5) & 255);
            const auto rv = static_cast<std::uint8_t>((x * 3 + y * 17) & 255);
            bgr.set_bgr(x, y, bv, gv, rv);
            bgra.set_bgra(x, y, bv, gv, rv, 200u);
        }
    }
    const petit::Image hsv3 = petit::bgr_to_hsv(bgr.subview({4, 2, 20, 10}));
    const petit::Image hsv4 = petit::bgr_to_hsv(bgra.subview({4, 2, 20, 10}));
    expect_true(hsv3.width() == 20 && hsv3.height() == 10 && hsv3.channels() == 3, "hsv3 shape");
    expect_true(hsv3.byte_size() == hsv4.byte_size() &&
                    std::equal(hsv3.data(), hsv3.data() + hsv3.byte_size(), hsv4.data()),
                "bgr_to_hsv BGR24 vs BGRA32 subview exact match");

    // 3. to_bgr24(Image&&) 3 通道零拷贝移动 + Bgr24View 零拷贝借用/按需转换守卫。
    {
        petit::Image tmp(16, 12, petit::PixelFormat::BGR24, 42u);
        const std::uint8_t* orig_ptr = tmp.data();
        petit::Image moved = petit::to_bgr24(std::move(tmp));
        expect_true(moved.data() == orig_ptr && moved.channels() == 3,
                    "to_bgr24(Image&&) moves 3-channel Image without reallocation");
    }
    {
        const petit::Bgr24View borrowed_full(bgr.view(), /*require_contiguous=*/true);
        expect_true(borrowed_full.is_borrowed() && borrowed_full.view().data() == bgr.data(),
                    "Bgr24View borrows contiguous BGR24 zero-copy");

        const petit::ImageView sub = bgr.subview({2, 2, 10, 8});
        const petit::Bgr24View borrowed_sub(sub, /*require_contiguous=*/false);
        expect_true(borrowed_sub.is_borrowed() && borrowed_sub.view().data() == sub.data(),
                    "Bgr24View borrows strided BGR24 subview when contiguous not required");

        const petit::Bgr24View owned_sub(sub, /*require_contiguous=*/true);
        expect_true(!owned_sub.is_borrowed() && owned_sub.view().stride() == 10 * 3,
                    "Bgr24View materializes contiguous copy when required");

        petit::Bgr24View from_bgra(bgra.view(), /*require_contiguous=*/true);
        expect_true(!from_bgra.is_borrowed() && from_bgra.view().channels() == 3,
                    "Bgr24View converts BGRA32 into owned BGR24");
        const std::uint8_t* owned_ptr = from_bgra.view().data();
        petit::Bgr24View moved_guard(std::move(from_bgra));
        expect_true(moved_guard.view().data() == owned_ptr &&
                        moved_guard.view().ptr(3, 5)[2] == bgr.ptr(3, 5)[2],
                    "Bgr24View move keeps valid view without dangling");
    }

    // 4. FrameBufferPool：单帧复用、多帧独立值语义、池先销毁零 UAF 与多线程并发安全。
    {
        petit::FrameBufferPool pool(2);
        const std::uint8_t* first_addr = nullptr;
        {
            petit::Image f1 = petit::Image::from_view_pooled(pool, bgr.view());
            first_addr = f1.data();
            expect_true(pool.cached_count() == 0u, "pool empty while first frame alive");
            expect_true(std::equal(f1.data(), f1.data() + f1.byte_size(), bgr.data()),
                        "pooled frame pixel exact match");
        }
        expect_true(pool.cached_count() == 1u, "released frame returned to pool");

        petit::Image f2 = petit::Image::from_view_pooled(pool, bgr.view());
        expect_true(f2.data() == first_addr, "subsequent capture reuses pooled buffer address");
        expect_true(pool.cached_count() == 0u, "pool slot checked out");

        // 多帧同时存活：各自独立内存，改写 f3 绝不污染 f2；clone 同样独立。
        petit::Image f3 = petit::Image::from_view_pooled(pool, bgr.view());
        expect_true(f3.data() != f2.data(), "concurrent live pooled frames own distinct buffers");
        f3.set_bgr(0, 0, 1u, 2u, 3u);
        expect_true(f2.ptr(0, 0)[0] == bgr.ptr(0, 0)[0], "mutating f3 never mutates f2");

        petit::Image f2_copy = f2.clone();
        expect_true(f2_copy.data() != f2.data(), "clone of pooled image allocates independent buffer");
        f2_copy.set_bgr(0, 0, 9u, 8u, 7u);
        expect_true(f2.ptr(0, 0)[0] == bgr.ptr(0, 0)[0], "mutating clone never mutates pooled original");
    }
    {
        // FrameBufferPool 先于 Image 析构时，已返回 Image 依然完全有效且析构安全。
        petit::Image surviving;
        {
            auto temp_pool = std::make_unique<petit::FrameBufferPool>(2);
            surviving = petit::Image::from_view_pooled(*temp_pool, bgr.view());
        }
        expect_true(!surviving.empty() &&
                        std::equal(surviving.data(), surviving.data() + surviving.byte_size(), bgr.data()),
                    "pooled image outlives FrameBufferPool safely");
    }
    {
        // 多线程并发借还压测。
        petit::FrameBufferPool shared_pool(4);
        constexpr int kThreads = 6;
        std::array<bool, kThreads> ok{};
        std::vector<std::thread> workers;
        for (int t = 0; t < kThreads; ++t) {
            workers.emplace_back([&, t]() {
                bool good = true;
                for (int i = 0; i < 64; ++i) {
                    petit::Image img = petit::Image::from_view_pooled(shared_pool, bgr.view());
                    const auto tag = static_cast<std::uint8_t>((t * 31 + i) & 255);
                    img.set_bgr(0, 0, tag, tag, tag);
                    if (img.ptr(0, 0)[0] != tag || img.ptr(5, 5)[2] != bgr.ptr(5, 5)[2]) {
                        good = false;
                        break;
                    }
                }
                ok[static_cast<std::size_t>(t)] = good;
            });
        }
        for (auto& th : workers) {
            th.join();
        }
        for (int t = 0; t < kThreads; ++t) {
            expect_true(ok[static_cast<std::size_t>(t)], "concurrent FrameBufferPool borrow/recycle intact");
        }
        expect_true(shared_pool.cached_count() <= 4u, "pool honors max_slots bound");
    }
}

void test_runtime_and_input_l0() {
    using namespace petit::common;
    MockClock clk;
    clk.now = 1000.0;
    expect_true(sleep_interruptible(&clk, 0.35, []() { return false; }, 0.05), "sleep_interruptible normal");
    expect_true(clk.sleep_calls <= 10, "sleep_interruptible bounded steps");

    MockClock stalled_clk;
    stalled_clk.stalled = true;
    expect_true(sleep_interruptible(&stalled_clk, 1.0, []() { return false; }, 0.05), "sleep_interruptible stalled guard");
    expect_true(stalled_clk.sleep_calls == 3, "stalled clock exits after 3 steps");

    ThrottleTimer throttle(2.0);
    expect_true(throttle.try_acquire(10.0), "throttle first acquire");
    expect_true(!throttle.try_acquire(11.5), "throttle blocks inside interval");
    expect_true(throttle.try_acquire(12.0), "throttle allows at interval");

    MockTouch touch;
    MockClock swipe_clk;
    expect_true(kAndroidKeyBack == 4, "kAndroidKeyBack == 4");
    const auto swipe_pts = interpolate_swipe_points(10, 20, 110, 20, 10);
    expect_true(swipe_pts.size() == 10u && swipe_pts.back().x == 110 && swipe_pts.back().y == 20,
                "interpolate_swipe_points");

    struct Pt { int x; int y; };
    expect_true(click_hit_or(&touch, std::optional<Pt>{Pt{77, 88}}, Pt{1, 2}), "click_hit_or hit");
    expect_true(touch.last_x == 77 && touch.last_y == 88, "click_hit_or target");

    expect_true(hold_click_action(&touch, &swipe_clk, 50, 60, 0.2, []() { return false; }), "hold_click_action");
    expect_true(touch.downs == 1 && touch.ups == 1, "hold_click_action down+up");

    std::vector<std::string> emitted;
    ProtocolEmitter emitter([&](std::string_view line) { emitted.emplace_back(line); });
    emitter.emit_metric(R"({"k":1})");
    emitter.emit_shot(R"({"event":"e"})");
    emitter.emit_gallery("g");
    emitter.emit_config_ack(R"({"ok":true})");
    emitter.emit_task_result(R"({"ok":true})");
    emitter.emit_risk("payment", "blocked\nline2");
    expect_true(emitted.size() == 6u, "ProtocolEmitter emitted 6 lines");
    for (const auto& line : emitted) {
        expect_true(is_protocol_line(line), "is_protocol_line recognizes all 6 prefixes");
        expect_true(!is_level_log_line(line), "machine protocol lines are not level log lines");
        expect_true(line.find('\n') == std::string::npos, "ProtocolEmitter strips newlines");
    }

    // 验证 L0 ScopedLogContext 零堆分配嵌套压栈与纯 petit_common 链接零向上依赖。
    expect_true(current_log_context_depth() == 0u && current_log_context().round_index == -1,
                "default LogContext is empty");
    {
        const ScopedLogContext ctx("exec-l0", "TaskL0", "inst-l0", 2);
        expect_true(ctx.active() && current_log_context_depth() == 1u, "ScopedLogContext push");
        const ScopedLogStage st("stage_a");
        const ScopedLogRound rd(4);
        const auto& snap = current_log_context();
        expect_true(snap.execution_id == "exec-l0" && snap.task_name == "TaskL0" &&
                        snap.op_stage == "stage_a" && snap.round_index == 4,
                    "ScopedLogStage/Round inherit outer fields");
    }
    expect_true(current_log_context_depth() == 0u, "ScopedLogContext restored on exit");
}

void test_runtime_env_l0() {
    using namespace petit::common;

    auto set_os_env = [](const char* k, const char* v) {
#if defined(_WIN32)
        (void)_putenv_s(k, v ? v : "");
#else
        if (v != nullptr) (void)setenv(k, v, 1);
        else (void)unsetenv(k);
#endif
    };

    struct EnvCleanup {
        void (*fn)(const char*, const char*);
        ~EnvCleanup() {
            clear_managed_runtime_env();
            fn("PETIT_L0_ENV_TEST", nullptr);
            fn("PETIT_L0_ONLY_MANAGED", nullptr);
        }
    } cleanup{+[](const char* k, const char* v) {
#if defined(_WIN32)
        (void)_putenv_s(k, v ? v : "");
#else
        if (v != nullptr) (void)setenv(k, v, 1);
        else (void)unsetenv(k);
#endif
    }};

    clear_managed_runtime_env();
    expect_true(is_managed_runtime_env_key("PETIT_RUN_ID") && is_managed_runtime_env_key("PI_RESOURCE"),
                "managed env key prefixes recognized");
    expect_true(!is_managed_runtime_env_key("LOCALAPPDATA") && !is_managed_runtime_env_key("PATH"),
                "non-managed OS env keys rejected");

    // 1. 未启用托管快照时透明回退读取 OS 环境变量（兼容直接 setenv/_putenv_s 的离线单测）。
    set_os_env("PETIT_L0_ENV_TEST", "os_value_1");
    set_os_env("PETIT_L0_ONLY_MANAGED", nullptr);
    expect_true(get_runtime_env("PETIT_L0_ENV_TEST") == std::optional<std::string>("os_value_1"),
                "fallback to OS getenv when no managed override");
    expect_true(!get_runtime_env("PETIT_L0_ONLY_MANAGED").has_value(),
                "unset key returns nullopt");

    // 2. 启用托管快照：覆盖 PETIT_*/PI_* 读值且绝不调用 OS setenv 修改进程全局 environ。
    set_managed_runtime_env({
        {"PETIT_L0_ENV_TEST", "managed_v2"},
        {"PETIT_L0_ONLY_MANAGED", "only_v2"},
        {"UNMANAGED_EXTERNAL", "should_ignore"},
    });
    expect_true(has_managed_runtime_env(), "managed runtime env active");
    expect_true(get_runtime_env("PETIT_L0_ENV_TEST") == std::optional<std::string>("managed_v2"),
                "managed override shadows OS env");
    expect_true(get_runtime_env("PETIT_L0_ONLY_MANAGED") == std::optional<std::string>("only_v2"),
                "managed-only key readable via get_runtime_env");
    expect_true(!get_runtime_env("UNMANAGED_EXTERNAL").has_value(),
                "non-PETIT/PI key ignored by set_managed_runtime_env");
    const char* raw_os_1 = std::getenv("PETIT_L0_ENV_TEST");
    const char* raw_os_2 = std::getenv("PETIT_L0_ONLY_MANAGED");
    expect_true(raw_os_1 != nullptr && std::string(raw_os_1) == "os_value_1",
                "set_managed_runtime_env does not mutate existing OS env var");
    expect_true(raw_os_2 == nullptr || raw_os_2[0] == '\0',
                "set_managed_runtime_env does not inject new OS env var");

    // 3. 下一轮托管快照移除旧键：生成 tombstone 返回 std::nullopt，既不残留旧托管值也不穿透回旧 OS 值。
    set_managed_runtime_env({{"PETIT_L0_ONLY_MANAGED", "only_v3"}});
    expect_true(!get_runtime_env("PETIT_L0_ENV_TEST").has_value(),
                "removed managed key becomes tombstone nullopt (no OS fallback leak)");
    expect_true(get_runtime_env_or("PETIT_L0_ENV_TEST", "fb") == "fb",
                "get_runtime_env_or returns fallback on tombstone");
    expect_true(get_runtime_env("PETIT_L0_ONLY_MANAGED") == std::optional<std::string>("only_v3"),
                "retained managed key updated cleanly");

    // 4. unset_managed_runtime_env 与 clear_managed_runtime_env 恢复 OS 回退。
    unset_managed_runtime_env("PETIT_L0_ONLY_MANAGED");
    expect_true(!get_runtime_env("PETIT_L0_ONLY_MANAGED").has_value(),
                "unset_managed_runtime_env marks key nullopt");
    clear_managed_runtime_env();
    expect_true(!has_managed_runtime_env(), "clear_managed_runtime_env clears active state");
    expect_true(get_runtime_env("PETIT_L0_ENV_TEST") == std::optional<std::string>("os_value_1"),
                "clear_managed_runtime_env restores OS getenv fallback");

    // 5. 多线程并发读写压测（无 OS setenv 竞态）。
    std::atomic<bool> stop{false};
    std::atomic<bool> race_err{false};
    std::vector<std::thread> readers;
    for (int i = 0; i < 4; ++i) {
        readers.emplace_back([&]() {
            while (!stop.load(std::memory_order_relaxed)) {
                const auto v = get_runtime_env("PETIT_L0_ENV_TEST");
                if (v.has_value() && *v != "os_value_1" && *v != "w_a" && *v != "w_b") {
                    race_err.store(true, std::memory_order_relaxed);
                }
            }
        });
    }
    for (int iter = 0; iter < 500; ++iter) {
        set_managed_runtime_env({{"PETIT_L0_ENV_TEST", (iter % 2 == 0) ? "w_a" : "w_b"}});
    }
    stop.store(true, std::memory_order_relaxed);
    for (auto& t : readers) t.join();
    expect_true(!race_err.load(), "concurrent get_runtime_env / set_managed_runtime_env thread-safe");
}

} // namespace

int main() {
    test_text_math_json();
    test_vision_l0();
    test_image_hsv_lut_to_bgr24_and_pool();
    test_runtime_and_input_l0();
    test_runtime_env_l0();
    if (g_failures > 0) {
        std::cerr << "[SUMMARY] test_m1_common_l0 FAILED (" << g_failures << " failures)\n";
        return 1;
    }
    std::cout << "[SUMMARY] test_m1_common_l0 PASSED\n";
    return 0;
}
