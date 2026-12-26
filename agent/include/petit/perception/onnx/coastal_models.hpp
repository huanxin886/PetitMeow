#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/error.hpp"
#include "petit/fish_det_lut.hpp"
#include "petit/image.hpp"
#include "petit/ncnn_session.hpp"
#include "petit/ort_session.hpp"
#include "petit/perception/onnx/mobile_exp_models.hpp"
#include "petit/types.hpp"

namespace petit {

namespace perception::onnx {
enum class ModelId : std::uint8_t;
class VisionTelemetryObserver;
} // namespace perception::onnx

// ---- 1. 抛竿落点准星 4 类分类器（reticle_cls.onnx, [1,3,96,96] -> [1,4]） ----

enum class ReticleClass {
    None = 0,
    Miss = 1,
    Solid = 2,
    Red = 3,
};

const char* reticle_class_to_string(ReticleClass cls) noexcept;

struct ReticleClassification {
    ReticleClass label = ReticleClass::None;
    double confidence = 0.0;
    std::array<double, 4> probs{};
};

class ReticleClassifierAI {
public:
    enum class Backend {
        BuiltinTiny, // 默认：内置零 ORT 纯 C++ 极速两级分类器（省 ~26 MB RSS 与 ~10 ms 加载）
        Ort,         // 可选回退：原 ONNX Runtime Session（供 A/B 对照）
    };

    static constexpr int kInputSize = 96;
    static constexpr int kBaseCropW = 192;
    static constexpr int kBaseCropH = 144;

    ReticleClassifierAI() noexcept;

    bool load(const std::filesystem::path& model_path, int intra_threads = 2,
              std::string* err_out = nullptr, InferenceEp ep = InferenceEp::Auto);
    // 无需磁盘模型文件与 ORT 运行时，直接就绪内置纯 C++ 极速分类器。
    void load_builtin(int intra_threads = 1) noexcept;
    void set_backend(Backend backend) noexcept { backend_ = backend; }
    [[nodiscard]] Backend configured_backend() const noexcept { return backend_; }
    [[nodiscard]] Backend active_backend() const noexcept {
        return builtin_loaded_ ? Backend::BuiltinTiny : Backend::Ort;
    }

    void reset() noexcept {
        builtin_loaded_ = false;
        builtin_threads_ = 0;
        session_.reset();
    }
    [[nodiscard]] bool ready() const noexcept { return builtin_loaded_ || session_.loaded(); }
    [[nodiscard]] int intra_threads() const noexcept {
        return builtin_loaded_ ? builtin_threads_ : session_.intra_threads();
    }
    [[nodiscard]] ActiveExecutionProvider active_ep() const noexcept {
        return builtin_loaded_ ? ActiveExecutionProvider::BuiltinTiny : session_.active_ep();
    }
    void set_outcome_hook(OrtSession::OutcomeHook hook, void* ctx) noexcept {
        outcome_hook_ = hook;
        outcome_ctx_ = ctx;
        session_.set_outcome_hook(hook, ctx);
    }
    void set_telemetry_observer(perception::onnx::VisionTelemetryObserver* observer) noexcept {
        telemetry_observer_ = observer;
    }

    [[nodiscard]] Result<ReticleClassification> classify_result(
        const ImageView& bgr_frame, int cx, int cy, double ui_scale = 1.0, double vertical_scale = 1.0) const;

    std::optional<ReticleClassification> classify(
        const ImageView& bgr_frame, int cx, int cy, double ui_scale = 1.0, double vertical_scale = 1.0) const;

    static Image extract_crop_replicate(
        const ImageView& bgr_frame, int cx, int cy, double ui_scale = 1.0, double vertical_scale = 1.0);
    static std::vector<float> preprocess_crop(
        const ImageView& bgr_frame, int cx, int cy, double ui_scale = 1.0, double vertical_scale = 1.0);
    static std::optional<ReticleClassification> decode_logits(const float* logits, std::size_t count);

private:
    Backend backend_ = Backend::BuiltinTiny;
    bool builtin_loaded_ = false;
    int builtin_threads_ = 0;
    OrtSession::OutcomeHook outcome_hook_ = nullptr;
    void* outcome_ctx_ = nullptr;
    perception::onnx::VisionTelemetryObserver* telemetry_observer_ = nullptr;
    OrtSession session_;
};

// ---- 2. 海岸线 + 木码头 3 类语义分割（coastal_seg.onnx, [1,3,192,320] -> [1,3,192,320]） ----

struct CoastalSegResult {
    Image ocean_mask;
    Image pier_mask;
    double ocean_ratio = 0.0;
    double pier_ratio = 0.0;
    double land_ratio = 0.0;
    int src_width = 0;
    int src_height = 0;
    int grid_width = 0;
    int grid_height = 0;
    bool from_onnx = false;
    // 5 类合并轻分割（coastal_unified_seg）直通产物：true 时同步携带浅滩与沙滩掩膜，供上游零二次推理构造场景。
    bool is_unified_5class = false;
    Image shallow_shoal_mask;
    Image beach_sand_mask;
};

class CoastalSegmenterAI {
public:
    static constexpr int kInputW = 320;
    static constexpr int kInputH = 192;

    bool load(const std::filesystem::path& model_path, int intra_threads = 2,
              std::string* err_out = nullptr, InferenceEp ep = InferenceEp::Auto);
    bool load_unified_ncnn(const std::filesystem::path& param_path,
                           const std::filesystem::path& bin_path,
                           int intra_threads = 2,
                           std::string* err_out = nullptr);
    bool load_unified_onnx(const std::filesystem::path& model_path,
                           int intra_threads = 2,
                           std::string* err_out = nullptr,
                           InferenceEp ep = InferenceEp::Auto);

    void reset() noexcept {
        session_.reset();
        unified_.reset();
    }
    [[nodiscard]] bool ready() const noexcept { return unified_.ready() || session_.loaded(); }
    [[nodiscard]] bool is_unified_5class() const noexcept { return unified_.ready(); }
    [[nodiscard]] const CoastalUnifiedSegmenterAI* unified_segmenter() const noexcept {
        return unified_.ready() ? &unified_ : nullptr;
    }
    [[nodiscard]] int intra_threads() const noexcept {
        return unified_.ready() ? unified_.intra_threads() : session_.intra_threads();
    }
    [[nodiscard]] ActiveExecutionProvider active_ep() const noexcept {
        return unified_.ready() ? unified_.active_ep() : session_.active_ep();
    }
    void set_outcome_hook(OrtSession::OutcomeHook hook, void* ctx) noexcept {
        session_.set_outcome_hook(hook, ctx);
        unified_.set_outcome_hook(hook, ctx);
    }
    void set_telemetry_observer(perception::onnx::VisionTelemetryObserver* observer) noexcept {
        telemetry_observer_ = observer;
        unified_.set_telemetry_observer(observer);
    }

    [[nodiscard]] Result<CoastalSegResult> segment_result(
        const ImageView& bgr_frame, int out_w = 320, int out_h = 180,
        double ocean_thr = 0.50, double pier_thr = 0.50) const;

    std::optional<CoastalSegResult> segment(
        const ImageView& bgr_frame, int out_w = 320, int out_h = 180,
        double ocean_thr = 0.50, double pier_thr = 0.50) const;

    static std::vector<float> preprocess_frame(const ImageView& bgr_frame);
    static Image morph_open_cross3(const ImageView& mask);
    static Point map_mask_point_to_source(
        double mask_x, double mask_y, int mask_w, int mask_h, int src_w, int src_h) noexcept;
    static std::optional<CoastalSegResult> postprocess_logits(
        const float* logits, int grid_w, int grid_h, int out_w, int out_h,
        double ocean_thr = 0.50, double pier_thr = 0.50);

private:
    OrtSession session_;
    CoastalUnifiedSegmenterAI unified_;
    perception::onnx::VisionTelemetryObserver* telemetry_observer_ = nullptr;
};

// ---- 2b. 内陆白线 + 内陆水域 + 耕种土路 4 类语义分割（现役唯一主力 inland_seg_v7 480x288） ----

// 归一化内陆白线分割模型选择器：空串与现役 "v7"（及旧配置键 "v6"/"v4"）统一收口为 "v7"，未知值返回空串。
std::string normalize_inland_line_model(std::string_view raw);

struct InlandSegResult {
    Image white_line_mask;       // 上采样至 out_w x out_h 的二值白线掩膜 (0/255，已按水体擦除)
    Image water_mask;            // 上采样至 out_w x out_h 的二值内陆水域掩膜 (0/255)
    Image soil_mask;             // 上采样至 out_w x out_h 的二值耕种土路掩膜 (0/255)
    Image white_line_mask_small; // grid_w x grid_h 网络尺度白线掩膜 (0/255)
    Image water_mask_small;      // grid_w x grid_h 网络尺度水域掩膜 (0/255，已 3x3 开运算)
    Image soil_mask_small;       // grid_w x grid_h 网络尺度耕种土路掩膜 (0/255，已 3x3 开运算)
    double white_line_ratio = 0.0;
    double water_ratio = 0.0;
    double soil_ratio = 0.0;
    double land_ratio = 0.0;
    int white_line_px = 0;
    int water_px = 0;
    int soil_px = 0;
    int num_classes = 4;
    int src_width = 0;
    int src_height = 0;
    int grid_width = 0;
    int grid_height = 0;
    bool from_onnx = false;
};

class InlandSegmenterAI {
public:
    static constexpr int kInputW = 480;
    static constexpr int kInputH = 288;
    static constexpr int kNumClasses = 4;
    static constexpr double kDefaultWhiteLineThr = 0.42;
    static constexpr double kDefaultWaterThr = 0.50;
    static constexpr double kDefaultSoilThr = 0.45;

    explicit InlandSegmenterAI(int default_input_w = kInputW, int default_input_h = kInputH) noexcept
        : default_input_w_(default_input_w > 0 ? default_input_w : kInputW),
          default_input_h_(default_input_h > 0 ? default_input_h : kInputH),
          input_w_(default_input_w_),
          input_h_(default_input_h_) {}

    bool load(const std::filesystem::path& model_path, int intra_threads = 1,
              std::string* err_out = nullptr, InferenceEp ep = InferenceEp::Auto);
    bool load_ncnn(const std::filesystem::path& param_path,
                   const std::filesystem::path& bin_path,
                   int intra_threads = 1,
                   std::string* err_out = nullptr);
    void reset() noexcept {
        session_.reset();
        ncnn_session_.reset();
        input_w_ = default_input_w_;
        input_h_ = default_input_h_;
        mobile_exp_loaded_ = false;
    }
    [[nodiscard]] bool ready() const noexcept { return ncnn_session_.loaded() || session_.loaded(); }
    [[nodiscard]] bool is_mobile_exp_loaded() const noexcept { return mobile_exp_loaded_; }
    void set_mobile_exp_loaded(bool loaded) noexcept { mobile_exp_loaded_ = loaded; }
    [[nodiscard]] int intra_threads() const noexcept {
        return ncnn_session_.loaded() ? ncnn_session_.intra_threads() : session_.intra_threads();
    }
    [[nodiscard]] ActiveExecutionProvider active_ep() const noexcept {
        return ncnn_session_.loaded() ? ncnn_session_.active_ep() : session_.active_ep();
    }
    void set_outcome_hook(OrtSession::OutcomeHook hook, void* ctx) noexcept {
        session_.set_outcome_hook(hook, ctx);
        ncnn_session_.set_outcome_hook(hook, ctx);
    }
    void set_telemetry_observer(perception::onnx::VisionTelemetryObserver* observer) noexcept {
        telemetry_observer_ = observer;
    }
    [[nodiscard]] int input_width() const noexcept { return input_w_; }
    [[nodiscard]] int input_height() const noexcept { return input_h_; }

    [[nodiscard]] Result<InlandSegResult> segment_result(
        const ImageView& bgr_frame, int out_w = 0, int out_h = 0,
        double white_line_thr = kDefaultWhiteLineThr,
        double water_thr = kDefaultWaterThr,
        double soil_thr = kDefaultSoilThr) const;

    std::optional<InlandSegResult> segment(
        const ImageView& bgr_frame, int out_w = 0, int out_h = 0,
        double white_line_thr = kDefaultWhiteLineThr,
        double water_thr = kDefaultWaterThr,
        double soil_thr = kDefaultSoilThr) const;

    static std::vector<float> preprocess_frame(const ImageView& bgr_frame);
    static std::vector<float> preprocess_frame(const ImageView& bgr_frame, int input_w, int input_h);
    static std::optional<InlandSegResult> postprocess_logits(
        const float* logits, int grid_w, int grid_h, int out_w, int out_h,
        double white_line_thr = kDefaultWhiteLineThr,
        double water_thr = kDefaultWaterThr,
        int num_classes = kNumClasses,
        double soil_thr = kDefaultSoilThr);

private:
    OrtSession session_;
    NcnnSession ncnn_session_;
    int default_input_w_ = kInputW;
    int default_input_h_ = kInputH;
    int input_w_ = kInputW;
    int input_h_ = kInputH;
    std::string input_tensor_name_ = "input";
    bool mobile_exp_loaded_ = false;
    perception::onnx::VisionTelemetryObserver* telemetry_observer_ = nullptr;
};

// ---- 2c. 沙滩 + 浅滩 + 深海 4 类语义分割（beach_seg.onnx, [1,3,192,320] -> [1,4,192,320]） ----

inline constexpr std::uint8_t kBeachSegOther = 0;
inline constexpr std::uint8_t kBeachSegDeepOcean = 1;
inline constexpr std::uint8_t kBeachSegShallowShoal = 2;
inline constexpr std::uint8_t kBeachSegBeachSand = 3;

struct BeachSegResult {
    Image class_mask;
    double other_ratio = 0.0;
    double deep_ocean_ratio = 0.0;
    double shallow_shoal_ratio = 0.0;
    double beach_sand_ratio = 0.0;
    int src_width = 0;
    int src_height = 0;
    int grid_width = 0;
    int grid_height = 0;
    bool from_onnx = false;
};

class BeachSegmenterAI {
public:
    static constexpr int kInputW = 320;
    static constexpr int kInputH = 192;
    static constexpr int kNumClasses = 4;

    BeachSegmenterAI() = default;
    BeachSegmenterAI(const BeachSegmenterAI&) = delete;
    BeachSegmenterAI& operator=(const BeachSegmenterAI&) = delete;
    BeachSegmenterAI(BeachSegmenterAI&& other) noexcept;
    BeachSegmenterAI& operator=(BeachSegmenterAI&& other) noexcept;

    bool load(const std::filesystem::path& model_path, int intra_threads = 1,
              std::string* err_out = nullptr, InferenceEp ep = InferenceEp::Auto);
    void reset() noexcept;
    [[nodiscard]] bool ready() const noexcept { return session_.loaded(); }
    [[nodiscard]] int intra_threads() const noexcept { return session_.intra_threads(); }
    [[nodiscard]] ActiveExecutionProvider active_ep() const noexcept { return session_.active_ep(); }
    void set_outcome_hook(OrtSession::OutcomeHook hook, void* ctx) noexcept { session_.set_outcome_hook(hook, ctx); }
    void set_telemetry_observer(perception::onnx::VisionTelemetryObserver* observer) noexcept {
        telemetry_observer_ = observer;
    }
    [[nodiscard]] std::uint64_t inference_count() const noexcept {
        return inference_count_.load(std::memory_order_relaxed);
    }
    void reset_inference_count() const noexcept { inference_count_.store(0u, std::memory_order_relaxed); }

    [[nodiscard]] Result<BeachSegResult> segment_result(
        const ImageView& bgr_frame, int out_w = kInputW, int out_h = kInputH) const;

    std::optional<BeachSegResult> segment(
        const ImageView& bgr_frame, int out_w = kInputW, int out_h = kInputH) const;

    static std::vector<float> preprocess_frame(const ImageView& bgr_frame);
    static std::optional<BeachSegResult> postprocess_logits(
        const float* logits, int grid_w, int grid_h, int out_w = 0, int out_h = 0);

private:
    OrtSession session_;
    mutable std::atomic<std::uint64_t> inference_count_{0};
    perception::onnx::VisionTelemetryObserver* telemetry_observer_ = nullptr;
};

// ---- 3. 鱼影与金鱼 YOLO 检测（兼容旧 2 类 640x384 与 bpp_fishing_v5 6 类 960x640 动态输入） ----

inline constexpr int kBppFishClassSingle = 0;
inline constexpr int kBppFishClassFiveSchool = 1;
inline constexpr int kBppFishClassGolden = 2;
inline constexpr int kBppFishClassBobber = 3;
inline constexpr int kBppFishClassAimSolid = 4;
inline constexpr int kBppFishClassAimDashed = 5;

struct FishDetBox {
    double x1 = 0.0;
    double y1 = 0.0;
    double x2 = 0.0;
    double y2 = 0.0;
    double score = 0.0;
    int class_id = 0;
    bool is_gold = false;
    int raw_class_id = -1;
};

// 方案 A 统一 6 类输出：鱼影/金鱼 + 落水浮漂（class 3）+ 实/虚瞄准落点圈（class 4/5），旧 2 类模型后两项为空。
struct FishAllClassDetections {
    std::vector<FishDetBox> fishes;
    std::vector<FishDetBox> bobbers;
    std::vector<FishDetBox> aim_rings;
    bool is_multiclass_6 = false;
};

struct FishLetterboxMeta {
    int input_w = 640;
    int input_h = 384;
    int resized_w = 0;
    int resized_h = 0;
    int pad_x = 0;
    int pad_y = 0;
    double scale = 1.0;
    int src_w = 0;
    int src_h = 0;
    int roi_x = 0;
    int roi_y = 0;
    int roi_w = 0;
    int roi_h = 0;
};

struct FishRoiPreprocessOptions {
    bool suppress_non_water = true;
    int mask_dilate_small_px = 2;
    double suppress_blend = 0.72;
    int pad_px_720 = 36;
    double min_ocean_ratio = 0.015;
    double min_roi_w_720 = 240.0;
    double min_roi_h_720 = 180.0;
    double max_scale_720 = 0.0;
};

class FishDetectorOnnx {
public:
    static constexpr int kInputW = 640;
    static constexpr int kInputH = 384;

    FishDetectorOnnx() = default;
    FishDetectorOnnx(const FishDetectorOnnx&) = delete;
    FishDetectorOnnx& operator=(const FishDetectorOnnx&) = delete;
    FishDetectorOnnx(FishDetectorOnnx&&) noexcept = default;
    FishDetectorOnnx& operator=(FishDetectorOnnx&&) noexcept = default;

    bool load(const std::filesystem::path& model_path, int intra_threads = 2,
              std::string* err_out = nullptr, InferenceEp ep = InferenceEp::Auto);
    bool load_ncnn(const std::filesystem::path& param_path,
                   const std::filesystem::path& bin_path,
                   int intra_threads = 2,
                   std::string* err_out = nullptr,
                   int expected_w = 480,
                   int expected_h = 288);
    void reset() noexcept {
        session_.reset();
        ncnn_session_.reset();
        lut_controller_.reset();
        input_w_ = kInputW;
        input_h_ = kInputH;
        is_multiclass_6_ = false;
        mobile_exp_loaded_ = false;
    }
    [[nodiscard]] bool ready() const noexcept { return ncnn_session_.loaded() || session_.loaded(); }
    [[nodiscard]] bool is_mobile_exp_loaded() const noexcept { return mobile_exp_loaded_; }
    void set_mobile_exp_loaded(bool loaded) noexcept { mobile_exp_loaded_ = loaded; }
    [[nodiscard]] int input_w() const noexcept { return input_w_; }
    [[nodiscard]] int input_h() const noexcept { return input_h_; }
    [[nodiscard]] bool is_multiclass_6() const noexcept { return is_multiclass_6_; }
    [[nodiscard]] int intra_threads() const noexcept {
        return ncnn_session_.loaded() ? ncnn_session_.intra_threads() : session_.intra_threads();
    }
    [[nodiscard]] ActiveExecutionProvider active_ep() const noexcept {
        return ncnn_session_.loaded() ? ncnn_session_.active_ep() : session_.active_ep();
    }
    void set_outcome_hook(OrtSession::OutcomeHook hook, void* ctx) noexcept {
        session_.set_outcome_hook(hook, ctx);
        ncnn_session_.set_outcome_hook(hook, ctx);
    }
    void set_telemetry_observer(perception::onnx::VisionTelemetryObserver* observer) noexcept {
        telemetry_observer_ = observer;
    }

    void set_lut_config(const FishDetLutConfig& cfg) { lut_controller_.set_config(cfg); }
    FishDetLutConfig lut_config() const { return lut_controller_.config(); }
    void reset_lut_state() { lut_controller_.reset(); }
    const FishDetLutController& lut_controller() const noexcept { return lut_controller_; }

    [[nodiscard]] Result<std::vector<FishDetBox>> detect_result(
        const ImageView& bgr_frame, double conf_fish = 0.20, double conf_gold = 0.26, double nms_iou = 0.45) const;

    std::vector<FishDetBox> detect(
        const ImageView& bgr_frame, double conf_fish = 0.20, double conf_gold = 0.26,
        double nms_iou = 0.45, bool* infer_ok = nullptr) const;

    // 方案 A 全类单次推理：一次前向同步产出鱼影、落水浮漂（bobber）与实/虚瞄准圈（aim_ring_solid/dashed）。
    [[nodiscard]] Result<FishAllClassDetections> detect_all_classes_result(
        const ImageView& bgr_frame, double conf_fish = 0.20, double conf_gold = 0.26,
        double conf_bobber = 0.35, double conf_aim_ring = 0.35, double nms_iou = 0.45) const;

    FishAllClassDetections detect_all_classes(
        const ImageView& bgr_frame, double conf_fish = 0.20, double conf_gold = 0.26,
        double conf_bobber = 0.35, double conf_aim_ring = 0.35, double nms_iou = 0.45,
        bool* infer_ok = nullptr) const;

    [[nodiscard]] Result<std::vector<FishDetBox>> detect_in_roi_result(
        const ImageView& bgr_frame, const Rect& roi_rect,
        double conf_fish = 0.20, double conf_gold = 0.26, double nms_iou = 0.45,
        const ImageView& water_mask_small = {}, const ImageView& pier_mask_small = {},
        const FishRoiPreprocessOptions& opts = FishRoiPreprocessOptions{}) const;

    std::vector<FishDetBox> detect_in_roi(
        const ImageView& bgr_frame, const Rect& roi_rect,
        double conf_fish = 0.20, double conf_gold = 0.26, double nms_iou = 0.45,
        const ImageView& water_mask_small = {}, const ImageView& pier_mask_small = {},
        const FishRoiPreprocessOptions& opts = FishRoiPreprocessOptions{}, bool* infer_ok = nullptr) const;

    std::vector<FishDetBox> detect_with_ocean_mask(
        const ImageView& bgr_frame, const ImageView& ocean_mask_small,
        const ImageView& pier_mask_small = {}, double conf_fish = 0.20, double conf_gold = 0.26,
        double nms_iou = 0.45, bool fallback_full_frame = true,
        const FishRoiPreprocessOptions& opts = FishRoiPreprocessOptions{},
        Rect* out_used_roi = nullptr, bool* infer_ok = nullptr) const;

    static std::optional<Rect> compute_ocean_search_roi(
        const ImageView& ocean_mask_small, int src_w, int src_h,
        const FishRoiPreprocessOptions& opts = FishRoiPreprocessOptions{});

    static std::vector<float> preprocess_letterbox(
        const ImageView& bgr_frame, FishLetterboxMeta* out_meta = nullptr, const FishDetLutTable* lut = nullptr,
        int input_w = kInputW, int input_h = kInputH);
    static std::vector<float> preprocess_letterbox_roi(
        const ImageView& bgr_frame, const Rect& roi_rect, FishLetterboxMeta* out_meta = nullptr,
        const ImageView& water_mask_small = {}, const ImageView& pier_mask_small = {},
        const FishRoiPreprocessOptions& opts = FishRoiPreprocessOptions{}, const FishDetLutTable* lut = nullptr,
        int input_w = kInputW, int input_h = kInputH);
    static FishAllClassDetections decode_all_classes(
        const float* raw_output, const std::vector<int64_t>& out_shape, const FishLetterboxMeta& meta,
        double conf_fish = 0.20, double conf_gold = 0.26, double conf_bobber = 0.35,
        double conf_aim_ring = 0.35, double nms_iou = 0.45);
    static std::vector<FishDetBox> decode_output(
        const float* raw_output, const std::vector<int64_t>& out_shape, const FishLetterboxMeta& meta,
        double conf_fish = 0.20, double conf_gold = 0.26, double nms_iou = 0.45);
    static std::vector<FishDetBox> nms_per_class(std::vector<FishDetBox> candidates, double nms_iou);

private:
    OrtSession session_;
    NcnnSession ncnn_session_;
    mutable FishDetLutController lut_controller_;
    int input_w_ = kInputW;
    int input_h_ = kInputH;
    bool is_multiclass_6_ = false;
    bool mobile_exp_loaded_ = false;
    perception::onnx::VisionTelemetryObserver* telemetry_observer_ = nullptr;
};

// ---- 3b. 赶海 15 类 YOLOv8 检测器（beachcombing_det & beachcombing_det_crop） ----

inline constexpr int kBeachClassShrimp = 0;
inline constexpr int kBeachClassCrab = 1;
inline constexpr int kBeachClassHermitCrab = 2;
inline constexpr int kBeachClassSeaUrchin = 3;
inline constexpr int kBeachClassShell = 4;
inline constexpr int kBeachClassLangoustine = 5;
inline constexpr int kBeachClassLangoustineFront = 6;
inline constexpr int kBeachClassClawedLobster = 7;
inline constexpr int kBeachClassClawedLobsterFront = 8;
inline constexpr int kBeachClassClawedLobsterRaised = 9;
inline constexpr int kBeachClassSpinyLobster = 10;
inline constexpr int kBeachClassUnknown = 11;
inline constexpr int kBeachClassOther = 12;
inline constexpr int kBeachClassFishShadow = 13;
inline constexpr int kBeachClassReefRock = 14;
inline constexpr int kBeachDetectorNumClasses = 15;

const char* beach_class_to_string(int class_id) noexcept;
inline bool is_beach_small_seafood(int class_id) noexcept { return class_id >= 0 && class_id <= 4; }
inline bool is_beach_fleeing_small(int class_id) noexcept { return class_id >= 0 && class_id <= 2; }
inline bool is_beach_langoustine(int class_id) noexcept { return class_id == 5 || class_id == 6; }
inline bool is_beach_clawed_lobster(int class_id) noexcept { return class_id >= 7 && class_id <= 9; }
inline bool is_beach_lobster_warning(int class_id) noexcept { return class_id == 6 || class_id == 9; }
inline bool is_beach_ignored_class(int class_id) noexcept { return class_id >= 10 && class_id <= 13; }

struct BeachDetection {
    int class_id = -1;
    float confidence = 0.0f;
    double x1 = 0.0;
    double y1 = 0.0;
    double x2 = 0.0;
    double y2 = 0.0;
    int warning_class_id = -1;

    double cx() const noexcept { return 0.5 * (x1 + x2); }
    double cy() const noexcept { return 0.5 * (y1 + y2); }
    double width() const noexcept { return (x2 > x1) ? (x2 - x1) : 0.0; }
    double height() const noexcept { return (y2 > y1) ? (y2 - y1) : 0.0; }
    bool has_warning() const noexcept {
        return is_beach_lobster_warning(warning_class_id) || is_beach_lobster_warning(class_id);
    }
};

struct BeachLetterboxMeta {
    int input_w = 960;
    int input_h = 544;
    int resized_w = 0;
    int resized_h = 0;
    int pad_x = 0;
    int pad_y = 0;
    double scale = 1.0;
    int src_w = 0;
    int src_h = 0;
    int offset_x = 0;
    int offset_y = 0;
    int clip_w = 0;
    int clip_h = 0;
};

struct BeachRoiPreprocessOptions {
    int pad_px_720 = 40;              // 按 720p 短边比例外扩 Tight-ROI，保留边缘龙虾钳与半出框小目标
    double min_pickup_ratio = 0.008;  // 有效沙滩+浅滩占比低于 0.8% 视为无拾取区，直接跳过 beach_det
    double min_roi_w_720 = 280.0;     // 最小搜索宽（防止单点噪声掩膜过度裁剪）
    double min_roi_h_720 = 200.0;     // 最小搜索高
    double max_scale_960 = 1.25;      // 基准 960 输入宽下的缩放上限：实际 max_scale <= 1.25 * (input_w / 960.0)
};

class BeachDetectorAI {
public:
    static constexpr int kDefaultFullW = 960;
    static constexpr int kDefaultFullH = 544;
    static constexpr int kDefaultCropInputW = 384;
    static constexpr int kDefaultCropInputH = 384;
    static constexpr int kDefaultCropSize = 512;
    static constexpr int kNumClasses = kBeachDetectorNumClasses;
    static constexpr float kDefaultConf = 0.25f;
    static constexpr float kDefaultNmsIou = 0.45f;

    explicit BeachDetectorAI(int default_input_w = kDefaultFullW, int default_input_h = kDefaultFullH) noexcept;

    bool load(const std::filesystem::path& model_path, int intra_threads = 1,
              std::string* err_out = nullptr, InferenceEp ep = InferenceEp::Auto);
    void reset() noexcept;
    [[nodiscard]] bool ready() const noexcept { return session_.loaded(); }
    [[nodiscard]] int intra_threads() const noexcept { return session_.intra_threads(); }
    [[nodiscard]] ActiveExecutionProvider active_ep() const noexcept { return session_.active_ep(); }
    void set_outcome_hook(OrtSession::OutcomeHook hook, void* ctx) noexcept { session_.set_outcome_hook(hook, ctx); }
    void set_telemetry_observer(perception::onnx::VisionTelemetryObserver* observer,
                                perception::onnx::ModelId model_id) noexcept {
        telemetry_observer_ = observer;
        telemetry_model_id_ = model_id;
    }
    [[nodiscard]] int input_width() const noexcept { return input_w_; }
    [[nodiscard]] int input_height() const noexcept { return input_h_; }

    [[nodiscard]] Result<std::vector<BeachDetection>> detect_result(
        const ImageView& bgr_frame, float conf = kDefaultConf, float nms_iou = kDefaultNmsIou) const;

    std::vector<BeachDetection> detect(
        const ImageView& bgr_frame, float conf = kDefaultConf, float nms_iou = kDefaultNmsIou) const;

    [[nodiscard]] Result<std::vector<BeachDetection>> detect_in_roi_result(
        const ImageView& bgr_frame,
        const Rect& roi_rect,
        float conf = kDefaultConf,
        float nms_iou = kDefaultNmsIou,
        const BeachRoiPreprocessOptions& opts = BeachRoiPreprocessOptions{}) const;

    std::vector<BeachDetection> detect_in_roi(
        const ImageView& bgr_frame,
        const Rect& roi_rect,
        float conf = kDefaultConf,
        float nms_iou = kDefaultNmsIou,
        const BeachRoiPreprocessOptions& opts = BeachRoiPreprocessOptions{}) const;

    [[nodiscard]] Result<std::vector<BeachDetection>> detect_crop_result(
        const ImageView& bgr_frame, Point center_xy, int crop_size = kDefaultCropSize,
        float conf = kDefaultConf, float nms_iou = kDefaultNmsIou) const;

    std::vector<BeachDetection> detect_crop(
        const ImageView& bgr_frame, Point center_xy, int crop_size = kDefaultCropSize,
        float conf = kDefaultConf, float nms_iou = kDefaultNmsIou) const;

    static std::optional<Rect> compute_pickup_search_roi(
        const ImageView& sand_mask_small,
        const ImageView& shoal_mask_small,
        int src_w,
        int src_h,
        const BeachRoiPreprocessOptions& opts = BeachRoiPreprocessOptions{},
        double* out_pickup_ratio = nullptr);
    static double compute_roi_max_scale(
        int frame_w,
        int frame_h,
        int input_w,
        const BeachRoiPreprocessOptions& opts = BeachRoiPreprocessOptions{}) noexcept;
    static std::vector<float> preprocess_letterbox_roi(
        const ImageView& bgr_frame,
        const Rect& roi_rect,
        int input_w,
        int input_h,
        BeachLetterboxMeta* out_meta = nullptr,
        const BeachRoiPreprocessOptions& opts = BeachRoiPreprocessOptions{});
    static Rect compute_crop_rect(int frame_w, int frame_h, Point center_xy, int crop_size = kDefaultCropSize) noexcept;
    static std::vector<float> letterbox_bgr(
        const ImageView& bgr_frame, int input_w, int input_h, BeachLetterboxMeta* out_meta = nullptr,
        int offset_x = 0, int offset_y = 0, int clip_w = 0, int clip_h = 0);
    static std::vector<BeachDetection> decode_yolo15(
        const float* raw_output, const std::vector<int64_t>& out_shape, const BeachLetterboxMeta& meta,
        float conf = kDefaultConf, float nms_iou = kDefaultNmsIou);
    static std::vector<BeachDetection> nms_per_class(std::vector<BeachDetection> candidates, float nms_iou);

private:
    OrtSession session_;
    int default_input_w_ = kDefaultFullW;
    int default_input_h_ = kDefaultFullH;
    int input_w_ = kDefaultFullW;
    int input_h_ = kDefaultFullH;
    perception::onnx::VisionTelemetryObserver* telemetry_observer_ = nullptr;
    perception::onnx::ModelId telemetry_model_id_ = static_cast<perception::onnx::ModelId>(5);
};

} // namespace petit
