#pragma once

#include <cstddef>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/perception/onnx/backpack_item_recognizer.hpp"
#include "petit/perception/onnx/chop_tile_segmenter.hpp"
#include "petit/perception/onnx/chop_viewgen_ai.hpp"
#include "petit/perception/onnx/coastal_models.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/resource_resolver.hpp"

namespace petit {

// ---- 4. 模型精度变体解析与 CoastalAiBundle（底层统一委托 ModelRegistry 管理 11 模型） ----

struct ResolvedModelVariant {
    std::filesystem::path path;
    std::string rel_path;
    std::string filename;
    ModelPrecision requested = ModelPrecision::Auto;
    ModelPrecision resolved = ModelPrecision::Auto;
    bool fell_back = false;
    std::string fallback_reason;
};

ResolvedModelVariant resolve_model_variant(const ResourceResolver& resolver,
                                           std::string_view dir,
                                           std::string_view stem,
                                           std::string_view precision_pref);

ResolvedModelVariant resolve_model_variant(const ResourceResolver& resolver,
                                           std::string_view primary_dir,
                                           const std::vector<std::string_view>& fallback_dirs,
                                           std::string_view stem,
                                           std::string_view precision_pref);

struct CoastalAiLoadOptions {
    InferenceConfig inference = InferenceConfig::from_cores(1, 0);
    InferenceEp inference_ep = InferenceEp::Auto;
    std::string coastal_seg_precision = "auto";
    std::string fish_det_precision = "auto";
    std::string reticle_cls_precision = "auto";
    std::string inland_seg_precision = "auto";
    std::string beach_seg_precision = "auto";
    std::string beachcombing_det_precision = "auto";
    std::string beachcombing_det_crop_precision = "auto";
    std::string chop_tile_seg_precision = "auto";
    std::string chop_viewgen_seg_precision = "auto";
    std::string backpack_item_precision = "auto";
    bool enable_beach_seg = true;
    bool load_beachcombing_detectors = true;
    bool lazy_load = false;
    double idle_ttl_s = 120.0;
    bool auto_touch_on_inference = false;
    bool vision_telemetry_capture = false;
    bool experimental_mobile_models = false;
    bool fish_det_lut_enabled = false;
    FishDetLutConfig fish_det_lut{};

    static CoastalAiLoadOptions from_env(int real_cores_override = 0) noexcept;
};

struct CoastalAiModelLoadStatus {
    std::string model_id;
    ModelPrecision requested = ModelPrecision::Auto;
    ModelPrecision resolved = ModelPrecision::Auto;
    ActiveExecutionProvider active_ep = ActiveExecutionProvider::Cpu;
    std::string filename;
    std::string rel_path;
    int intra_threads = 0;
    bool ready = false;
    bool fell_back = false;
    std::string fallback_reason;
    std::string load_error;
    double last_load_ms = 0.0;
};

using ModelLoadReport = CoastalAiModelLoadStatus;

struct CoastalAiLoadReport {
    InferenceConfig inference{};
    bool allow_parallel = false;
    CoastalAiModelLoadStatus reticle{};
    CoastalAiModelLoadStatus coastal_seg{};
    CoastalAiModelLoadStatus fish_det{};
    CoastalAiModelLoadStatus inland_seg{};
    std::string active_inland_version;
    CoastalAiModelLoadStatus beach_seg{};
    CoastalAiModelLoadStatus beachcombing_det{};
    CoastalAiModelLoadStatus beachcombing_det_crop{};
    CoastalAiModelLoadStatus chop_tile_seg{};
    CoastalAiModelLoadStatus chop_viewgen_seg{};
    CoastalAiModelLoadStatus backpack_item{};
    CoastalAiModelLoadStatus hud_icon_tiny{};

    std::string format_diag_summary() const;
};

struct CoastalParallelOptions {
    int seg_out_w = 320;
    int seg_out_h = 180;
    double ocean_thr = 0.50;
    double pier_thr = 0.50;
    double conf_fish = 0.18;
    double conf_gold = 0.24;
    double nms_iou = 0.45;
    bool use_prev_mask_roi = true;
    bool skip_seg_when_cached = false;
    bool fallback_full_frame_if_no_roi = true;
    FishRoiPreprocessOptions roi_opts{};
};

struct CoastalParallelResult {
    std::optional<CoastalSegResult> seg;
    std::vector<FishDetBox> fish_boxes;
    std::optional<Rect> fish_search_roi;
    bool ran_in_parallel = false;
    bool reused_cached_seg = false;
    double seg_ms = 0.0;
    double fish_ms = 0.0;
    double total_ms = 0.0;
};

struct CoastalAiBundle {
    ReticleClassifierAI reticle;
    CoastalSegmenterAI segmenter;
    FishDetectorOnnx fish;
    mutable InlandSegmenterAI inland_seg;
    BeachSegmenterAI beach_seg;
    mutable BeachDetectorAI beach_det{BeachDetectorAI::kDefaultFullW, BeachDetectorAI::kDefaultFullH};
    mutable BeachDetectorAI beach_crop_det{BeachDetectorAI::kDefaultCropInputW, BeachDetectorAI::kDefaultCropInputH};
    mutable ChopTileSegmenterAI chop_tile;
    mutable ChopViewGenSegmenterAI chop_viewgen;
    mutable BackpackItemRecognizer backpack_item_ai;

    CoastalAiBundle();
    ~CoastalAiBundle();
    CoastalAiBundle(const CoastalAiBundle&) = delete;
    CoastalAiBundle& operator=(const CoastalAiBundle&) = delete;

    // 仅记录配置与预算、零启动加载（供生产按需懒加载与空闲释放使用）。
    void configure_lazy(const ResourceResolver& resolver, const CoastalAiLoadOptions& opts);

    bool load_from_resolver(const ResourceResolver& resolver, int intra_threads = 2);

    // 生产与测试统一加载入口（强制 <=50% CPU 核数硬上限、变体回退与 XNNPACK/CPU 策略；lazy_load=true 时仅配置）。
    bool load_from_resolver_with_options(const ResourceResolver& resolver,
                                         const CoastalAiLoadOptions& opts,
                                         std::vector<std::string>* diag_warnings = nullptr);

    bool ensure_beachcombing_detectors_loaded(const ResourceResolver& resolver,
                                              std::vector<std::string>* diag_warnings = nullptr) const;

    // 通用按需懒加载解析入口（单次失败记忆，避免缺模型时逐帧重复读盘）。
    const CoastalSegmenterAI* resolve_coastal_segmenter(const ResourceResolver* resolver = nullptr,
                                                        std::vector<std::string>* diag_warnings = nullptr) const;
    const BeachSegmenterAI* resolve_beach_segmenter(const ResourceResolver* resolver = nullptr,
                                                    std::vector<std::string>* diag_warnings = nullptr) const;
    const FishDetectorOnnx* resolve_fish_detector(const ResourceResolver* resolver = nullptr,
                                                  std::vector<std::string>* diag_warnings = nullptr) const;
    const ReticleClassifierAI* resolve_reticle_classifier(const ResourceResolver* resolver = nullptr,
                                                          std::vector<std::string>* diag_warnings = nullptr) const;

    // 内陆分割统一收口至现役主力 inland_seg_v7（按需懒加载，移除 v4/v6 死回退分支）。
    const InlandSegmenterAI* resolve_inland_segmenter(std::string_view line_model = "v7",
                                                      const ResourceResolver* resolver = nullptr,
                                                      bool* used_v4_out = nullptr,
                                                      std::vector<std::string>* diag_warnings = nullptr,
                                                      std::string* active_version_out = nullptr,
                                                      bool* fell_back_out = nullptr) const;

    // 砍树分割统一收编至 ModelRegistry 按需懒加载（消除 task_woodcutting 私有独立实例）。
    const ChopTileSegmenterAI* resolve_chop_tile_segmenter(const ResourceResolver* resolver = nullptr,
                                                           std::vector<std::string>* diag_warnings = nullptr,
                                                           std::string* resolved_filename_out = nullptr) const;

    // 低视角后退砍树 5 类分割模型统一收编至 ModelRegistry 按需懒加载。
    const ChopViewGenSegmenterAI* resolve_chop_viewgen_segmenter(const ResourceResolver* resolver = nullptr,
                                                                 std::vector<std::string>* diag_warnings = nullptr,
                                                                 std::string* resolved_filename_out = nullptr) const;

    // 背包物品轻量识别器统一收编至 ModelRegistry 按需懒加载（mobile_exp 未启用或缺文件时静默返回 false/nullptr）。
    [[nodiscard]] bool ensure_backpack_item(const ResourceResolver* resolver = nullptr,
                                            std::vector<std::string>* diag_warnings = nullptr) const;
    [[nodiscard]] const BackpackItemRecognizer* backpack_item() const;
    [[nodiscard]] const BackpackItemRecognizer* resolve_backpack_item_recognizer(
        const ResourceResolver* resolver = nullptr,
        std::vector<std::string>* diag_warnings = nullptr) const;

    void prepare_for_action(std::string_view action_name,
                            double now_s,
                            std::vector<std::string>* diag_warnings = nullptr) const;
    bool release_model(perception::onnx::ModelId id) const noexcept;
    std::size_t release_idle(double now_s, double idle_ttl_s = -1.0) const noexcept;
    void release_all() const noexcept;

    [[nodiscard]] perception::onnx::ModelRegistry& registry() noexcept { return *registry_; }
    [[nodiscard]] const perception::onnx::ModelRegistry& registry() const noexcept { return *registry_; }

    std::string active_inland_version() const;
    bool allow_parallel() const noexcept { return allow_parallel_; }
    CoastalAiLoadReport load_report() const {
        // 持 report_mu_ 按值返回快照，消除后台懒加载/卸载写 report_ 时的跨线程数据竞争。
        std::lock_guard<std::mutex> lock(report_mu_);
        return load_report_;
    }

    // 双模型并行/串行推理入口：使用常驻 SingleWorkerExecutor 消除每帧 std::async 线程建毁开销。
    CoastalParallelResult segment_and_detect_fish_parallel(
        const ImageView& bgr_frame,
        const CoastalSegResult* prev_or_cached_seg = nullptr,
        const CoastalParallelOptions& opts = CoastalParallelOptions{}) const;

private:
    bool ensure_lazy_slot(perception::onnx::ModelId id,
                          const ResourceResolver* resolver,
                          std::vector<std::string>* diag_warnings) const;
    void sync_load_report_from_registry() const;

    bool allow_parallel_ = true;
    mutable std::mutex report_mu_;
    mutable CoastalAiLoadReport load_report_{};
    mutable std::unique_ptr<perception::onnx::ModelRegistry> registry_;
};

} // namespace petit
