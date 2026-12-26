#include "test_framework.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "petit/image.hpp"
#include "petit/maa_agent_adapters.hpp"
#include "petit/maa_api_dispatch.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/perception/onnx/ops.hpp"

namespace {

class ScopedEnvGuard {
public:
    ScopedEnvGuard(const char* key, std::optional<std::string> next_val) : key_(key) {
        if (const char* old = std::getenv(key); old != nullptr) {
            prev_ = std::string(old);
        }
        apply(next_val);
    }
    ~ScopedEnvGuard() { apply(prev_); }

private:
    void apply(const std::optional<std::string>& val) {
#ifdef _WIN32
        _putenv_s(key_.c_str(), val.has_value() ? val->c_str() : "");
#else
        if (val.has_value()) {
            setenv(key_.c_str(), val->c_str(), 1);
        } else {
            unsetenv(key_.c_str());
        }
#endif
    }

    std::string key_;
    std::optional<std::string> prev_;
};

struct MockMaaOcrState {
    int reco_calls = 0;
    bool fail_direct = false;
    bool fail_fallback = false;
    std::string response_json;
    std::string last_direct_param;
    std::string last_fallback_override;
};

MockMaaOcrState g_mock_ocr;

MaaImageBuffer* MAA_CALL mock_img_create(void) { return reinterpret_cast<MaaImageBuffer*>(0x11); }
void MAA_CALL mock_img_destroy(MaaImageBuffer*) {}
MaaBool MAA_CALL mock_img_set_raw(MaaImageBuffer*, void*, int32_t, int32_t, int32_t) { return 1; }
MaaStringBuffer* MAA_CALL mock_str_create(void) { return reinterpret_cast<MaaStringBuffer*>(0x22); }
void MAA_CALL mock_str_destroy(MaaStringBuffer*) {}
MaaBool MAA_CALL mock_str_empty(const MaaStringBuffer*) { return g_mock_ocr.response_json.empty() ? 1 : 0; }
const char* MAA_CALL mock_str_get(const MaaStringBuffer*) { return g_mock_ocr.response_json.c_str(); }
MaaSize MAA_CALL mock_str_size(const MaaStringBuffer*) { return g_mock_ocr.response_json.size(); }
MaaRecoId MAA_CALL mock_run_direct(MaaContext*, const char*, const char* param, const MaaImageBuffer*) {
    ++g_mock_ocr.reco_calls;
    g_mock_ocr.last_direct_param = param ? param : "";
    return g_mock_ocr.fail_direct ? MaaInvalidId : 101;
}
MaaRecoId MAA_CALL mock_run_reco(MaaContext*, const char*, const char* override_json, const MaaImageBuffer*) {
    ++g_mock_ocr.reco_calls;
    g_mock_ocr.last_fallback_override = override_json ? override_json : "";
    return g_mock_ocr.fail_fallback ? MaaInvalidId : 102;
}
MaaBool MAA_CALL mock_get_detail(const MaaTasker*, MaaRecoId, MaaStringBuffer*, MaaStringBuffer*, MaaBool*,
                                 MaaRect*, MaaStringBuffer*, MaaImageBuffer*, MaaImageListBuffer*) {
    return 1;
}

petit::MaaApiTable make_mock_ocr_api() {
    petit::MaaApiTable api{};
    api.ImageBufferCreate = mock_img_create;
    api.ImageBufferDestroy = mock_img_destroy;
    api.ImageBufferSetRawData = mock_img_set_raw;
    api.StringBufferCreate = mock_str_create;
    api.StringBufferDestroy = mock_str_destroy;
    api.StringBufferIsEmpty = mock_str_empty;
    api.StringBufferGet = mock_str_get;
    api.StringBufferSize = mock_str_size;
    api.ContextRunRecognitionDirect = mock_run_direct;
    api.ContextRunRecognition = mock_run_reco;
    api.TaskerGetRecognitionDetail = mock_get_detail;
    return api;
}

double read_fake_clock(void* ctx) noexcept {
    return *static_cast<const double*>(ctx);
}

petit::Image make_textured_bgr(int w, int h, std::uint8_t base_v) {
    petit::Image img(w, h, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < w; ++x) {
            const int v = static_cast<int>(base_v) + ((x * 3 + y * 5) & 15);
            const std::uint8_t clamped = static_cast<std::uint8_t>(std::min(255, v));
            row[x * 3 + 0] = clamped;
            row[x * 3 + 1] = clamped;
            row[x * 3 + 2] = clamped;
        }
    }
    return img;
}

void draw_solid_patch(petit::Image& img, const petit::Rect& r, std::uint8_t b, std::uint8_t g, std::uint8_t r_ch) {
    const petit::Rect c = r.clamped(img.width(), img.height());
    for (int y = c.y; y < c.bottom(); ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = c.x; x < c.right(); ++x) {
            row[x * 3 + 0] = b;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = r_ch;
        }
    }
}

} // namespace

PETIT_TEST(OcrRoiFingerprintCacheThresholdLruTtlAndLatency) {
    using namespace petit;
    using namespace petit::perception;

    const Rect roi{120, 80, 320, 96};
    Image f1 = make_textured_bgr(1280, 720, 60);
    Image f1_tiny_noise = make_textured_bgr(1280, 720, 61); // 全局 +1 灰阶（MAD = 1.0 <= 1.2）
    Image f2_global_shift = make_textured_bgr(1280, 720, 65); // 全局 +5 灰阶（MAD = 5.0 > 1.2）
    Image f3_local_glyph = make_textured_bgr(1280, 720, 60);
    // 仅改动 ROI 内单个 8x8 格子大小的文字/数字块（单格差 ~180，全局 MAD 仅 ~2.8 且 max_cell_diff 远超 12.0）。
    draw_solid_patch(f3_local_glyph, Rect{120, 80, 40, 12}, 240, 240, 240);

    const auto fp1 = compute_ocr_roi_fingerprint(f1.view(), roi);
    const auto fp_noise = compute_ocr_roi_fingerprint(f1_tiny_noise.view(), roi);
    const auto fp_shift = compute_ocr_roi_fingerprint(f2_global_shift.view(), roi);
    const auto fp_glyph = compute_ocr_roi_fingerprint(f3_local_glyph.view(), roi);
    EXPECT_TRUE(fp1.valid && fp_noise.valid && fp_shift.valid && fp_glyph.valid);

    const auto diff_noise = compare_ocr_roi_fingerprints(fp1, fp_noise);
    EXPECT_TRUE(diff_noise.mad <= 1.2 && diff_noise.max_cell_diff <= 2.0);
    const auto diff_shift = compare_ocr_roi_fingerprints(fp1, fp_shift);
    EXPECT_TRUE(diff_shift.mad > 1.2);
    const auto diff_glyph = compare_ocr_roi_fingerprints(fp1, fp_glyph);
    EXPECT_TRUE(diff_glyph.max_cell_diff > 12.0);

    // 1. 正常命中、微噪点命中、局部文字/全局变化穿透、TTL 过期失效与时钟回拨失效。
    OcrRoiCacheConfig cfg{};
    cfg.max_slots = 4u;
    cfg.ttl_s = 2.5;
    cfg.max_mad = 1.2;
    cfg.max_cell_diff = 12.0;
    OcrRoiFingerprintCache cache(cfg);

    const std::vector<OcrHit> hits_v1 = {OcrHit{"确定", Rect{200, 110, 60, 24}, 0.98}};
    cache.store(roi, 1280, 720, fp1, hits_v1, 10.0);

    std::vector<OcrHit> got;
    EXPECT_TRUE(cache.lookup(roi, 1280, 720, fp1, 10.5, got));
    EXPECT_EQ(got.size(), std::size_t{1});
    EXPECT_EQ(got[0].text, std::string("确定"));

    EXPECT_TRUE(cache.lookup(roi, 1280, 720, fp_noise, 11.0, got));
    EXPECT_FALSE(cache.lookup(roi, 1280, 720, fp_shift, 11.2, got));
    EXPECT_FALSE(cache.lookup(roi, 1280, 720, fp_glyph, 11.3, got));
    // 坐标平移哪怕像素相同也绝不能命中（防返回错误整帧 box）。
    EXPECT_FALSE(cache.lookup(Rect{140, 80, 320, 96}, 1280, 720, fp1, 11.4, got));
    // 超出 2.5s TTL 自动失效并穿透。
    EXPECT_FALSE(cache.lookup(roi, 1280, 720, fp1, 12.6, got));
    EXPECT_EQ(cache.stats().ttl_expirations, std::uint64_t{1});

    // 2. 有界 LRU 淘汰验证（容量 4 槽：写 0/1/2/3 -> 刷新 0 热度 -> 写 4 应淘汰最冷的 1、保留 0）。
    cache.clear();
    const Rect r0{0, 0, 64, 32};
    const Rect r1{64, 0, 64, 32};
    const Rect r2{128, 0, 64, 32};
    const Rect r3{192, 0, 64, 32};
    const Rect r4{256, 0, 64, 32};
    const auto fp_small = compute_ocr_roi_fingerprint(f1.view(), r0);
    cache.store(r0, 1280, 720, fp_small, {OcrHit{"r0", r0, 0.9}}, 20.0);
    cache.store(r1, 1280, 720, fp_small, {OcrHit{"r1", r1, 0.9}}, 20.0);
    cache.store(r2, 1280, 720, fp_small, {OcrHit{"r2", r2, 0.9}}, 20.0);
    cache.store(r3, 1280, 720, fp_small, {OcrHit{"r3", r3, 0.9}}, 20.0);
    EXPECT_TRUE(cache.lookup(r0, 1280, 720, fp_small, 20.1, got)); // 刷新 r0 热度
    cache.store(r4, 1280, 720, fp_small, {OcrHit{"r4", r4, 0.9}}, 20.2);
    EXPECT_EQ(cache.active_slot_count(), std::size_t{4});
    EXPECT_EQ(cache.stats().evictions, std::uint64_t{1});
    EXPECT_TRUE(cache.lookup(r0, 1280, 720, fp_small, 20.3, got));
    EXPECT_FALSE(cache.lookup(r1, 1280, 720, fp_small, 20.3, got)); // r1 被淘汰
    EXPECT_TRUE(cache.lookup(r4, 1280, 720, fp_small, 20.3, got));

    // 3. 回归防漏判：全屏 1280x720 角落出现 12x16 细笔画单字/角标，绝不能掉进采样缝隙而误命中缓存！
    OcrRoiFingerprintCache full_cache{};
    const Rect full_roi{0, 0, 1280, 720};
    const auto fp_full = compute_ocr_roi_fingerprint(f1.view(), full_roi);
    full_cache.store(full_roi, 1280, 720, fp_full, hits_v1, 100.0);
    Image f1_tiny_badge = make_textured_bgr(1280, 720, 60);
    // 在全屏任意格中间画一个 12x16、笔画仅 4px 的亮字（测试步长 <=4px + 极差守卫捕获细微局部文字变化）。
    draw_solid_patch(f1_tiny_badge, Rect{503, 307, 12, 4}, 240, 240, 240);
    draw_solid_patch(f1_tiny_badge, Rect{503, 307, 4, 16}, 240, 240, 240);
    const auto fp_full_badge = compute_ocr_roi_fingerprint(f1_tiny_badge.view(), full_roi);
    EXPECT_FALSE(full_cache.lookup(full_roi, 1280, 720, fp_full_badge, 100.2, got));

    // 4. 速度微基准：全屏 1280x720 ROI 16x16 密集指纹 + 32 槽查表，应远快于 337ms PP-OCRv6（目标 < 0.25ms）。
    constexpr int kIters = 1000;
    const auto t0 = std::chrono::steady_clock::now();
    int hit_cnt = 0;
    for (int i = 0; i < kIters; ++i) {
        const auto cur_fp = compute_ocr_roi_fingerprint(f1.view(), full_roi);
        if (full_cache.lookup(full_roi, 1280, 720, cur_fp, 100.5, got)) {
            ++hit_cnt;
        }
    }
    const double avg_us =
        std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / kIters;
    EXPECT_EQ(hit_cnt, kIters);
    std::cout << "  [bench] full 1280x720 ROI 16x16 dense fingerprint + 32-slot LRU hit avg = " << avg_us << " us\n";
    // 密集步长 <=4px 全屏仅 ~57k 采样点，实测 ~40-120 us，远快于 PP-OCRv6（337,000 us）。
    EXPECT_TRUE(avg_us < 500.0);
}

PETIT_TEST(MaaOcrProviderL1FrameAndL2CrossFrameShortCircuit) {
    using namespace petit;
    using namespace petit::perception;
    using namespace petit::perception::onnx;

    ScopedEnvGuard env_on("PETIT_OCR_CACHE", std::nullopt);
    g_mock_ocr = MockMaaOcrState{};
    const auto api = make_mock_ocr_api();

    double fake_now = 10.0;
    petit::agent_rt::MaaOcrProvider ocr(
        api, reinterpret_cast<MaaContext*>(0x1), reinterpret_cast<MaaTasker*>(0x2));
    ocr.set_clock_for_test(&read_fake_clock, &fake_now);

    Image f1 = make_textured_bgr(640, 360, 50);
    Image f2_same = make_textured_bgr(640, 360, 50); // 新帧对象、不同内存地址、画面未变
    Image f3_changed = make_textured_bgr(640, 360, 50);
    draw_solid_patch(f3_changed, Rect{100, 60, 120, 40}, 240, 240, 240);
    const Rect roi{100, 60, 240, 80};

    g_mock_ocr.response_json = R"({"filtered":[{"text":"网络重连","score":0.97,"box":[12,8,80,22]}]})";

    // 1. L1 同帧缓存接通：绑定 ScopedFramePerception 后，同帧多次直接调 ocr.recognize 仅调用后端 1 次。
    FramePerception fp;
    fp.reset_for_frame(f1.view(), 1u);
    {
        ScopedFramePerception scope(fp);
        const auto h1 = ocr.recognize(f1.view(), roi);
        const auto h2 = ocr.recognize(f1.view(), roi);
        const auto h3 = fp.get_ocr_roi(ocr, roi);
        EXPECT_EQ(g_mock_ocr.reco_calls, 1);
        EXPECT_EQ(h1.size(), std::size_t{1});
        EXPECT_EQ(h1[0].text, std::string("网络重连"));
        EXPECT_EQ(h2.size(), std::size_t{1});
        EXPECT_TRUE(h3.ok() && h3.value.size() == 1u);
        EXPECT_EQ(fp.stats().ocr_cache_misses, std::uint64_t{1});
        EXPECT_EQ(fp.stats().ocr_cache_hits, std::uint64_t{2});
        EXPECT_EQ(fp.active_ocr_count(), std::size_t{1});
    }

    // 2. 通过 fp.get_ocr_roi 首次触发的新 ROI：验证防重入不双计数、不重复建槽。
    const Rect roi_b{360, 60, 200, 80};
    {
        ScopedFramePerception scope(fp);
        const auto rb1 = fp.get_ocr_roi(ocr, roi_b);
        const auto rb2 = ocr.recognize(f1.view(), roi_b);
        EXPECT_TRUE(rb1.ok() && rb1.value.size() == 1u);
        EXPECT_EQ(rb2.size(), std::size_t{1});
        EXPECT_EQ(g_mock_ocr.reco_calls, 2);
        EXPECT_EQ(fp.stats().ocr_cache_misses, std::uint64_t{2});
        EXPECT_EQ(fp.stats().ocr_cache_hits, std::uint64_t{3});
        EXPECT_EQ(fp.active_ocr_count(), std::size_t{2});
    }

    // 3. L2 跨帧 ROI 指纹短路：切到新帧 f2_same（L1 已换帧失效），但画面实质未变且在 2.5s TTL 内，
    //    必须由 L2 直接短路返回缓存结果，后端 PP-OCRv6 调用数保持 2！
    fake_now = 11.2;
    fp.reset_for_frame(f2_same.view(), 2u);
    {
        ScopedFramePerception scope(fp);
        const auto h_cross = ocr.recognize(f2_same.view(), roi);
        EXPECT_EQ(g_mock_ocr.reco_calls, 2);
        EXPECT_EQ(h_cross.size(), std::size_t{1});
        EXPECT_EQ(h_cross[0].text, std::string("网络重连"));
        EXPECT_EQ(ocr.cross_frame_cache_stats().hits, std::uint64_t{1});
        // 同帧再次查询由 L1 命中，不再触发 L2 查表。
        const auto h_cross_again = ocr.recognize(f2_same.view(), roi);
        EXPECT_EQ(h_cross_again.size(), std::size_t{1});
        EXPECT_EQ(ocr.cross_frame_cache_stats().hits, std::uint64_t{1});
    }

    // 4. ROI 内容变化（弹窗/文字变化）-> 立即穿透重跑并刷新缓存。
    fake_now = 11.5;
    g_mock_ocr.response_json = R"({"filtered":[{"text":"确认退出","score":0.99,"box":[14,10,90,24]}]})";
    const auto h_changed = ocr.recognize(f3_changed.view(), roi);
    EXPECT_EQ(g_mock_ocr.reco_calls, 3);
    EXPECT_EQ(h_changed.size(), std::size_t{1});
    EXPECT_EQ(h_changed[0].text, std::string("确认退出"));

    // 5. 超过 2.5s TTL -> 强制穿透重跑。
    fake_now = 14.5;
    g_mock_ocr.response_json = R"({"filtered":[]})"; // 合法空识别结果（无弹窗）也必须可缓存
    const auto h_empty = ocr.recognize(f3_changed.view(), roi);
    EXPECT_EQ(g_mock_ocr.reco_calls, 4);
    EXPECT_TRUE(h_empty.empty());
    // 合法空结果写入缓存后，0.5s 后静态无弹窗帧命中短路，0 次后端调用。
    fake_now = 15.0;
    const auto h_empty_cached = ocr.recognize(f3_changed.view(), roi);
    EXPECT_EQ(g_mock_ocr.reco_calls, 4);
    EXPECT_TRUE(h_empty_cached.empty());

    // 6. OCR 调用失败（MaaInvalidId）绝不写入缓存：紧随其后重试必须穿透调用后端。
    const Rect roi_fail{40, 200, 160, 60};
    g_mock_ocr.fail_direct = true;
    g_mock_ocr.fail_fallback = true;
    const auto h_fail = ocr.recognize(f3_changed.view(), roi_fail);
    EXPECT_TRUE(h_fail.empty());
    EXPECT_EQ(g_mock_ocr.reco_calls, 6); // direct + fallback

    g_mock_ocr.fail_direct = false;
    g_mock_ocr.fail_fallback = false;
    g_mock_ocr.response_json = R"({"filtered":[{"text":"恢复成功","score":0.95,"box":[4,4,60,20]}]})";
    const auto h_retry = ocr.recognize(f3_changed.view(), roi_fail);
    EXPECT_EQ(g_mock_ocr.reco_calls, 7);
    EXPECT_EQ(h_retry.size(), std::size_t{1});
    EXPECT_EQ(h_retry[0].text, std::string("恢复成功"));

    // 7. PETIT_OCR_CACHE=off 一键关闭跨帧缓存。
    {
        ScopedEnvGuard env_off("PETIT_OCR_CACHE", "off");
        EXPECT_FALSE(is_ocr_cross_frame_cache_enabled_by_env());
        const auto h_bypass = ocr.recognize(f3_changed.view(), roi_fail);
        EXPECT_EQ(g_mock_ocr.reco_calls, 8);
        EXPECT_EQ(h_bypass.size(), std::size_t{1});
    }
}

PETIT_TEST(MaaOcrProviderOnlyRecModelIsolationAndBlankGuard) {
    using namespace petit;
    using namespace petit::agent_rt;
    using namespace petit::perception;
    using namespace petit::perception::onnx;

    ScopedEnvGuard env_on("PETIT_OCR_CACHE", "1");
    ScopedEnvGuard env_only_rec_on("PETIT_OCR_ONLY_REC", "1");
    g_mock_ocr = MockMaaOcrState{};

    const MaaApiTable api = make_mock_ocr_api();
    auto* fake_ctx = reinterpret_cast<MaaContext*>(0x100);
    auto* fake_tasker = reinterpret_cast<MaaTasker*>(0x200);
    double fake_now = 100.0;

    MaaOcrProvider ocr(api, fake_ctx, fake_tasker);
    ocr.set_clock_for_test(read_fake_clock, &fake_now);

    // 1. 构造高对比度单行 ROI（含明暗文字笔画）与纯色空白 ROI。
    Image frame = make_textured_bgr(640, 360, 80);
    const Rect text_roi{100, 120, 180, 48};
    draw_solid_patch(frame, Rect{120, 132, 80, 20}, 240, 240, 240);
    draw_solid_patch(frame, Rect{130, 136, 12, 12}, 25, 25, 25);

    const Rect blank_roi{360, 120, 120, 48};
    draw_solid_patch(frame, blank_roi, 128, 128, 128);

    // 2. 纯色空白 ROI 在 only_rec=true 下必须零后端调用直接短路，防止 CTC 幻觉垃圾字。
    g_mock_ocr.response_json = R"({"filtered":[{"text":"幻觉字","score":0.99,"box":[0,0,20,20]}]})";
    const auto blank_hits = ocr.recognize(frame.view(), blank_roi, OcrOptions{.only_rec = true});
    EXPECT_TRUE(blank_hits.empty());
    EXPECT_EQ(g_mock_ocr.reco_calls, 0);

    // 3. L1 + L2 缓存严格隔离 (only_rec=false, only_rec=true, model="ocr_tiny")：同帧同 ROI 互不串读！
    FramePerception fp;
    fp.reset_for_frame(frame.view(), 10u);
    {
        ScopedFramePerception scope(fp);

        g_mock_ocr.response_json = R"({"filtered":[{"text":"12/50","score":0.96,"box":[8,6,60,24]}]})";
        const auto h_only = ocr.recognize(frame.view(), text_roi, OcrOptions{.only_rec = true});
        EXPECT_EQ(g_mock_ocr.reco_calls, 1);
        EXPECT_EQ(h_only.size(), std::size_t{1});
        EXPECT_EQ(h_only[0].text, std::string("12/50"));
        EXPECT_TRUE(g_mock_ocr.last_direct_param.find("\"only_rec\":true") != std::string::npos);

        // 同帧同 ROI 切常规 det+rec（only_rec=false）：不得命中 only_rec 槽位，必须独立触发后端。
        g_mock_ocr.response_json = R"({"filtered":[{"text":"12/50_full","score":0.98,"box":[8,6,60,24]}]})";
        const auto h_full = ocr.recognize(frame.view(), text_roi, OcrOptions{.only_rec = false});
        EXPECT_EQ(g_mock_ocr.reco_calls, 2);
        EXPECT_EQ(h_full.size(), std::size_t{1});
        EXPECT_EQ(h_full[0].text, std::string("12/50_full"));
        EXPECT_TRUE(g_mock_ocr.last_direct_param.find("only_rec") == std::string::npos);

        // 同帧同 ROI 切 P1 预留 model="ocr_tiny"：同样不得串读，且透传 "model":"ocr_tiny"。
        g_mock_ocr.response_json = R"({"filtered":[{"text":"12/50_tiny","score":0.94,"box":[8,6,60,24]}]})";
        const auto h_tiny = ocr.recognize(frame.view(), text_roi, OcrOptions{.only_rec = true, .model = "ocr_tiny"});
        EXPECT_EQ(g_mock_ocr.reco_calls, 3);
        EXPECT_EQ(h_tiny.size(), std::size_t{1});
        EXPECT_EQ(h_tiny[0].text, std::string("12/50_tiny"));
        EXPECT_TRUE(g_mock_ocr.last_direct_param.find("\"model\":\"ocr_tiny\"") != std::string::npos);

        // 再次各自复查均命中对应 L1 缓存槽，后端调用数保持 3。
        EXPECT_EQ(ocr.recognize(frame.view(), text_roi, OcrOptions{.only_rec = true})[0].text, std::string("12/50"));
        EXPECT_EQ(ocr.recognize(frame.view(), text_roi, OcrOptions{.only_rec = false})[0].text, std::string("12/50_full"));
        EXPECT_EQ(ocr.recognize(frame.view(), text_roi, OcrOptions{.only_rec = true, .model = "ocr_tiny"})[0].text,
                  std::string("12/50_tiny"));
        EXPECT_EQ(g_mock_ocr.reco_calls, 3);
    }

    // 4. 换新帧检验 L2 跨帧指纹缓存对 3 种模式同样精确隔离命中（0 新增后端调用）。
    fake_now = 100.5;
    fp.reset_for_frame(frame.view(), 11u);
    {
        ScopedFramePerception scope(fp);
        EXPECT_EQ(ocr.recognize(frame.view(), text_roi, OcrOptions{.only_rec = true})[0].text, std::string("12/50"));
        EXPECT_EQ(ocr.recognize(frame.view(), text_roi, OcrOptions{.only_rec = false})[0].text, std::string("12/50_full"));
        EXPECT_EQ(ocr.recognize(frame.view(), text_roi, OcrOptions{.only_rec = true, .model = "ocr_tiny"})[0].text,
                  std::string("12/50_tiny"));
        EXPECT_EQ(g_mock_ocr.reco_calls, 3);
    }

    // 5. only_rec=true 对 `all` 兜底收紧置信度至 >=0.65，禁用 0.42 短角标放宽；且 fallback 节点同样透传 only_rec/model。
    const Rect roi_score{100, 210, 140, 44};
    draw_solid_patch(frame, Rect{110, 220, 60, 20}, 250, 250, 250);
    draw_solid_patch(frame, Rect{120, 224, 10, 10}, 10, 10, 10);
    g_mock_ocr.fail_direct = true;
    g_mock_ocr.response_json = R"({"all":[{"text":"9","score":0.50,"box":[4,4,16,18]},{"text":"12","score":0.72,"box":[24,4,24,18]}]})";
    const auto h_strict = ocr.recognize(frame.view(), roi_score, OcrOptions{.only_rec = true, .model = "ocr_tiny"});
    EXPECT_EQ(h_strict.size(), std::size_t{1});
    EXPECT_EQ(h_strict[0].text, std::string("12"));
    EXPECT_TRUE(g_mock_ocr.last_fallback_override.find("\"only_rec\":true") != std::string::npos);
    EXPECT_TRUE(g_mock_ocr.last_fallback_override.find("\"model\":\"ocr_tiny\"") != std::string::npos);
    g_mock_ocr.fail_direct = false;

    // 6. PETIT_OCR_ONLY_REC=off 一键关闭 only_rec（退回常规 det+rec，不传 only_rec 字段）。
    {
        ScopedEnvGuard env_off("PETIT_OCR_ONLY_REC", "off");
        EXPECT_FALSE(is_ocr_only_rec_enabled_by_env());
        const Rect roi_kill{320, 210, 140, 44};
        draw_solid_patch(frame, Rect{330, 220, 60, 20}, 250, 250, 250);
        draw_solid_patch(frame, Rect{340, 224, 10, 10}, 10, 10, 10);
        g_mock_ocr.response_json = R"({"filtered":[{"text":"7/10","score":0.95,"box":[4,4,40,20]}]})";
        const auto h_kill = ocr.recognize(frame.view(), roi_kill, OcrOptions{.only_rec = true});
        EXPECT_EQ(h_kill.size(), std::size_t{1});
        EXPECT_TRUE(g_mock_ocr.last_direct_param.find("only_rec") == std::string::npos);
    }
}

PETIT_TEST(OpsLetterboxDilateTlsMatchesReferenceBitExact) {
    using namespace petit;
    using namespace petit::perception::onnx;

    Image frame = make_textured_bgr(320, 180, 90);
    Image water(80, 45, 1, 0);
    for (int y = 10; y < 30; ++y) {
        std::memset(water.row(y) + 20, 255, 25);
    }
    water.row(5)[5] = 255;

    // 分别用 mask_dilate_small_px=3（走 TLS 复用椭圆膨胀）与预先外部 dilate_binary（mask_dilate_small_px=0）比对逐元素一致。
    const int dilate_px = 3;
    const int k = 2 * dilate_px + 1;
    const Image ref_dilated = dilate_binary(water.view(), make_ellipse_kernel(k, k).view());

    LetterboxMaskBlendOptions opts_tls{};
    opts_tls.water_mask_small = water.view();
    opts_tls.suppress_blend = 0.75f;
    opts_tls.mask_dilate_small_px = dilate_px;

    LetterboxMaskBlendOptions opts_ref{};
    opts_ref.water_mask_small = ref_dilated.view();
    opts_ref.suppress_blend = 0.75f;
    opts_ref.mask_dilate_small_px = 0;

    std::vector<float> buf_tls1, buf_tls2, buf_ref;
    EXPECT_TRUE(letterbox_bgr_to_nchw_into(frame.view(), 320, 192, buf_tls1, nullptr, nullptr, 0.0, nullptr, &opts_tls));
    EXPECT_TRUE(letterbox_bgr_to_nchw_into(frame.view(), 320, 192, buf_ref, nullptr, nullptr, 0.0, nullptr, &opts_ref));
    EXPECT_EQ(buf_tls1.size(), buf_ref.size());
    for (std::size_t i = 0; i < buf_ref.size(); ++i) {
        EXPECT_NEAR(buf_tls1[i], buf_ref[i], 1e-6);
    }

    // 连续多帧切换不同掩膜内容，确保复用 tls.dilated_water 时先清零、零旧帧脏像素残留。
    Image empty_water(80, 45, 1, 0);
    LetterboxMaskBlendOptions opts_empty{};
    opts_empty.water_mask_small = empty_water.view();
    opts_empty.suppress_blend = 0.75f;
    opts_empty.mask_dilate_small_px = dilate_px;
    LetterboxMaskBlendOptions opts_empty_ref = opts_empty;
    opts_empty_ref.mask_dilate_small_px = 0;
    EXPECT_TRUE(letterbox_bgr_to_nchw_into(frame.view(), 320, 192, buf_tls2, nullptr, nullptr, 0.0, nullptr, &opts_empty));
    EXPECT_TRUE(letterbox_bgr_to_nchw_into(frame.view(), 320, 192, buf_ref, nullptr, nullptr, 0.0, nullptr, &opts_empty_ref));
    for (std::size_t i = 0; i < buf_ref.size(); ++i) {
        EXPECT_NEAR(buf_tls2[i], buf_ref[i], 1e-6);
    }
}

PETIT_TEST(MaaOcrProviderStatsCountersAcrossAllPaths) {
    using namespace petit;
    using namespace petit::agent_rt;
    using namespace petit::perception;
    using namespace petit::perception::onnx;

    ScopedEnvGuard env_cache("PETIT_OCR_CACHE", "1");
    ScopedEnvGuard env_only_rec("PETIT_OCR_ONLY_REC", "1");
    g_mock_ocr = MockMaaOcrState{};

    const MaaApiTable api = make_mock_ocr_api();
    auto* fake_ctx = reinterpret_cast<MaaContext*>(0x110);
    auto* fake_tasker = reinterpret_cast<MaaTasker*>(0x220);
    double fake_now = 50.0;

    MaaOcrProvider ocr(api, fake_ctx, fake_tasker);
    ocr.set_clock_for_test(read_fake_clock, &fake_now);

    // 1. 初始全零，越界/空 ROI 不计入统计
    {
        const OcrProviderStats s0 = ocr.stats();
        EXPECT_EQ(s0.calls, std::uint64_t{0});
        EXPECT_EQ(s0.l1_hits, std::uint64_t{0});
        EXPECT_EQ(s0.l2_hits, std::uint64_t{0});
        EXPECT_EQ(s0.blank_skips, std::uint64_t{0});
        EXPECT_EQ(s0.l3_calls, std::uint64_t{0});
        EXPECT_EQ(s0.non_empty, std::uint64_t{0});
        EXPECT_EQ(s0.failures, std::uint64_t{0});
    }

    Image frame1 = make_textured_bgr(640, 360, 70);
    const Rect roi_text{80, 60, 180, 48};
    draw_solid_patch(frame1, Rect{100, 72, 64, 20}, 240, 240, 240);
    draw_solid_patch(frame1, Rect{110, 76, 12, 12}, 20, 20, 20);
    const Rect roi_blank{360, 60, 120, 48};
    draw_solid_patch(frame1, roi_blank, 128, 128, 128);
    Image frame2_same = Image::from_view(frame1.view());

    EXPECT_TRUE(ocr.recognize(frame1.view(), Rect{900, 900, 40, 40}).empty());
    EXPECT_EQ(ocr.stats().calls, std::uint64_t{0});

    // 2. L3 命中非空 + L1 同帧命中非空 + L2 跨帧命中非空
    g_mock_ocr.response_json = R"({"filtered":[{"text":"收获","score":0.96,"box":[8,6,48,20]}]})";
    FramePerception fp;
    fp.reset_for_frame(frame1.view(), 1u);
    {
        ScopedFramePerception scope(fp);
        EXPECT_EQ(ocr.recognize(frame1.view(), roi_text).size(), std::size_t{1}); // L3 + non_empty
        EXPECT_EQ(ocr.recognize(frame1.view(), roi_text).size(), std::size_t{1}); // L1 + non_empty
    }
    fake_now = 50.5;
    fp.reset_for_frame(frame2_same.view(), 2u);
    {
        ScopedFramePerception scope(fp);
        EXPECT_EQ(ocr.recognize(frame2_same.view(), roi_text).size(), std::size_t{1}); // L2 + non_empty
    }

    // 3. only_rec 纯色空白 ROI 短路 -> blank_skips=1
    EXPECT_TRUE(ocr.recognize(frame1.view(), roi_blank, OcrOptions{.only_rec = true}).empty());

    // 4. L3 返回合法空结果 + L2 命中该空结果 -> non_empty 不增加，failures=0
    const Rect roi_empty_valid{80, 160, 160, 48};
    g_mock_ocr.response_json = R"({"filtered":[]})";
    EXPECT_TRUE(ocr.recognize(frame1.view(), roi_empty_valid).empty()); // L3 empty
    fake_now = 51.0;
    EXPECT_TRUE(ocr.recognize(frame2_same.view(), roi_empty_valid).empty()); // L2 empty

    // 5. L3 调用失败（MaaInvalidId）与损坏 JSON -> 各计 1 次 l3_calls + failures
    const Rect roi_fail_id{80, 240, 160, 48};
    g_mock_ocr.fail_direct = true;
    g_mock_ocr.fail_fallback = true;
    EXPECT_TRUE(ocr.recognize(frame1.view(), roi_fail_id).empty());
    g_mock_ocr.fail_direct = false;
    g_mock_ocr.fail_fallback = false;

    const Rect roi_fail_json{280, 240, 160, 48};
    g_mock_ocr.response_json = "{malformed_json";
    EXPECT_TRUE(ocr.recognize(frame1.view(), roi_fail_json).empty());

    const OcrProviderStats s = ocr.stats();
    EXPECT_EQ(s.calls, std::uint64_t{8});
    EXPECT_EQ(s.l1_hits, std::uint64_t{1});
    EXPECT_EQ(s.l2_hits, std::uint64_t{2});
    EXPECT_EQ(s.blank_skips, std::uint64_t{1});
    EXPECT_EQ(s.l3_calls, std::uint64_t{4});
    EXPECT_EQ(s.non_empty, std::uint64_t{3});
    EXPECT_EQ(s.failures, std::uint64_t{2});
    EXPECT_EQ(s.calls, s.l1_hits + s.l2_hits + s.blank_skips + s.l3_calls);
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
        }
    }
    std::cout << "[test_ocr_roi_cache] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
