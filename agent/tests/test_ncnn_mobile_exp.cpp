#include "test_framework.hpp"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/maa_agent_runtime.hpp"
#include "petit/ncnn_session.hpp"
#include "petit/perception/onnx/coastal_models.hpp"
#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/perception/onnx/mobile_exp_models.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/water_vision.hpp"

namespace {

using petit::ActiveExecutionProvider;
using petit::CoastalAiBundle;
using petit::CoastalAiLoadOptions;
using petit::CoastalSceneSegment;
using petit::CoastalSegFallbackReason;
using petit::CoastalSegResult;
using petit::CoastalSegmenterAI;
using petit::CoastalUnifiedSegResult;
using petit::CoastalUnifiedSegmenterAI;
using petit::CoordMapper;
using petit::Image;
using petit::InferenceConfig;
using petit::InferenceEp;
using petit::NcnnRuntime;
using petit::NcnnSession;
using petit::PixelFormat;
using petit::ResourceResolver;
using petit::perception::onnx::ModelId;
using petit::perception::onnx::ModelRegistry;
using petit::perception::onnx::ModelRegistryConfig;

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

class ScopedTempDir {
public:
    explicit ScopedTempDir(const std::string& tag) {
        std::error_code ec;
        const auto base = std::filesystem::temp_directory_path(ec);
        path_ = base / ("petit_test_ncnn_" + tag);
        std::filesystem::remove_all(path_, ec);
        std::filesystem::create_directories(path_, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

void write_bytes(const std::filesystem::path& p, const std::string& content) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::binary);
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

int count_overlap(const Image& a, const Image& b) {
    if (a.empty() || b.empty() || a.width() != b.width() || a.height() != b.height()) {
        return 0;
    }
    int overlap = 0;
    for (int y = 0; y < a.height(); ++y) {
        const std::uint8_t* ra = a.row(y);
        const std::uint8_t* rb = b.row(y);
        for (int x = 0; x < a.width(); ++x) {
            if (ra[x] != 0u && rb[x] != 0u) {
                ++overlap;
            }
        }
    }
    return overlap;
}

std::atomic<int> g_omp_pin_primary_calls{0};
std::atomic<int> g_omp_pin_secondary_calls{0};
std::thread::id g_omp_pin_worker_tid{};
int g_omp_pin_non_atomic_payload = 0;

int mock_omp_init_primary() {
    g_omp_pin_worker_tid = std::this_thread::get_id();
    g_omp_pin_non_atomic_payload = 0x5A3C;
    g_omp_pin_primary_calls.fetch_add(1, std::memory_order_relaxed);
    return 4;
}

int mock_omp_init_secondary() {
    g_omp_pin_secondary_calls.fetch_add(1, std::memory_order_relaxed);
    return 8;
}

PETIT_TEST(test_pin_openmp_runtime_once_happens_before_and_idempotent) {
    // 1. 传入空指针返回 false，且不消耗进程级一次性钉住机会。
    EXPECT_FALSE(petit::pin_openmp_runtime_once(nullptr));
    EXPECT_EQ(g_omp_pin_primary_calls.load(std::memory_order_relaxed), 0);

    // 2. 首次传入有效初始化回调：必须在独立常驻线程上执行完毕后再返回（严格 happens-before）。
    const std::thread::id caller_tid = std::this_thread::get_id();
    EXPECT_TRUE(petit::pin_openmp_runtime_once(&mock_omp_init_primary));
    EXPECT_EQ(g_omp_pin_primary_calls.load(std::memory_order_relaxed), 1);
    EXPECT_EQ(g_omp_pin_non_atomic_payload, 0x5A3C);
    EXPECT_TRUE(g_omp_pin_worker_tid != std::thread::id{});
    EXPECT_TRUE(g_omp_pin_worker_tid != caller_tid);

    // 3. 多次调用严格幂等：不会再次触发首次或新回调，且再次传 nullptr 仍返回 false。
    EXPECT_TRUE(petit::pin_openmp_runtime_once(&mock_omp_init_primary));
    EXPECT_TRUE(petit::pin_openmp_runtime_once(&mock_omp_init_secondary));
    EXPECT_EQ(g_omp_pin_primary_calls.load(std::memory_order_relaxed), 1);
    EXPECT_EQ(g_omp_pin_secondary_calls.load(std::memory_order_relaxed), 0);
    EXPECT_FALSE(petit::pin_openmp_runtime_once(nullptr));
}

PETIT_TEST(test_active_ep_ncnn_strings_and_env_flag) {
    EXPECT_EQ(std::string(petit::active_ep_to_string(ActiveExecutionProvider::Cpu)), "cpu");
    EXPECT_EQ(std::string(petit::active_ep_to_string(ActiveExecutionProvider::Xnnpack)), "xnnpack");
    EXPECT_EQ(std::string(petit::active_ep_to_string(ActiveExecutionProvider::Ncnn)), "ncnn");
    EXPECT_EQ(std::string(petit::active_ep_to_string(ActiveExecutionProvider::BuiltinTiny)), "builtin_tiny");

    EXPECT_EQ(std::string(petit::active_ep_to_upper_string(ActiveExecutionProvider::Cpu)), "CPU");
    EXPECT_EQ(std::string(petit::active_ep_to_upper_string(ActiveExecutionProvider::Xnnpack)), "XNNPACK");
    EXPECT_EQ(std::string(petit::active_ep_to_upper_string(ActiveExecutionProvider::Ncnn)), "NCNN");
    EXPECT_EQ(std::string(petit::active_ep_to_upper_string(ActiveExecutionProvider::BuiltinTiny)), "BUILTIN_TINY");

    EXPECT_EQ(petit::parse_active_ep("ncnn"), ActiveExecutionProvider::Ncnn);
    EXPECT_EQ(petit::parse_active_ep("  NCNN  "), ActiveExecutionProvider::Ncnn);
    EXPECT_EQ(petit::parse_active_ep("builtin_tiny"), ActiveExecutionProvider::BuiltinTiny);
    EXPECT_EQ(petit::parse_active_ep("unknown", ActiveExecutionProvider::Cpu), ActiveExecutionProvider::Cpu);

    // 灰度开关文本解析：仅 1 / true / on（大小写不敏感）开启，其余严格默认 false。
    EXPECT_FALSE(petit::parse_experimental_mobile_models_flag(""));
    EXPECT_FALSE(petit::parse_experimental_mobile_models_flag("0"));
    EXPECT_FALSE(petit::parse_experimental_mobile_models_flag("false"));
    EXPECT_FALSE(petit::parse_experimental_mobile_models_flag("off"));
    EXPECT_FALSE(petit::parse_experimental_mobile_models_flag("yes"));
    EXPECT_TRUE(petit::parse_experimental_mobile_models_flag("1"));
    EXPECT_TRUE(petit::parse_experimental_mobile_models_flag("true"));
    EXPECT_TRUE(petit::parse_experimental_mobile_models_flag("TRUE"));
    EXPECT_TRUE(petit::parse_experimental_mobile_models_flag(" on "));

    {
        ScopedEnvGuard g("PETIT_EXPERIMENTAL_MOBILE_MODELS", std::nullopt);
        EXPECT_FALSE(petit::read_experimental_mobile_models_from_env());
        EXPECT_FALSE(ModelRegistryConfig::from_env().experimental_mobile_models);
        EXPECT_FALSE(CoastalAiLoadOptions::from_env().experimental_mobile_models);
    }
    {
        ScopedEnvGuard g("PETIT_EXPERIMENTAL_MOBILE_MODELS", std::string("1"));
        EXPECT_TRUE(petit::read_experimental_mobile_models_from_env());
        EXPECT_TRUE(ModelRegistryConfig::from_env().experimental_mobile_models);
        EXPECT_TRUE(CoastalAiLoadOptions::from_env().experimental_mobile_models);
    }
    {
        ScopedEnvGuard g("PETIT_EXPERIMENTAL_MOBILE_MODELS", std::string("0"));
        EXPECT_FALSE(petit::read_experimental_mobile_models_from_env());
        EXPECT_FALSE(CoastalAiLoadOptions::from_env().experimental_mobile_models);
    }
}

PETIT_TEST(test_unified_5class_postprocess_and_scene_exclusivity) {
    constexpr int kGw = CoastalUnifiedSegmenterAI::kInputW; // 320
    constexpr int kGh = CoastalUnifiedSegmenterAI::kInputH; // 192
    constexpr std::size_t kPlane = static_cast<std::size_t>(kGw) * static_cast<std::size_t>(kGh);
    std::vector<float> logits(5u * kPlane, -5.0f);

    auto set_class = [&](int x, int y, std::uint8_t cls) {
        const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(kGw) +
                                static_cast<std::size_t>(x);
        for (int c = 0; c < 5; ++c) {
            logits[static_cast<std::size_t>(c) * kPlane + idx] = (c == static_cast<int>(cls)) ? 5.0f : -5.0f;
        }
    };

    // 默认背景 other(0)
    for (int y = 0; y < kGh; ++y) {
        for (int x = 0; x < kGw; ++x) {
            set_class(x, y, petit::kUnifiedSegOther);
        }
    }

    // 1. 左上 HUD 区域也放入深海 logits，验证 build_coastal_scene_from_unified_seg 必须彻底屏蔽 HUD。
    for (int y = 0; y < 30; ++y) {
        for (int x = 0; x < 70; ++x) {
            set_class(x, y, petit::kUnifiedSegDeepOcean);
        }
    }

    // 2. 右上有效区：纯深海 (class 1)
    for (int y = 32; y < 80; ++y) {
        for (int x = 180; x < 260; ++x) {
            set_class(x, y, petit::kUnifiedSegDeepOcean);
        }
    }

    // 3. 脚下中央有效区：大片浅滩 (class 2)，应置 on_tidal_flat=true 且严禁混入 deep_ocean！
    for (int y = 84; y < 146; ++y) {
        for (int x = 110; x < 210; ++x) {
            set_class(x, y, petit::kUnifiedSegShallowShoal);
        }
    }

    // 4. 左侧中带有效区：沙滩 (class 3)
    for (int y = 60; y < 130; ++y) {
        for (int x = 50; x < 105; ++x) {
            set_class(x, y, petit::kUnifiedSegBeachSand);
        }
    }

    // 5. 右下有效区（避开右下按钮 HUD）：木码头 (class 4)
    for (int y = 85; y < 120; ++y) {
        for (int x = 215; x < 255; ++x) {
            set_class(x, y, petit::kUnifiedSegWoodenPier);
        }
    }

    // 6. 注入 1px 孤立噪点与 NaN 脏值，验证开运算滤波与 NaN 安全降级到 other(0)
    set_class(150, 40, petit::kUnifiedSegWoodenPier);
    logits[static_cast<std::size_t>(1) * kPlane + static_cast<std::size_t>(45) * kGw + 150u] =
        std::numeric_limits<float>::quiet_NaN();

    const auto ures = CoastalUnifiedSegmenterAI::postprocess_5class_logits(logits.data(), kGw, kGh, 320, 180);
    EXPECT_TRUE(ures.has_value());
    EXPECT_TRUE(ures->from_model);
    EXPECT_EQ(ures->deep_ocean_mask.width(), 320);
    EXPECT_EQ(ures->deep_ocean_mask.height(), 180);

    // 4 张前景掩膜两两严格互斥零重叠
    EXPECT_EQ(count_overlap(ures->deep_ocean_mask, ures->shallow_shoal_mask), 0);
    EXPECT_EQ(count_overlap(ures->deep_ocean_mask, ures->beach_sand_mask), 0);
    EXPECT_EQ(count_overlap(ures->deep_ocean_mask, ures->wooden_pier_mask), 0);
    EXPECT_EQ(count_overlap(ures->shallow_shoal_mask, ures->beach_sand_mask), 0);
    EXPECT_EQ(count_overlap(ures->shallow_shoal_mask, ures->wooden_pier_mask), 0);
    EXPECT_EQ(count_overlap(ures->beach_sand_mask, ures->wooden_pier_mask), 0);

    // 5 类占比之和精确为 1.0，且孤立 1px 木码头噪点已被开运算清除
    const double sum_ratio = ures->other_ratio + ures->deep_ocean_ratio + ures->shallow_shoal_ratio +
                             ures->beach_sand_ratio + ures->wooden_pier_ratio;
    EXPECT_NEAR(sum_ratio, 1.0, 1e-6);
    EXPECT_TRUE(ures->deep_ocean_ratio > 0.0);
    EXPECT_TRUE(ures->shallow_shoal_ratio > 0.0);
    EXPECT_TRUE(ures->beach_sand_ratio > 0.0);
    EXPECT_TRUE(ures->wooden_pier_ratio > 0.0);

    // 构造 1280x720 合成帧，经 build_coastal_scene_from_unified_seg 映射 CoastalSceneSegment
    Image frame(1280, 720, PixelFormat::BGR24);
    for (int y = 0; y < frame.height(); ++y) {
        std::uint8_t* row = frame.row(y);
        for (int x = 0; x < frame.width(); ++x) {
            row[x * 3 + 0] = 140;
            row[x * 3 + 1] = 165;
            row[x * 3 + 2] = 185;
        }
    }
    CoordMapper mapper(1280, 720);
    const Image hud_valid = petit::build_hud_valid_mask_small(320, 180, false, &mapper);
    CoastalSceneSegment scene = petit::build_coastal_scene_from_unified_seg(frame.view(), *ures, &mapper);

    EXPECT_TRUE(scene.from_onnx);
    EXPECT_TRUE(scene.used_coastal_seg_onnx);
    EXPECT_TRUE(scene.used_beach_seg_onnx);
    EXPECT_EQ(scene.fallback_reason, CoastalSegFallbackReason::None);
    EXPECT_TRUE(scene.on_tidal_flat);
    EXPECT_TRUE(scene.tidal_ratio > 0.08);
    EXPECT_TRUE(scene.beach_sand_ratio > 0.05);
    EXPECT_TRUE(scene.raw_deep_ocean_ratio > 0.03);
    EXPECT_TRUE(scene.pier_ratio > 0.01);

    // 深海墙铁律：ocean.mask_small 与 raw_deep_mask_small 绝不混入任何 shallow_shoal / sand / pier / HUD 像素
    EXPECT_EQ(count_overlap(scene.ocean.mask_small, scene.beach_shoal_mask_small), 0);
    EXPECT_EQ(count_overlap(scene.ocean.mask_small, scene.tidal_mask_small), 0);
    EXPECT_EQ(count_overlap(scene.ocean.mask_small, scene.beach_sand_mask_small), 0);
    EXPECT_EQ(count_overlap(scene.ocean.mask_small, scene.pier_mask_small), 0);
    EXPECT_EQ(count_overlap(scene.raw_deep_mask_small, scene.tidal_mask_small), 0);
    EXPECT_EQ(count_overlap(scene.beach_shoal_mask_small, scene.beach_sand_mask_small), 0);
    EXPECT_EQ(count_overlap(scene.beach_shoal_mask_small, scene.pier_mask_small), 0);
    EXPECT_EQ(count_overlap(scene.beach_sand_mask_small, scene.pier_mask_small), 0);

    // HUD 屏蔽区 4 张掩膜全部为 0
    int hud_leak = 0;
    for (int y = 0; y < 180; ++y) {
        const std::uint8_t* vr = hud_valid.row(y);
        const std::uint8_t* dr = scene.ocean.mask_small.row(y);
        const std::uint8_t* tr = scene.tidal_mask_small.row(y);
        const std::uint8_t* sr = scene.beach_sand_mask_small.row(y);
        const std::uint8_t* pr = scene.pier_mask_small.row(y);
        for (int x = 0; x < 320; ++x) {
            if (vr[x] == 0u && (dr[x] != 0u || tr[x] != 0u || sr[x] != 0u || pr[x] != 0u)) {
                ++hud_leak;
            }
        }
    }
    EXPECT_EQ(hud_leak, 0);

    // 验证 build_coastal_scene_from_onnx_seg 接收 is_unified_5class=true 的 CoastalSegResult 走同等直通路径
    CoastalSegResult wrapped{};
    wrapped.ocean_mask = ures->deep_ocean_mask.clone();
    wrapped.pier_mask = ures->wooden_pier_mask.clone();
    wrapped.shallow_shoal_mask = ures->shallow_shoal_mask.clone();
    wrapped.beach_sand_mask = ures->beach_sand_mask.clone();
    wrapped.from_onnx = true;
    wrapped.is_unified_5class = true;
    const CoastalSceneSegment scene2 = petit::build_coastal_scene_from_onnx_seg(frame.view(), wrapped, &mapper, nullptr);
    EXPECT_TRUE(scene2.used_coastal_seg_onnx);
    EXPECT_TRUE(scene2.used_beach_seg_onnx);
    EXPECT_TRUE(scene2.on_tidal_flat);
    EXPECT_EQ(count_overlap(scene2.ocean.mask_small, scene2.tidal_mask_small), 0);
    EXPECT_EQ(count_overlap(scene2.beach_shoal_mask_small, scene2.beach_sand_mask_small), 0);

    // 验证 apply_beach_seg_synergy_if_needed 即使 force_beach_seg=true 也因为 used_beach_seg_onnx=true 而直接短路
    petit::BeachSegmenterAI dummy_beach;
    petit::apply_beach_seg_synergy_if_needed(frame.view(), scene, &dummy_beach, &mapper, /*force_beach_seg=*/true);
    EXPECT_EQ(dummy_beach.inference_count(), 0u);
}

PETIT_TEST(test_ncnn_session_unavailable_and_missing_files_safe_fallback) {
    NcnnSession sess;
    EXPECT_FALSE(sess.loaded());
    EXPECT_EQ(sess.active_ep(), ActiveExecutionProvider::Ncnn);

    // 缺失文件必须安全返回失败且绝不崩溃
    std::string err;
    const bool loaded_missing = sess.load("nonexistent_model.ncnn.param", "nonexistent_model.ncnn.bin", 2, &err);
    EXPECT_FALSE(loaded_missing);
    EXPECT_FALSE(sess.loaded());
    EXPECT_FALSE(err.empty());

    // 未加载时推理安全返回 ModelLoadFailed
    std::vector<float> in(3u * 32u * 32u, 0.5f);
    std::vector<float> out;
    std::vector<int64_t> out_shape;
    const auto infer_res = sess.run_float_into_result("images", in.data(), {1, 3, 32, 32}, "logits", out, out_shape);
    EXPECT_FALSE(infer_res.ok());
    EXPECT_EQ(infer_res.code, petit::ErrorCode::ModelLoadFailed);

#ifdef _WIN32
    // Windows 宿主机测试环境下安全报告 NCNN 不可用，确保上层无感走 ORT 回退
    EXPECT_FALSE(NcnnRuntime::instance().available());
    EXPECT_FALSE(NcnnRuntime::instance().last_error().empty());
#endif
}

PETIT_TEST(test_mobile_exp_path_resolution_and_gray_switch_fallback) {
    ScopedTempDir tmp("gray_switch");
    const auto res_root = tmp.path() / "resource";
    const auto ov_root = tmp.path() / "overrides";

    // 构造 mobile_exp/ 文件命名优先级夹具（.ncnn.param+.ncnn.bin 优先于 .param+.bin；_int8.onnx 优先于 .onnx）
    write_bytes(res_root / "model/mobile_exp/coastal_unified_seg.param", "7767517\n1 1\n");
    write_bytes(res_root / "model/mobile_exp/coastal_unified_seg.bin", "BIN1");
    write_bytes(res_root / "model/mobile_exp/coastal_unified_seg.ncnn.param", "7767517\n1 1\n");
    write_bytes(res_root / "model/mobile_exp/coastal_unified_seg.ncnn.bin", "BIN2");

    // 合法 ONNX 最小魔数头（ir_version field tag 0x08 + varint）+ 损坏短文件对照
    const std::string fake_onnx_valid("\x08\x07\x12\x04test\x1a\x04unit", 14);
    write_bytes(res_root / "model/mobile_exp/inland_seg_lite.onnx", fake_onnx_valid);
    write_bytes(res_root / "model/mobile_exp/inland_seg_lite_int8.onnx", fake_onnx_valid);
    write_bytes(res_root / "model/mobile_exp/fish_det_mobile_int8.onnx", "bad"); // < 8 bytes 损坏文件
    write_bytes(res_root / "model/mobile_exp/fish_det_mobile.onnx", fake_onnx_valid);

    ResourceResolver resolver(res_root, ov_root);

    const auto pair = petit::perception::onnx::resolve_mobile_exp_ncnn_pair(resolver, "coastal_unified_seg");
    EXPECT_TRUE(pair.has_value());
    EXPECT_EQ(pair->filename, "coastal_unified_seg.ncnn.param");

    const auto inland_cands = petit::perception::onnx::resolve_mobile_exp_onnx_candidates(resolver, "inland_seg_lite");
    EXPECT_EQ(inland_cands.size(), 2u);
    EXPECT_EQ(inland_cands[0].filename, "inland_seg_lite_int8.onnx");
    EXPECT_EQ(inland_cands[1].filename, "inland_seg_lite.onnx");

    std::string corrupt_reason;
    const auto fish_cands =
        petit::perception::onnx::resolve_mobile_exp_onnx_candidates(resolver, "fish_det_mobile", &corrupt_reason);
    EXPECT_EQ(fish_cands.size(), 1u);
    EXPECT_EQ(fish_cands[0].filename, "fish_det_mobile.onnx");
    EXPECT_FALSE(corrupt_reason.empty());

    // 1. experimental_mobile_models == false（默认）：绝对不触碰 mobile_exp/，零实验模型告警
    {
        ModelRegistry reg;
        ModelRegistryConfig cfg{};
        cfg.inference = InferenceConfig::from_cores(4, 2);
        cfg.inference_ep = InferenceEp::Auto;
        cfg.experimental_mobile_models = false;
        reg.configure(resolver, cfg);

        std::vector<std::string> warnings;
        const auto res = reg.ensure_loaded(ModelId::CoastalSeg, 0.0, 0, &warnings);
        EXPECT_FALSE(res.ok()); // 临时目录里故意不放经典 coastal_seg.onnx
        EXPECT_EQ(res.code, petit::ErrorCode::ModelFileMissing);
        EXPECT_FALSE(reg.status(ModelId::CoastalSeg).used_mobile_exp);
        for (const auto& w : warnings) {
            EXPECT_EQ(w.find("coastal_unified_seg"), std::string::npos);
        }
    }

    // 2. experimental_mobile_models == true 且无有效实验产物（或 NCNN/ORT 均失败）：安全降级经典路径并产明确告警，绝不崩溃
    {
        ScopedTempDir empty_tmp("gray_empty");
        ResourceResolver empty_resolver(empty_tmp.path() / "resource", empty_tmp.path() / "overrides");
        ModelRegistry reg;
        ModelRegistryConfig cfg{};
        cfg.inference = InferenceConfig::from_cores(4, 2);
        cfg.inference_ep = InferenceEp::Auto;
        cfg.experimental_mobile_models = true;
        reg.configure(empty_resolver, cfg);

        std::vector<std::string> warnings;
        const auto res = reg.ensure_loaded(ModelId::CoastalSeg, 0.0, 0, &warnings);
        EXPECT_FALSE(res.ok());
        EXPECT_FALSE(reg.status(ModelId::CoastalSeg).used_mobile_exp);
        bool saw_fallback_warning = false;
        for (const auto& w : warnings) {
            if (w.find("coastal_unified_seg") != std::string::npos) {
                saw_fallback_warning = true;
            }
        }
        EXPECT_TRUE(saw_fallback_warning);
    }

    // 3. experimental_mobile_models == true + InferenceEp::Cpu：必须跳过 NCNN 且在缺有效 ONNX 时安全降级经典路径
    {
        ScopedTempDir cpu_tmp("gray_cpu");
        write_bytes(cpu_tmp.path() / "resource/model/mobile_exp/coastal_unified_seg.ncnn.param", "7767517\n1 1\n");
        write_bytes(cpu_tmp.path() / "resource/model/mobile_exp/coastal_unified_seg.ncnn.bin", "BIN");
        ResourceResolver cpu_resolver(cpu_tmp.path() / "resource", cpu_tmp.path() / "overrides");
        ModelRegistry reg;
        ModelRegistryConfig cfg{};
        cfg.inference = InferenceConfig::from_cores(4, 2);
        cfg.inference_ep = InferenceEp::Cpu;
        cfg.experimental_mobile_models = true;
        reg.configure(cpu_resolver, cfg);

        std::vector<std::string> warnings;
        const auto res = reg.ensure_loaded(ModelId::CoastalSeg, 0.0, 0, &warnings);
        EXPECT_FALSE(res.ok());
        bool saw_ncnn_attempt = false;
        bool saw_onnx_missing = false;
        for (const auto& w : warnings) {
            if (w.find("ncnn(") != std::string::npos) saw_ncnn_attempt = true;
            if (w.find("mobile_exp_onnx_missing") != std::string::npos) saw_onnx_missing = true;
        }
        EXPECT_FALSE(saw_ncnn_attempt);
        EXPECT_TRUE(saw_onnx_missing);
    }
}

PETIT_TEST(test_agent_runtime_reads_experimental_mobile_models_from_env_json) {
    ScopedTempDir tmp("runtime_env");
    ScopedEnvGuard g("PETIT_EXPERIMENTAL_MOBILE_MODELS", std::nullopt);

    {
        petit::agent_rt::AgentRuntime rt;
        rt.init_from_config(tmp.path(), "{}");
        EXPECT_FALSE(rt.coastal_ai.registry().config().experimental_mobile_models);
    }
    {
        petit::agent_rt::AgentRuntime rt;
        rt.init_from_config(tmp.path(), R"({"PETIT_EXPERIMENTAL_MOBILE_MODELS":"1"})");
        EXPECT_TRUE(rt.coastal_ai.registry().config().experimental_mobile_models);
    }
    {
        petit::agent_rt::AgentRuntime rt;
        rt.init_from_config(tmp.path(), R"({"PETIT_EXPERIMENTAL_MOBILE_MODELS":"0"})");
        EXPECT_FALSE(rt.coastal_ai.registry().config().experimental_mobile_models);
    }
}

PETIT_TEST(test_real_ort_classic_unchanged_and_mobile_exp_safe_fallback_to_classic) {
    if (!petit::OrtRuntime::instance().available()) {
        return;
    }
    const std::filesystem::path repo_res(PETIT_REPO_RESOURCE_DIR);
    if (!std::filesystem::is_regular_file(repo_res / "model/coastal/coastal_seg.onnx")) {
        return;
    }
    ResourceResolver resolver(repo_res, {});

    // 1. 默认关闭（experimental_mobile_models=false）：100% 走原现网经典 coastal_seg，不触碰 mobile_exp
    {
        CoastalAiBundle bundle;
        CoastalAiLoadOptions opts{};
        opts.inference = InferenceConfig::from_cores(4, 2);
        opts.inference_ep = InferenceEp::Auto;
        opts.experimental_mobile_models = false;
        opts.lazy_load = true;
        bundle.configure_lazy(resolver, opts);

        std::vector<std::string> warnings;
        const auto* seg = bundle.resolve_coastal_segmenter(nullptr, &warnings);
        EXPECT_TRUE(seg != nullptr && seg->ready());
        EXPECT_FALSE(seg->is_unified_5class());
        const auto st = bundle.registry().status(ModelId::CoastalSeg);
        EXPECT_TRUE(st.ready);
        EXPECT_FALSE(st.used_mobile_exp);
        EXPECT_FALSE(st.fell_back);
        EXPECT_EQ(st.active_ep, ActiveExecutionProvider::Cpu);
    }

    // 2. 开启（experimental_mobile_models=true）且仓内已有 mobile_exp/coastal_unified_seg_int8.onnx：
    //    - x86_64/非 ARM64 下 InferenceEp::Auto 优先直走 ORT（零 NCNN 试探、不报 ncnn_fallback_to_ort）；
    //    - 显式 InferenceEp::Ncnn 时全架构先试 NCNN，在无 libncnn 的宿主机无感回退 ORT 并记 ncnn_fallback_to_ort。
    if (std::filesystem::is_regular_file(repo_res / "model/mobile_exp/coastal_unified_seg_int8.onnx")) {
        CoastalAiBundle bundle;
        CoastalAiLoadOptions opts{};
        opts.inference = InferenceConfig::from_cores(4, 2);
        opts.inference_ep = InferenceEp::Auto;
        opts.experimental_mobile_models = true;
        opts.lazy_load = true;
        bundle.configure_lazy(resolver, opts);

        std::vector<std::string> warnings;
        const auto* seg = bundle.resolve_coastal_segmenter(nullptr, &warnings);
        EXPECT_TRUE(seg != nullptr && seg->ready());
        EXPECT_TRUE(seg->is_unified_5class());
        const auto st = bundle.registry().status(ModelId::CoastalSeg);
        EXPECT_TRUE(st.ready);
        EXPECT_TRUE(st.used_mobile_exp);
        EXPECT_EQ(st.filename, "coastal_unified_seg_int8.onnx");
        if constexpr (!petit::perception::onnx::kMobileExpHostIsArm64) {
            EXPECT_FALSE(st.fell_back);
            EXPECT_TRUE(st.fallback_reason.empty());
        }
        Image dummy(320, 180, 3);
        const auto out = seg->segment(dummy.view());
        EXPECT_TRUE(out.has_value());

        // 显式 InferenceEp::Ncnn 路径：先试 NCNN，在无 libncnn 宿主机无感回退 ORT 并报 ncnn_fallback_to_ort。
        if (std::filesystem::is_regular_file(repo_res / "model/mobile_exp/coastal_unified_seg.ncnn.param") &&
            std::filesystem::is_regular_file(repo_res / "model/mobile_exp/coastal_unified_seg.ncnn.bin") &&
            !NcnnRuntime::instance().available()) {
            CoastalAiBundle ncnn_bundle;
            CoastalAiLoadOptions ncnn_opts = opts;
            ncnn_opts.inference_ep = InferenceEp::Ncnn;
            ncnn_bundle.configure_lazy(resolver, ncnn_opts);
            std::vector<std::string> ncnn_warnings;
            const auto* ncnn_seg = ncnn_bundle.resolve_coastal_segmenter(nullptr, &ncnn_warnings);
            EXPECT_TRUE(ncnn_seg != nullptr && ncnn_seg->ready());
            const auto ncnn_st = ncnn_bundle.registry().status(ModelId::CoastalSeg);
            EXPECT_TRUE(ncnn_st.used_mobile_exp);
            EXPECT_EQ(ncnn_st.filename, "coastal_unified_seg_int8.onnx");
            EXPECT_TRUE(ncnn_st.fell_back);
            EXPECT_EQ(ncnn_st.fallback_reason, "ncnn_fallback_to_ort");
        }
    }

    // 3. 开启（experimental_mobile_models=true）但目录中无 mobile_exp/（模拟 -NoModels / 精简包）：
    //    必须安全回退经典模型并记录回退原因与诊断告警。
    {
        ScopedTempDir tmp_dir("classic_fallback_only");
        std::filesystem::create_directories(tmp_dir.path() / "model/coastal");
        const auto classic_src =
            std::filesystem::is_regular_file(repo_res / "model/coastal/coastal_seg_int8.onnx")
                ? (repo_res / "model/coastal/coastal_seg_int8.onnx")
                : (repo_res / "model/coastal/coastal_seg.onnx");
        std::filesystem::copy_file(
            classic_src,
            tmp_dir.path() / "model/coastal" / classic_src.filename(),
            std::filesystem::copy_options::overwrite_existing);
        ResourceResolver classic_only_resolver(tmp_dir.path(), {});

        CoastalAiBundle bundle;
        CoastalAiLoadOptions opts{};
        opts.inference = InferenceConfig::from_cores(4, 2);
        opts.inference_ep = InferenceEp::Auto;
        opts.experimental_mobile_models = true;
        opts.lazy_load = true;
        bundle.configure_lazy(classic_only_resolver, opts);

        std::vector<std::string> warnings;
        const auto* seg = bundle.resolve_coastal_segmenter(nullptr, &warnings);
        EXPECT_TRUE(seg != nullptr && seg->ready());
        EXPECT_FALSE(seg->is_unified_5class());
        const auto st = bundle.registry().status(ModelId::CoastalSeg);
        EXPECT_TRUE(st.ready);
        EXPECT_FALSE(st.used_mobile_exp);
        EXPECT_TRUE(st.fell_back);
        EXPECT_EQ(st.fallback_reason, "mobile_exp_fallback_to_classic");
        bool has_warn = false;
        for (const auto& w : warnings) {
            if (w.find("coastal_unified_seg") != std::string::npos) {
                has_warn = true;
            }
        }
        EXPECT_TRUE(has_warn);
    }
}

PETIT_TEST(test_mobile_exp_arch_routing_policy_and_bidirectional_fallback) {
    using petit::perception::onnx::MobileExpSlotTargets;
    using petit::perception::onnx::mobile_exp_prefers_ort_first;
    using petit::perception::onnx::try_load_mobile_exp_slot;

    // 1. 纯函数路由矩阵覆盖全部 6 种 (InferenceEp x is_arm64) 组合
    EXPECT_TRUE(mobile_exp_prefers_ort_first(InferenceEp::Cpu, /*is_arm64=*/true));
    EXPECT_TRUE(mobile_exp_prefers_ort_first(InferenceEp::Cpu, /*is_arm64=*/false));
    EXPECT_FALSE(mobile_exp_prefers_ort_first(InferenceEp::Ncnn, /*is_arm64=*/true));
    EXPECT_FALSE(mobile_exp_prefers_ort_first(InferenceEp::Ncnn, /*is_arm64=*/false));
    EXPECT_FALSE(mobile_exp_prefers_ort_first(InferenceEp::Auto, /*is_arm64=*/true));
    EXPECT_TRUE(mobile_exp_prefers_ort_first(InferenceEp::Auto, /*is_arm64=*/false));

    // 2. 双产物均失败夹具：校验 detail 中 ORT 与 NCNN 的真实尝试顺序
    {
        ScopedTempDir tmp("arch_order");
        const auto res_root = tmp.path() / "resource";
        write_bytes(res_root / "model/mobile_exp/coastal_unified_seg.ncnn.param", "7767517\n1 1\n");
        write_bytes(res_root / "model/mobile_exp/coastal_unified_seg.ncnn.bin", "BIN");
        const std::string bad_onnx("\x08\x07\x12\x04test\x1a\x04unit", 14);
        write_bytes(res_root / "model/mobile_exp/coastal_unified_seg_int8.onnx", bad_onnx);
        ResourceResolver resolver(res_root, {});

        CoastalSegmenterAI seg;
        MobileExpSlotTargets targets{};
        targets.coastal_seg = &seg;

        // x86_64 + Auto：先尝试 ORT，再回退尝试 NCNN
        const auto x86_auto = try_load_mobile_exp_slot(
            ModelId::CoastalSeg, targets, resolver, 2, InferenceEp::Auto, nullptr, /*is_arm64=*/false);
        EXPECT_FALSE(x86_auto.loaded);
        const auto pos_ort_x86 = x86_auto.detail.find("ort(");
        const auto pos_ncnn_x86 = x86_auto.detail.find("ncnn(");
        EXPECT_TRUE(pos_ort_x86 != std::string::npos);
        EXPECT_TRUE(pos_ncnn_x86 != std::string::npos);
        EXPECT_TRUE(pos_ort_x86 < pos_ncnn_x86);

        // ARM64 + Auto：先尝试 NCNN，再回退尝试 ORT
        const auto arm_auto = try_load_mobile_exp_slot(
            ModelId::CoastalSeg, targets, resolver, 2, InferenceEp::Auto, nullptr, /*is_arm64=*/true);
        EXPECT_FALSE(arm_auto.loaded);
        const auto pos_ort_arm = arm_auto.detail.find("ort(");
        const auto pos_ncnn_arm = arm_auto.detail.find("ncnn(");
        EXPECT_TRUE(pos_ort_arm != std::string::npos);
        EXPECT_TRUE(pos_ncnn_arm != std::string::npos);
        EXPECT_TRUE(pos_ncnn_arm < pos_ort_arm);

        // x86_64 + Ncnn：显式 Ncnn 仍优先 NCNN -> ORT
        const auto x86_ncnn = try_load_mobile_exp_slot(
            ModelId::CoastalSeg, targets, resolver, 2, InferenceEp::Ncnn, nullptr, /*is_arm64=*/false);
        EXPECT_FALSE(x86_ncnn.loaded);
        EXPECT_TRUE(x86_ncnn.detail.find("ncnn(") < x86_ncnn.detail.find("ort("));

        // ARM64 + Cpu：始终仅尝试 ORT，绝不尝试 NCNN
        const auto arm_cpu = try_load_mobile_exp_slot(
            ModelId::CoastalSeg, targets, resolver, 2, InferenceEp::Cpu, nullptr, /*is_arm64=*/true);
        EXPECT_FALSE(arm_cpu.loaded);
        EXPECT_TRUE(arm_cpu.detail.find("ort(") != std::string::npos);
        EXPECT_EQ(arm_cpu.detail.find("ncnn("), std::string::npos);
        EXPECT_EQ(arm_cpu.detail.find("ncnn_missing"), std::string::npos);
    }

    // 3. 真实 ORT 环境：验证同一目录下 ARM64(Auto) 走 NCNN->ORT 回退，x86_64(Auto) 直走 ORT 零回退，
    //    以及 InlandSegmenterAI / FishDetectorOnnx 的 mobile_exp_loaded_ 标记准确性。
    const std::filesystem::path repo_res(PETIT_REPO_RESOURCE_DIR);
    if (petit::OrtRuntime::instance().available() &&
        std::filesystem::is_regular_file(repo_res / "model/mobile_exp/coastal_unified_seg_int8.onnx") &&
        !NcnnRuntime::instance().available()) {
        ScopedTempDir stage("arch_ort_stage");
        const auto mob_dir = stage.path() / "resource/model/mobile_exp";
        std::filesystem::create_directories(mob_dir);
        std::filesystem::copy_file(
            repo_res / "model/mobile_exp/coastal_unified_seg_int8.onnx",
            mob_dir / "coastal_unified_seg_int8.onnx",
            std::filesystem::copy_options::overwrite_existing);
        write_bytes(mob_dir / "coastal_unified_seg.ncnn.param", "7767517\n1 1\n");
        write_bytes(mob_dir / "coastal_unified_seg.ncnn.bin", "BIN");
        ResourceResolver stage_res(stage.path() / "resource", {});

        CoastalSegmenterAI seg_x86;
        MobileExpSlotTargets t_x86{};
        t_x86.coastal_seg = &seg_x86;
        std::vector<std::string> w_x86;
        const auto r_x86 = try_load_mobile_exp_slot(
            ModelId::CoastalSeg, t_x86, stage_res, 2, InferenceEp::Auto, &w_x86, /*is_arm64=*/false);
        EXPECT_TRUE(r_x86.loaded);
        EXPECT_FALSE(r_x86.fell_back);
        EXPECT_TRUE(r_x86.fallback_reason.empty());
        EXPECT_TRUE(w_x86.empty());

        CoastalSegmenterAI seg_arm;
        MobileExpSlotTargets t_arm{};
        t_arm.coastal_seg = &seg_arm;
        std::vector<std::string> w_arm;
        const auto r_arm = try_load_mobile_exp_slot(
            ModelId::CoastalSeg, t_arm, stage_res, 2, InferenceEp::Auto, &w_arm, /*is_arm64=*/true);
        EXPECT_TRUE(r_arm.loaded);
        EXPECT_TRUE(r_arm.fell_back);
        EXPECT_EQ(r_arm.fallback_reason, "ncnn_fallback_to_ort");
        EXPECT_FALSE(w_arm.empty());
    }

    if (petit::OrtRuntime::instance().available() &&
        std::filesystem::is_regular_file(repo_res / "model/mobile_exp/inland_seg_lite_int8.onnx")) {
        ResourceResolver res(repo_res, {});
        petit::InlandSegmenterAI inland;
        MobileExpSlotTargets t{};
        t.inland_seg = &inland;
        const auto r = try_load_mobile_exp_slot(
            ModelId::InlandSeg, t, res, 2, InferenceEp::Cpu, nullptr, /*is_arm64=*/false);
        EXPECT_TRUE(r.loaded);
        EXPECT_TRUE(inland.is_mobile_exp_loaded());

        if (std::filesystem::is_regular_file(repo_res / "model/inland/inland_seg_v7.onnx")) {
            EXPECT_TRUE(inland.load(repo_res / "model/inland/inland_seg_v7.onnx", 2));
            EXPECT_FALSE(inland.is_mobile_exp_loaded());
        }
    }
}

} // namespace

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
    std::cout << "[test_ncnn_mobile_exp] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
