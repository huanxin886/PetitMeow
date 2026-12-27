#include "test_framework.hpp"

#include <array>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/log_context.hpp"
#include "petit/json_lite.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/coastal_models.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/perception/onnx/vision_telemetry_observer.hpp"

namespace {

using petit::Image;
using petit::JsonValue;
using petit::PixelFormat;
using petit::common::ProtocolEmitter;
using petit::perception::FramePerception;
using petit::perception::onnx::ClassificationObservation;
using petit::perception::onnx::DetectionObservation;
using petit::perception::onnx::kActiveModelCount;
using petit::perception::onnx::ModelId;
using petit::perception::onnx::ModelRegistry;
using petit::perception::onnx::ModelRegistryConfig;
using petit::perception::onnx::ScopedFramePerception;
using petit::perception::onnx::SegObservation;
using petit::perception::onnx::VisionSampleReason;
using petit::perception::onnx::VisionTelemetryConfig;
using petit::perception::onnx::VisionTelemetryObserver;

double read_fake_clock(void* ctx) noexcept {
    return *static_cast<const double*>(ctx);
}

JsonValue parse_shot_line(const std::string& line) {
    constexpr std::string_view kPrefix = "@@PETIT:SHOT@@ ";
    EXPECT_TRUE(line.rfind(kPrefix, 0) == 0);
    EXPECT_TRUE(line.find('\n') == std::string::npos);
    EXPECT_TRUE(line.find('\r') == std::string::npos);
    const auto parsed = petit::parse_json(std::string_view(line).substr(kPrefix.size()));
    EXPECT_TRUE(parsed.ok());
    EXPECT_TRUE(parsed.value.is_object());
    return parsed.value;
}

void set_test_env(const char* key, const char* val) {
#if defined(_WIN32)
    (void)_putenv_s(key, val != nullptr ? val : "");
#else
    if (val == nullptr || val[0] == '\0') {
        (void)unsetenv(key);
    } else {
        (void)setenv(key, val, 1);
    }
#endif
}

struct ScopedEnvVar {
    std::string key;
    bool had_prev = false;
    std::string prev;

    ScopedEnvVar(const char* k, const char* v) : key(k) {
        if (const char* cur = std::getenv(k); cur != nullptr) {
            had_prev = true;
            prev = cur;
        }
        set_test_env(k, v);
    }
    ~ScopedEnvVar() {
        if (had_prev) {
            set_test_env(key.c_str(), prev.c_str());
        } else {
            set_test_env(key.c_str(), "");
        }
    }
};

PETIT_TEST(VisionTelemetryDefaultOffZeroOverheadAndEnvGate) {
    VisionTelemetryObserver observer;
    std::vector<std::string> lines;
    double now_s = 100.0;
    observer.set_clock(&read_fake_clock, &now_s);
    observer.set_emitter(ProtocolEmitter([&](std::string_view line) { lines.emplace_back(line); }));

    // 默认严格关闭：即使连续喂入高熵/临界检测/低置信分类难例，也不统计、不发射任何采图协议行。
    EXPECT_FALSE(observer.is_enabled());
    EXPECT_FALSE(observer.observe_segmentation(ModelId::CoastalSeg, SegObservation{0.01, 0.92, 0.85, 4.0}));
    EXPECT_FALSE(observer.observe_detection(ModelId::FishDet, DetectionObservation{3, 2, 0.28, 0.42, 8.0}));
    EXPECT_FALSE(observer.observe_classification(ModelId::ReticleCls, ClassificationObservation{2, 0.30, 0.5}));
    EXPECT_TRUE(lines.empty());
    EXPECT_EQ(observer.stats(ModelId::CoastalSeg).observed_count, std::uint64_t{0});
    EXPECT_EQ(observer.stats(ModelId::FishDet).observed_count, std::uint64_t{0});
    EXPECT_EQ(observer.stats(ModelId::ReticleCls).observed_count, std::uint64_t{0});

    // 环境变量门控校验：缺省/0/false/随机值一律关闭，仅 1/true/on/yes 开启。
    {
        ScopedEnvVar env_off("PETIT_VISION_TELEMETRY_CAPTURE", "");
        EXPECT_FALSE(petit::perception::onnx::read_vision_telemetry_capture_from_env());
        EXPECT_FALSE(ModelRegistryConfig::from_env(4).vision_telemetry_capture);
    }
    {
        ScopedEnvVar env_zero("PETIT_VISION_TELEMETRY_CAPTURE", "0");
        EXPECT_FALSE(petit::perception::onnx::read_vision_telemetry_capture_from_env());
    }
    {
        ScopedEnvVar env_on("PETIT_VISION_TELEMETRY_CAPTURE", "1");
        EXPECT_TRUE(petit::perception::onnx::read_vision_telemetry_capture_from_env());
        EXPECT_TRUE(ModelRegistryConfig::from_env(4).vision_telemetry_capture);
    }
    {
        ScopedEnvVar env_true("PETIT_VISION_TELEMETRY_CAPTURE", "true");
        EXPECT_TRUE(petit::perception::onnx::read_vision_telemetry_capture_from_env());
    }
}

PETIT_TEST(VisionTelemetryMapsAllNineModelsToCategoriesAndStructuredTags) {
    using petit::perception::onnx::format_vision_telemetry_tag;
    using petit::perception::onnx::vision_telemetry_category;

    struct ExpectedMapping {
        ModelId id;
        const char* category;
        const char* hard_tag;
        const char* uniform_tag;
    };
    constexpr std::array<ExpectedMapping, kActiveModelCount> kExpected = {{
        {ModelId::ReticleCls, "cast", "model:reticle_cls|reason:hard", "model:reticle_cls|reason:uniform"},
        {ModelId::CoastalSeg, "coastal_seg", "model:coastal_seg|reason:hard", "model:coastal_seg|reason:uniform"},
        {ModelId::FishDet, "fish", "model:fish_det|reason:hard", "model:fish_det|reason:uniform"},
        {ModelId::InlandSeg, "inland_seg", "model:inland_seg_v7|reason:hard", "model:inland_seg_v7|reason:uniform"},
        {ModelId::BeachSeg, "coastal_seg", "model:beach_seg|reason:hard", "model:beach_seg|reason:uniform"},
        {ModelId::BeachcombingDet, "beachcombing", "model:beachcombing_det|reason:hard", "model:beachcombing_det|reason:uniform"},
        {ModelId::BeachcombingDetCrop, "beachcombing", "model:beachcombing_det_crop|reason:hard", "model:beachcombing_det_crop|reason:uniform"},
        {ModelId::ChopTileSeg, "woodcut", "model:chop_tile_seg|reason:hard", "model:chop_tile_seg|reason:uniform"},
        {ModelId::ChopViewgenSeg, "woodcut", "model:chop_viewgen_seg|reason:hard", "model:chop_viewgen_seg|reason:uniform"},
        {ModelId::BackpackItem, "backpack", "model:backpack_item|reason:hard", "model:backpack_item|reason:uniform"},
        {ModelId::HudIconTiny, "hud", "model:hud_icon_tiny|reason:hard", "model:hud_icon_tiny|reason:uniform"},
    }};

    for (const auto& item : kExpected) {
        EXPECT_EQ(std::string(vision_telemetry_category(item.id)), std::string(item.category));
        const std::string hard_tag = format_vision_telemetry_tag(item.id, VisionSampleReason::Hard);
        const std::string uniform_tag = format_vision_telemetry_tag(item.id, VisionSampleReason::Uniform);
        EXPECT_EQ(hard_tag, std::string(item.hard_tag));
        EXPECT_EQ(uniform_tag, std::string(item.uniform_tag));
        EXPECT_TRUE(hard_tag.size() <= 48u);
        EXPECT_TRUE(uniform_tag.size() <= 48u);
    }
}

PETIT_TEST(VisionTelemetrySegmentationUncertaintyAndForegroundDropWithCooldown) {
    // 1. 不确定度计算：高置信尖峰 logits 熵趋近 0；均匀平 logits 归一化熵趋近 1、低置信占比 1。
    constexpr int kW = 24;
    constexpr int kH = 24;
    constexpr int kC = 3;
    std::vector<float> sharp(static_cast<std::size_t>(kC * kW * kH), -8.0f);
    for (int i = 0; i < kW * kH; ++i) {
        sharp[static_cast<std::size_t>(i)] = 8.0f; // class 0 confident
    }
    const auto sharp_unc = VisionTelemetryObserver::compute_segmentation_uncertainty(sharp.data(), kC, kW, kH, 4);
    EXPECT_TRUE(sharp_unc.sampled_pixels > 0);
    EXPECT_TRUE(sharp_unc.mean_norm_entropy < 0.05);
    EXPECT_TRUE(sharp_unc.low_conf_ratio < 0.01);

    std::vector<float> flat(static_cast<std::size_t>(kC * kW * kH), 0.0f);
    const auto flat_unc = VisionTelemetryObserver::compute_segmentation_uncertainty(flat.data(), kC, kW, kH, 4);
    EXPECT_TRUE(flat_unc.sampled_pixels > 0);
    EXPECT_TRUE(flat_unc.mean_norm_entropy > 0.99);
    EXPECT_TRUE(flat_unc.low_conf_ratio > 0.99);

    // 2. 前景基线骤降与冷却限流验证
    VisionTelemetryObserver observer;
    VisionTelemetryConfig cfg{};
    cfg.hard_cooldown_s = 20.0;
    cfg.uniform_interval_s = 75.0;
    cfg.min_emit_gap_s = 3.0;
    observer.set_config(cfg);

    double now_s = 10.0;
    std::vector<std::string> lines;
    observer.set_clock(&read_fake_clock, &now_s);
    observer.set_emitter(ProtocolEmitter([&](std::string_view line) { lines.emplace_back(line); }));
    observer.set_enabled(true);

    // 连续 6 帧稳定前景（0.30）建立基线，不触发难例，也不到均匀抽样窗口
    for (int i = 0; i < 6; ++i) {
        now_s += 1.0;
        EXPECT_FALSE(observer.observe_segmentation(ModelId::InlandSeg, SegObservation{0.30, 0.08, 0.02, 5.0}));
    }
    EXPECT_TRUE(lines.empty());

    // 第 7 帧前景骤降至 0.02（相对 ~0.30 跌去 >90%）-> 触发 seg_fg_drop 难例
    now_s += 1.0;
    EXPECT_TRUE(observer.observe_segmentation(ModelId::InlandSeg, SegObservation{0.02, 0.10, 0.03, 5.0}));
    EXPECT_EQ(lines.size(), std::size_t{1});
    const auto p0 = parse_shot_line(lines[0]);
    EXPECT_EQ(p0.find("event")->as_string(), std::string("inland_seg"));
    EXPECT_EQ(p0.find("stage")->as_string(), std::string("seg_fg_drop"));
    EXPECT_EQ(p0.find("tag")->as_string(), std::string("model:inland_seg_v7|reason:hard"));

    // 冷却窗口内（+5s < 20s）高熵帧被限流不刷屏
    now_s += 5.0;
    EXPECT_FALSE(observer.observe_segmentation(ModelId::InlandSeg, SegObservation{0.25, 0.70, 0.60, 5.0}));
    EXPECT_EQ(lines.size(), std::size_t{1});
    EXPECT_EQ(observer.stats(ModelId::InlandSeg).throttled_count, std::uint64_t{1});

    // 冷却窗外（+21s）高熵帧再次放行，触发 seg_uncertainty
    now_s += 16.0;
    EXPECT_TRUE(observer.observe_segmentation(ModelId::InlandSeg, SegObservation{0.25, 0.70, 0.60, 5.0}));
    EXPECT_EQ(lines.size(), std::size_t{2});
    EXPECT_EQ(parse_shot_line(lines[1]).find("stage")->as_string(), std::string("seg_uncertainty"));
}

PETIT_TEST(VisionTelemetryDetectionBorderlineAndDensityJitter) {
    VisionTelemetryObserver observer;
    VisionTelemetryConfig cfg{};
    cfg.hard_cooldown_s = 15.0;
    cfg.uniform_interval_s = 80.0;
    observer.set_config(cfg);

    double now_s = 50.0;
    std::vector<std::string> lines;
    observer.set_clock(&read_fake_clock, &now_s);
    observer.set_emitter(ProtocolEmitter([&](std::string_view line) { lines.emplace_back(line); }));
    observer.set_enabled(true);

    // 正常高置信检测（0.82）不触发难例
    const std::array<double, 2> normal_scores = {0.82, 0.79};
    for (int i = 0; i < 4; ++i) {
        now_s += 1.0;
        const auto obs = VisionTelemetryObserver::summarize_detection_scores(normal_scores, 6.0);
        EXPECT_EQ(obs.borderline_count, 0);
        EXPECT_FALSE(observer.observe_detection(ModelId::BeachcombingDet, obs));
    }
    EXPECT_TRUE(lines.empty());

    // 临界置信度框（0.20 <= 0.34 <= 0.45）触发 det_borderline
    now_s += 1.0;
    const std::array<double, 2> borderline_scores = {0.85, 0.34};
    const auto bl_obs = VisionTelemetryObserver::summarize_detection_scores(borderline_scores, 7.0);
    EXPECT_EQ(bl_obs.borderline_count, 1);
    EXPECT_TRUE(observer.observe_detection(ModelId::BeachcombingDet, bl_obs));
    EXPECT_EQ(lines.size(), std::size_t{1});
    const auto p0 = parse_shot_line(lines[0]);
    EXPECT_EQ(p0.find("event")->as_string(), std::string("beachcombing"));
    EXPECT_EQ(p0.find("stage")->as_string(), std::string("det_borderline"));
    EXPECT_EQ(p0.find("tag")->as_string(), std::string("model:beachcombing_det|reason:hard"));

    // 冷却过后突然高密度抖动（从 ~2 框暴增至 9 框且全部高置信）触发 det_density_jitter
    now_s += 16.0;
    EXPECT_TRUE(observer.observe_detection(ModelId::BeachcombingDet, DetectionObservation{9, 0, 0.0, 0.91, 9.0}));
    EXPECT_EQ(lines.size(), std::size_t{2});
    EXPECT_EQ(parse_shot_line(lines[1]).find("stage")->as_string(), std::string("det_density_jitter"));
}

PETIT_TEST(VisionTelemetryClassificationLowConfAndOscillation) {
    VisionTelemetryObserver observer;
    VisionTelemetryConfig cfg{};
    cfg.hard_cooldown_s = 15.0;
    cfg.uniform_interval_s = 80.0;
    observer.set_config(cfg);

    double now_s = 10.0;
    std::vector<std::string> lines;
    observer.set_clock(&read_fake_clock, &now_s);
    observer.set_emitter(ProtocolEmitter([&](std::string_view line) { lines.emplace_back(line); }));
    observer.set_enabled(true);

    // 正常单向切换 None(0) -> Miss(1) -> Solid(2) 且高置信，不应误报震荡
    EXPECT_FALSE(observer.observe_classification(ModelId::ReticleCls, ClassificationObservation{0, 0.95, 0.3}));
    now_s += 0.2;
    EXPECT_FALSE(observer.observe_classification(ModelId::ReticleCls, ClassificationObservation{1, 0.92, 0.3}));
    now_s += 0.2;
    EXPECT_FALSE(observer.observe_classification(ModelId::ReticleCls, ClassificationObservation{2, 0.90, 0.3}));
    EXPECT_TRUE(lines.empty());

    // 连续乒乓震荡 Miss(1) -> Solid(2) -> Miss(1) 在 1.5s 窗内触发 cls_oscillation
    now_s += 0.2;
    EXPECT_TRUE(observer.observe_classification(ModelId::ReticleCls, ClassificationObservation{1, 0.88, 0.3}));
    EXPECT_EQ(lines.size(), std::size_t{1});
    const auto p0 = parse_shot_line(lines[0]);
    EXPECT_EQ(p0.find("event")->as_string(), std::string("cast"));
    EXPECT_EQ(p0.find("stage")->as_string(), std::string("cls_oscillation"));
    EXPECT_EQ(p0.find("tag")->as_string(), std::string("model:reticle_cls|reason:hard"));

    // 冷却过后低置信度（conf=0.52 < 0.65）触发 cls_low_conf
    now_s += 16.0;
    EXPECT_TRUE(observer.observe_classification(ModelId::ReticleCls, ClassificationObservation{2, 0.52, 0.3}));
    EXPECT_EQ(lines.size(), std::size_t{2});
    EXPECT_EQ(parse_shot_line(lines[1]).find("stage")->as_string(), std::string("cls_low_conf"));
}

PETIT_TEST(VisionTelemetryIndependentPerModelUniformBaselineSampling) {
    VisionTelemetryObserver observer;
    const auto default_cfg = observer.config();
    EXPECT_TRUE(default_cfg.uniform_interval_s >= 60.0 && default_cfg.uniform_interval_s <= 90.0);

    double now_s = 100.0;
    std::vector<std::string> lines;
    observer.set_clock(&read_fake_clock, &now_s);
    observer.set_emitter(ProtocolEmitter([&](std::string_view line) { lines.emplace_back(line); }));
    observer.set_enabled(true);

    // 常规模型（inland_seg_v7 / coastal_seg）严格保持 75s 均匀窗口不变。
    // t=100: 两模型首帧仅建立基线与起始时间，不立刻发均匀样本
    EXPECT_FALSE(observer.observe_segmentation(ModelId::InlandSeg, SegObservation{0.15, 0.05, 0.01, 6.0}));
    EXPECT_FALSE(observer.observe_segmentation(ModelId::CoastalSeg, SegObservation{0.40, 0.05, 0.01, 4.0}));
    EXPECT_TRUE(lines.empty());

    // t=140 (+40s < 75s): 未到均匀窗口，不发
    now_s = 140.0;
    EXPECT_FALSE(observer.observe_segmentation(ModelId::InlandSeg, SegObservation{0.15, 0.05, 0.01, 6.0}));
    EXPECT_FALSE(observer.observe_segmentation(ModelId::CoastalSeg, SegObservation{0.40, 0.05, 0.01, 4.0}));
    EXPECT_TRUE(lines.empty());

    // t=176 (+76s >= 75s): 两个活跃 ModelId 各自独立产出 1 张均匀保底样本
    now_s = 176.0;
    EXPECT_TRUE(observer.observe_segmentation(ModelId::InlandSeg, SegObservation{0.15, 0.05, 0.01, 6.0}));
    EXPECT_TRUE(observer.observe_segmentation(ModelId::CoastalSeg, SegObservation{0.40, 0.05, 0.01, 4.0}));
    EXPECT_EQ(lines.size(), std::size_t{2});
    EXPECT_EQ(parse_shot_line(lines[0]).find("event")->as_string(), std::string("inland_seg"));
    EXPECT_EQ(parse_shot_line(lines[0]).find("tag")->as_string(), std::string("model:inland_seg_v7|reason:uniform"));
    EXPECT_EQ(parse_shot_line(lines[1]).find("event")->as_string(), std::string("coastal_seg"));
    EXPECT_EQ(parse_shot_line(lines[1]).find("tag")->as_string(), std::string("model:coastal_seg|reason:uniform"));

    // t=220 (+44s < 75s): 再次观测均被各自均匀窗口限流
    now_s = 220.0;
    EXPECT_FALSE(observer.observe_segmentation(ModelId::InlandSeg, SegObservation{0.15, 0.05, 0.01, 6.0}));
    EXPECT_FALSE(observer.observe_segmentation(ModelId::CoastalSeg, SegObservation{0.40, 0.05, 0.01, 4.0}));
    EXPECT_EQ(lines.size(), std::size_t{2});

    // t=252 (+76s >= 75s): 下一均匀周期放行
    now_s = 252.0;
    EXPECT_TRUE(observer.observe_segmentation(ModelId::InlandSeg, SegObservation{0.15, 0.05, 0.01, 6.0}));
    EXPECT_EQ(lines.size(), std::size_t{3});
    EXPECT_EQ(observer.stats(ModelId::InlandSeg).uniform_emitted_count, std::uint64_t{2});
    EXPECT_EQ(observer.stats(ModelId::CoastalSeg).uniform_emitted_count, std::uint64_t{1});
}

PETIT_TEST(VisionTelemetryPriorityWindowAcceleratesScarceModelsWhileKeepingRegularUnchanged) {
    using petit::perception::onnx::is_priority_telemetry_model;

    // 精确核对 4 个稀缺重训优先类与其他 6 个常规模型
    EXPECT_TRUE(is_priority_telemetry_model(ModelId::BeachcombingDet));
    EXPECT_TRUE(is_priority_telemetry_model(ModelId::BeachcombingDetCrop));
    EXPECT_TRUE(is_priority_telemetry_model(ModelId::ChopTileSeg));
    EXPECT_TRUE(is_priority_telemetry_model(ModelId::ChopViewgenSeg));
    EXPECT_FALSE(is_priority_telemetry_model(ModelId::ReticleCls));
    EXPECT_FALSE(is_priority_telemetry_model(ModelId::CoastalSeg));
    EXPECT_FALSE(is_priority_telemetry_model(ModelId::FishDet));
    EXPECT_FALSE(is_priority_telemetry_model(ModelId::InlandSeg));
    EXPECT_FALSE(is_priority_telemetry_model(ModelId::BeachSeg));
    EXPECT_FALSE(is_priority_telemetry_model(ModelId::BackpackItem));

    VisionTelemetryObserver observer;
    const auto cfg = observer.config();
    EXPECT_TRUE(cfg.enable_priority_window);
    EXPECT_NEAR(cfg.priority_hard_cooldown_s, 10.0, 1e-6);
    EXPECT_NEAR(cfg.priority_uniform_interval_s, 30.0, 1e-6);
    EXPECT_NEAR(cfg.priority_first_uniform_delay_s, 8.0, 1e-6);

    double now_s = 100.0;
    std::vector<std::string> lines;
    observer.set_clock(&read_fake_clock, &now_s);
    observer.set_emitter(ProtocolEmitter([&](std::string_view line) { lines.emplace_back(line); }));
    observer.set_enabled(true);

    // 1. 首帧（t=100）：优先类与常规类均不立即发均匀帧
    EXPECT_FALSE(observer.observe_segmentation(ModelId::ChopTileSeg, SegObservation{0.20, 0.05, 0.01, 5.0}));
    EXPECT_FALSE(observer.observe_segmentation(ModelId::CoastalSeg, SegObservation{0.40, 0.05, 0.01, 4.0}));
    EXPECT_TRUE(lines.empty());

    // 2. t=107 (+7s < 8s)：未满首帧延迟，均不发
    now_s = 107.0;
    EXPECT_FALSE(observer.observe_segmentation(ModelId::ChopTileSeg, SegObservation{0.20, 0.05, 0.01, 5.0}));
    EXPECT_FALSE(observer.observe_segmentation(ModelId::CoastalSeg, SegObservation{0.40, 0.05, 0.01, 4.0}));
    EXPECT_TRUE(lines.empty());

    // 3. t=108.5 (+8.5s >= 8s)：优先类立刻产出首张均匀帧，常规类仍被 75s 窗口抑制
    now_s = 108.5;
    EXPECT_TRUE(observer.observe_segmentation(ModelId::ChopTileSeg, SegObservation{0.20, 0.05, 0.01, 5.0}));
    EXPECT_FALSE(observer.observe_segmentation(ModelId::CoastalSeg, SegObservation{0.40, 0.05, 0.01, 4.0}));
    EXPECT_EQ(lines.size(), std::size_t{1});
    EXPECT_EQ(parse_shot_line(lines[0]).find("tag")->as_string(), std::string("model:chop_tile_seg|reason:uniform"));

    // 4. t=130 (+21.5s < 30s)：优先类后续均匀间隔为 30s，不发
    now_s = 130.0;
    EXPECT_FALSE(observer.observe_segmentation(ModelId::ChopTileSeg, SegObservation{0.20, 0.05, 0.01, 5.0}));
    EXPECT_EQ(lines.size(), std::size_t{1});

    // 5. t=139 (+30.5s >= 30s)：优先类产出第 2 张均匀帧（60s 短跑可稳定产出多帧），常规类仍未满 75s
    now_s = 139.0;
    EXPECT_TRUE(observer.observe_segmentation(ModelId::ChopTileSeg, SegObservation{0.20, 0.05, 0.01, 5.0}));
    EXPECT_FALSE(observer.observe_segmentation(ModelId::CoastalSeg, SegObservation{0.40, 0.05, 0.01, 4.0}));
    EXPECT_EQ(lines.size(), std::size_t{2});

    // 6. 难例冷却对比：优先类（BeachcombingDetCrop）10s 冷却 vs 常规类（FishDet）20s 冷却
    now_s = 200.0;
    EXPECT_TRUE(observer.observe_detection(ModelId::BeachcombingDetCrop, DetectionObservation{2, 1, 0.30, 0.40, 5.0}));
    EXPECT_TRUE(observer.observe_detection(ModelId::FishDet, DetectionObservation{2, 1, 0.30, 0.40, 5.0}));
    now_s = 211.0; // +11s: >= 10s (priority) 但 < 20s (regular)
    EXPECT_TRUE(observer.observe_detection(ModelId::BeachcombingDetCrop, DetectionObservation{2, 1, 0.30, 0.40, 5.0}));
    EXPECT_FALSE(observer.observe_detection(ModelId::FishDet, DetectionObservation{2, 1, 0.30, 0.40, 5.0}));
    now_s = 221.0; // +21s: >= 20s (regular)
    EXPECT_TRUE(observer.observe_detection(ModelId::FishDet, DetectionObservation{2, 1, 0.30, 0.40, 5.0}));

    // 7. 关闭 enable_priority_window 后，4 个优先类严格回退常规 20s/75s 窗口
    VisionTelemetryConfig off_cfg = cfg;
    off_cfg.enable_priority_window = false;
    observer.set_config(off_cfg);
    observer.reset_state();
    lines.clear();
    now_s = 300.0;
    EXPECT_FALSE(observer.observe_segmentation(ModelId::ChopViewgenSeg, SegObservation{0.25, 0.05, 0.01, 5.0}));
    now_s = 320.0; // +20s < 75s
    EXPECT_FALSE(observer.observe_segmentation(ModelId::ChopViewgenSeg, SegObservation{0.25, 0.05, 0.01, 5.0}));
    now_s = 376.0; // +76s >= 75s
    EXPECT_TRUE(observer.observe_segmentation(ModelId::ChopViewgenSeg, SegObservation{0.25, 0.05, 0.01, 5.0}));
    EXPECT_EQ(lines.size(), std::size_t{1});
}

PETIT_TEST(VisionTelemetryVariantTagsCropRectAndNoOscillationClassification) {
    using petit::ActiveExecutionProvider;
    using petit::Rect;
    using petit::perception::onnx::format_vision_telemetry_tag;

    // 1. format_vision_telemetry_tag 重载：mobile_exp 携带 var:mobile_exp 且严格 <= 64 字符；classic/builtin_tiny 兼容旧格式
    EXPECT_EQ(format_vision_telemetry_tag(ModelId::CoastalSeg, VisionSampleReason::Hard, "mobile_exp", "coastal_unified_seg"),
              std::string("model:coastal_unified_seg|var:mobile_exp|reason:hard"));
    EXPECT_EQ(format_vision_telemetry_tag(ModelId::InlandSeg, VisionSampleReason::Uniform, "mobile_exp", "inland_seg_lite"),
              std::string("model:inland_seg_lite|var:mobile_exp|reason:uniform"));
    EXPECT_EQ(format_vision_telemetry_tag(ModelId::FishDet, VisionSampleReason::Hard, "classic", "fish_det"),
              std::string("model:fish_det|reason:hard"));
    EXPECT_EQ(format_vision_telemetry_tag(ModelId::ReticleCls, VisionSampleReason::Hard, "builtin_tiny", "reticle_tiny"),
              std::string("model:reticle_cls|reason:hard"));
    const std::string long_tag = format_vision_telemetry_tag(
        ModelId::BackpackItem, VisionSampleReason::RouteLost, "mobile_exp",
        "super_extremely_long_mobile_exp_model_stem_name_exceeding_sixty_four_chars");
    EXPECT_TRUE(long_tag.size() <= 64u);
    EXPECT_TRUE(long_tag.find("|var:mobile_exp|reason:route_lost") != std::string::npos);

    VisionTelemetryObserver observer;
    double now_s = 10.0;
    std::vector<std::string> lines;
    observer.set_clock(&read_fake_clock, &now_s);
    observer.set_emitter(ProtocolEmitter([&](std::string_view line) { lines.emplace_back(line); }));
    observer.set_enabled(true);

    // 2. DetectionObservation 携带 crop_rect 与 classic/ep -> 写入 meta.crop_x/y/w/h, variant, ep
    DetectionObservation crop_obs{};
    crop_obs.box_count = 2;
    crop_obs.borderline_count = 1;
    crop_obs.min_borderline_conf = 0.31;
    crop_obs.max_conf = 0.78;
    crop_obs.elapsed_ms = 6.5;
    crop_obs.crop_rect = Rect{120, 80, 512, 512};
    crop_obs.variant = "classic";
    crop_obs.active_ep = ActiveExecutionProvider::Cpu;
    EXPECT_TRUE(observer.observe_detection(ModelId::BeachcombingDetCrop, crop_obs));
    EXPECT_EQ(lines.size(), std::size_t{1});
    {
        const auto p = parse_shot_line(lines[0]);
        const auto* meta = p.find("meta");
        EXPECT_TRUE(meta != nullptr && meta->is_object());
        EXPECT_EQ(meta->find("variant")->as_string(), std::string("classic"));
        EXPECT_EQ(meta->find("ep")->as_string(), std::string("cpu"));
        EXPECT_EQ(meta->find("crop_x")->as_int(), 120);
        EXPECT_EQ(meta->find("crop_y")->as_int(), 80);
        EXPECT_EQ(meta->find("crop_w")->as_int(), 512);
        EXPECT_EQ(meta->find("crop_h")->as_int(), 512);
    }

    // 3. mobile_exp 分割上报 -> tag 含 var:mobile_exp，meta 含 variant/model_stem/ep
    SegObservation mob_seg{};
    mob_seg.foreground_ratio = 0.30;
    mob_seg.mean_norm_entropy = 0.80;
    mob_seg.low_conf_ratio = 0.60;
    mob_seg.elapsed_ms = 3.2;
    mob_seg.variant = "mobile_exp";
    mob_seg.model_stem = "coastal_unified_seg";
    mob_seg.active_ep = ActiveExecutionProvider::Ncnn;
    EXPECT_TRUE(observer.observe_segmentation(ModelId::CoastalSeg, mob_seg));
    EXPECT_EQ(lines.size(), std::size_t{2});
    {
        const auto p = parse_shot_line(lines[1]);
        EXPECT_EQ(p.find("tag")->as_string(), std::string("model:coastal_unified_seg|var:mobile_exp|reason:hard"));
        const auto* meta = p.find("meta");
        EXPECT_EQ(meta->find("variant")->as_string(), std::string("mobile_exp"));
        EXPECT_EQ(meta->find("model_stem")->as_string(), std::string("coastal_unified_seg"));
        EXPECT_EQ(meta->find("ep")->as_string(), std::string("ncnn"));
    }

    // 4. ClassificationObservation check_oscillation=false 彻底阻断多格扫描假震荡；force_hard 精准触发自定义 stage 与 margin/sub_source
    lines.clear();
    now_s = 100.0;
    for (int i = 0; i < 6; ++i) {
        now_s += 0.05;
        ClassificationObservation slot_obs{};
        slot_obs.label = (i % 2 == 0) ? 10 : 20; // 连续 A->B->A->B 交替格位
        slot_obs.confidence = 0.94;
        slot_obs.elapsed_ms = 0.9;
        slot_obs.check_oscillation = false;
        slot_obs.margin = 0.35;
        slot_obs.sub_source = "backpack_bank";
        slot_obs.variant = "mobile_exp";
        slot_obs.model_stem = "backpack_item";
        slot_obs.active_ep = ActiveExecutionProvider::Cpu;
        EXPECT_FALSE(observer.observe_classification(ModelId::BackpackItem, slot_obs));
    }
    EXPECT_TRUE(lines.empty());

    // 高 top1_cos(0.84 >= 0.65) 但 margin 不足触发 force_hard -> 精准走 hard_trigger_override="backpack_uncertain"
    now_s += 0.1;
    ClassificationObservation unc_obs{};
    unc_obs.label = 42;
    unc_obs.confidence = 0.84;
    unc_obs.elapsed_ms = 1.1;
    unc_obs.check_oscillation = false;
    unc_obs.force_hard = true;
    unc_obs.hard_trigger_override = "backpack_uncertain";
    unc_obs.margin = 0.032;
    unc_obs.sub_source = "backpack_bank";
    unc_obs.variant = "mobile_exp";
    unc_obs.model_stem = "backpack_item";
    unc_obs.active_ep = ActiveExecutionProvider::Cpu;
    EXPECT_TRUE(observer.observe_classification(ModelId::BackpackItem, unc_obs));
    EXPECT_EQ(lines.size(), std::size_t{1});
    {
        const auto p = parse_shot_line(lines[0]);
        EXPECT_EQ(p.find("event")->as_string(), std::string("backpack"));
        EXPECT_EQ(p.find("stage")->as_string(), std::string("backpack_uncertain"));
        EXPECT_EQ(p.find("tag")->as_string(), std::string("model:backpack_item|var:mobile_exp|reason:hard"));
        const auto* meta = p.find("meta");
        EXPECT_NEAR(meta->find("margin")->as_double(), 0.032, 1e-4);
        EXPECT_EQ(meta->find("sub_source")->as_string(), std::string("backpack_bank"));
        EXPECT_EQ(meta->find("variant")->as_string(), std::string("mobile_exp"));
        EXPECT_EQ(meta->find("model_stem")->as_string(), std::string("backpack_item"));
        EXPECT_EQ(meta->find("ep")->as_string(), std::string("cpu"));
    }
}

PETIT_TEST(ModelRegistryHookCoversBuiltinReticleAndParallelWorkerFrameContext) {
    // 1. 验证 ModelRegistry 统一挂接覆盖零 ORT 内建 ReticleTinyClassifier（后端无关验证）
    petit::ReticleClassifierAI reticle;
    reticle.load_builtin(1);

    ModelRegistry::BoundModels bound{};
    bound.reticle = &reticle;
    ModelRegistry reg(bound);

    double now_s = 10.0;
    std::vector<std::string> lines;
    reg.set_clock(&read_fake_clock, &now_s);
    reg.telemetry_observer().set_emitter(ProtocolEmitter([&](std::string_view line) { lines.emplace_back(line); }));

    Image frame(640, 360, PixelFormat::BGR24);
    frame.fill_bgr(90, 120, 140);

    // 默认关闭时运行内建分类器：零观测记录、零采图输出
    EXPECT_FALSE(reg.telemetry_observer().is_enabled());
    EXPECT_TRUE(reticle.classify_result(frame.view(), 320, 180).ok());
    EXPECT_EQ(reg.telemetry_observer().stats(ModelId::ReticleCls).observed_count, std::uint64_t{0});
    EXPECT_TRUE(lines.empty());

    // 开启遥测并绑定 ScopedFramePerception 后，内建 ReticleTinyClassifier 自动进入观测层并携带帧上下文
    reg.telemetry_observer().set_enabled(true);
    FramePerception fp;
    fp.reset_for_frame(frame.view(), 77u);
    {
        ScopedFramePerception scope(fp, /*detach_on_exit=*/true);
        EXPECT_TRUE(reticle.classify_result(frame.view(), 320, 180).ok());
        now_s += 80.0;
        EXPECT_TRUE(reticle.classify_result(frame.view(), 320, 180).ok());
    }
    EXPECT_EQ(reg.telemetry_observer().stats(ModelId::ReticleCls).observed_count, std::uint64_t{2});
    EXPECT_TRUE(!lines.empty());
    const auto p_ret = parse_shot_line(lines.back());
    EXPECT_EQ(p_ret.find("event")->as_string(), std::string("cast"));
    EXPECT_TRUE(p_ret.find("tag")->as_string().rfind("model:reticle_cls|reason:", 0) == 0);
    const auto* meta = p_ret.find("meta");
    EXPECT_TRUE(meta != nullptr && meta->is_object());
    EXPECT_EQ(meta->find("variant")->as_string(), std::string("builtin_tiny"));
    EXPECT_EQ(meta->find("model_stem")->as_string(), std::string("reticle_tiny"));
    EXPECT_EQ(meta->find("ep")->as_string(), std::string("builtin_tiny"));
    EXPECT_TRUE(meta->find("frame_bound")->as_bool(false));
    EXPECT_EQ(meta->find("frame_w")->as_int(), 640);
    EXPECT_EQ(meta->find("frame_h")->as_int(), 360);

    // 2. 验证 SingleWorkerExecutor::run_parallel 工作线程回调内观测器同样安全拿到帧上下文
    lines.clear();
    fp.reset_for_frame(frame.view(), 88u);
    {
        ScopedFramePerception scope(fp, /*detach_on_exit=*/true);
        bool emitted = false;
        reg.worker().run_parallel(
            [&]() {
                emitted = reg.telemetry_observer().observe_detection(
                    ModelId::FishDet, DetectionObservation{1, 1, 0.30, 0.30, 5.0});
            },
            []() {});
        EXPECT_TRUE(emitted);
    }
    EXPECT_EQ(lines.size(), std::size_t{1});
    const auto p_fish = parse_shot_line(lines[0]);
    EXPECT_EQ(p_fish.find("event")->as_string(), std::string("fish"));
    EXPECT_EQ(p_fish.find("tag")->as_string(), std::string("model:fish_det|reason:hard"));
    EXPECT_TRUE(p_fish.find("meta")->find("frame_bound")->as_bool(false));
    EXPECT_EQ(p_fish.find("meta")->find("frame_w")->as_int(), 640);
    EXPECT_EQ(p_fish.find("meta")->find("frame_h")->as_int(), 360);
}

PETIT_TEST(VisionTelemetryAttachesActiveTraceContextAndOmitsWhenAbsent) {
    VisionTelemetryObserver observer;
    VisionTelemetryConfig cfg{};
    cfg.hard_cooldown_s = 10.0;
    cfg.min_emit_gap_s = 1.0;
    observer.set_config(cfg);

    double now_s = 20.0;
    std::vector<std::string> lines;
    observer.set_clock(&read_fake_clock, &now_s);
    observer.set_emitter(ProtocolEmitter([&](std::string_view line) { lines.emplace_back(line); }));
    observer.set_enabled(true);

    // 1. 无活跃 trace 时发射 SHOT 不携带 trace_id / span_id。
    EXPECT_TRUE(observer.observe_detection(ModelId::FishDet, DetectionObservation{2, 1, 0.30, 0.42, 4.0}));
    EXPECT_EQ(lines.size(), std::size_t{1});
    const auto p_no_trace = parse_shot_line(lines[0]);
    EXPECT_TRUE(p_no_trace.find("trace_id") == nullptr);
    EXPECT_TRUE(p_no_trace.find("span_id") == nullptr);

    // 2. 活跃 trace 存在合法 hex trace_id / span_id 时，发射 SHOT 自动挂载并归一小写。
    now_s += 15.0;
    {
        const petit::common::ScopedLogContext trace_ctx(
            "exec-vto", "PetitCoastalFishing", "inst-vto", 1, -1, {},
            "FEDCBA9876543210fedcba9876543210", "0011223344556677");
        EXPECT_TRUE(observer.observe_segmentation(ModelId::CoastalSeg, SegObservation{0.20, 0.80, 0.70, 5.0}));
    }
    EXPECT_EQ(lines.size(), std::size_t{2});
    const auto p_with_trace = parse_shot_line(lines[1]);
    EXPECT_TRUE(p_with_trace.find("trace_id") != nullptr);
    EXPECT_TRUE(p_with_trace.find("span_id") != nullptr);
    EXPECT_EQ(p_with_trace.find("trace_id")->as_string(), std::string("fedcba9876543210fedcba9876543210"));
    EXPECT_EQ(p_with_trace.find("span_id")->as_string(), std::string("0011223344556677"));

    // 3. 非法非 hex trace/span 静默丢弃；退出 trace 作用域后不再携带。
    now_s += 15.0;
    {
        const petit::common::ScopedLogContext bad_trace(
            "exec-vto", "PetitCoastalFishing", "inst-vto", 1, -1, {},
            "non_hex_trace", "non_hex_span");
        EXPECT_TRUE(observer.observe_classification(ModelId::ReticleCls, ClassificationObservation{1, 0.40, 0.5}));
    }
    now_s += 15.0;
    EXPECT_TRUE(observer.observe_detection(ModelId::BeachcombingDet, DetectionObservation{1, 1, 0.25, 0.25, 6.0}));
    EXPECT_EQ(lines.size(), std::size_t{4});

    const auto p_bad = parse_shot_line(lines[2]);
    EXPECT_TRUE(p_bad.find("trace_id") == nullptr);
    EXPECT_TRUE(p_bad.find("span_id") == nullptr);

    const auto p_after = parse_shot_line(lines[3]);
    EXPECT_TRUE(p_after.find("trace_id") == nullptr);
    EXPECT_TRUE(p_after.find("span_id") == nullptr);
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
    std::cout << "[test_vision_telemetry_observer] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
