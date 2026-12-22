#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/error.hpp"
#include "petit/fish_det_lut.hpp"
#include "petit/image.hpp"
#include "petit/ort_session.hpp"
#include "petit/perception/onnx/chop_tile_segmenter.hpp"
#include "petit/perception/onnx/chop_viewgen_ai.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/types.hpp"

namespace petit {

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
    static constexpr int kInputSize = 96;
    static constexpr int kBaseCropW = 192;
    static constexpr int kBaseCropH = 144;

    bool load(const std::filesystem::path& model_path,
              int intra_threads = 2,
              std::string* err_out = nullptr,
              InferenceEp ep = InferenceEp::Auto);
    void reset() noexcept { session_.reset(); }
    [[nodiscard]] bool ready() const noexcept { return session_.loaded(); }
    [[nodiscard]] int intra_threads() const noexcept { return session_.intra_threads(); }
    [[nodiscard]] ActiveExecutionProvider active_ep() const noexcept { return session_.active_ep(); }
    void set_outcome_hook(OrtSession::OutcomeHook hook, void* ctx) noexcept { session_.set_outcome_hook(hook, ctx); }

    [[nodiscard]] Result<ReticleClassification> classify_result(const ImageView& bgr_frame,
                                                                int cx,
                                                                int cy,
                                                                double ui_scale = 1.0,
                                                                double vertical_scale = 1.0) const;

    std::optional<ReticleClassification> classify(const ImageView& bgr_frame,
                                                  int cx,
                                                  int cy,
                                                  double ui_scale = 1.0,
                                                  double vertical_scale = 1.0) const;

    static Image extract_crop_replicate(const ImageView& bgr_frame,
                                        int cx,
                                        int cy,
                                        double ui_scale = 1.0,
                                        double vertical_scale = 1.0);
    static std::vector<float> preprocess_crop(const ImageView& bgr_frame,
                                              int cx,
                                              int cy,
                                              double ui_scale = 1.0,
                                              double vertical_scale = 1.0);
    static std::optional<ReticleClassification> decode_logits(const float* logits, std::size_t count);

private:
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
};

class CoastalSegmenterAI {
public:
    static constexpr int kInputW = 320;
    static constexpr int kInputH = 192;

    bool load(const std::filesystem::path& model_path,
              int intra_threads = 2,
              std::string* err_out = nullptr,
              InferenceEp ep = InferenceEp::Auto);
    void reset() noexcept { session_.reset(); }
    [[nodiscard]] bool ready() const noexcept { return session_.loaded(); }
    [[nodiscard]] int intra_threads() const noexcept { return session_.intra_threads(); }
    [[nodiscard]] ActiveExecutionProvider active_ep() const noexcept { return session_.active_ep(); }
    void set_outcome_hook(OrtSession::OutcomeHook hook, void* ctx) noexcept { session_.set_outcome_hook(hook, ctx); }

    [[nodiscard]] Result<CoastalSegResult> segment_result(const ImageView& bgr_frame,
                                                          int out_w = 320,
                                                          int out_h = 180,
                                                          double ocean_thr = 0.50,
                                                          double pier_thr = 0.50) const;

    std::optional<CoastalSegResult> segment(const ImageView& bgr_frame,
                                            int out_w = 320,
                                            int out_h = 180,
                                            double ocean_thr = 0.50,
                                            double pier_thr = 0.50) const;

    static std::vector<float> preprocess_frame(const ImageView& bgr_frame);
    static Image morph_open_cross3(const ImageView& mask);
    static Point map_mask_point_to_source(double mask_x,
                                          double mask_y,
                                          int mask_w,
                                          int mask_h,
                                          int src_w,
                                          int src_h) noexcept;
    static std::optional<CoastalSegResult> postprocess_logits(const float* logits,
                                                              int grid_w,
                                                              int grid_h,
                                                              int out_w,
                                                              int out_h,
                                                              double ocean_thr = 0.50,
                                                              double pier_thr = 0.50);

private:
    OrtSession session_;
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

    bool load(const std::filesystem::path& model_path,
              int intra_threads = 1,
              std::string* err_out = nullptr,
              InferenceEp ep = InferenceEp::Auto);
    void reset() noexcept {
        session_.reset();
        input_w_ = default_input_w_;
        input_h_ = default_input_h_;
    }
    [[nodiscard]] bool ready() const noexcept { return session_.loaded(); }
    [[nodiscard]] int intra_threads() const noexcept { return session_.intra_threads(); }
    [[nodiscard]] ActiveExecutionProvider active_ep() const noexcept { return session_.active_ep(); }
    void set_outcome_hook(OrtSession::OutcomeHook hook, void* ctx) noexcept { session_.set_outcome_hook(hook, ctx); }
    [[nodiscard]] int input_width() const noexcept { return input_w_; }
    [[nodiscard]] int input_height() const noexcept { return input_h_; }

    [[nodiscard]] Result<InlandSegResult> segment_result(const ImageView& bgr_frame,
                                                         int out_w = 0,
                                                         int out_h = 0,
                                                         double white_line_thr = kDefaultWhiteLineThr,
                                                         double water_thr = kDefaultWaterThr,
                                                         double soil_thr = kDefaultSoilThr) const;

    std::optional<InlandSegResult> segment(const ImageView& bgr_frame,
                                           int out_w = 0,
                                           int out_h = 0,
                                           double white_line_thr = kDefaultWhiteLineThr,
                                           double water_thr = kDefaultWaterThr,
                                           double soil_thr = kDefaultSoilThr) const;

    static std::vector<float> preprocess_frame(const ImageView& bgr_frame);
    static std::vector<float> preprocess_frame(const ImageView& bgr_frame, int input_w, int input_h);
    static std::optional<InlandSegResult> postprocess_logits(const float* logits,
                                                             int grid_w,
                                                             int grid_h,
                                                             int out_w,
                                                             int out_h,
                                                             double white_line_thr = kDefaultWhiteLineThr,
                                                             double water_thr = kDefaultWaterThr,
                                                             int num_classes = kNumClasses,
                                                             double soil_thr = kDefaultSoilThr);

private:
    OrtSession session_;
    int default_input_w_ = kInputW;
    int default_input_h_ = kInputH;
    int input_w_ = kInputW;
    int input_h_ = kInputH;
    std::string input_tensor_name_ = "input";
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

    bool load(const std::filesystem::path& model_path,
              int intra_threads = 1,
              std::string* err_out = nullptr,
              InferenceEp ep = InferenceEp::Auto);
    void reset() noexcept;
    [[nodiscard]] bool ready() const noexcept { return session_.loaded(); }
    [[nodiscard]] int intra_threads() const noexcept { return session_.intra_threads(); }
    [[nodiscard]] ActiveExecutionProvider active_ep() const noexcept { return session_.active_ep(); }
    void set_outcome_hook(OrtSession::OutcomeHook hook, void* ctx) noexcept { session_.set_outcome_hook(hook, ctx); }
    [[nodiscard]] std::uint64_t inference_count() const noexcept {
        return inference_count_.load(std::memory_order_relaxed);
    }
    void reset_inference_count() const noexcept { inference_count_.store(0u, std::memory_order_relaxed); }

    [[nodiscard]] Result<BeachSegResult> segment_result(const ImageView& bgr_frame,
                                                        int out_w = kInputW,
                                                        int out_h = kInputH) const;

    std::optional<BeachSegResult> segment(const ImageView& bgr_frame,
                                          int out_w = kInputW,
                                          int out_h = kInputH) const;

    static std::vector<float> preprocess_frame(const ImageView& bgr_frame);
    static std::optional<BeachSegResult> postprocess_logits(const float* logits,
                                                            int grid_w,
                                                            int grid_h,
                                                            int out_w = 0,
                                                            int out_h = 0);

private:
    OrtSession session_;
    mutable std::atomic<std::uint64_t> inference_count_{0};
};

// ---- 3. 鱼影与金鱼 2 类 YOLOv8n 检测（fish_det.onnx, [1,3,384,640] -> [1,6,5040]） ----

struct FishDetBox {
    double x1 = 0.0;
    double y1 = 0.0;
    double x2 = 0.0;
    double y2 = 0.0;
    double score = 0.0;
    int class_id = 0;
    bool is_gold = false;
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

    bool load(const std::filesystem::path& model_path,
              int intra_threads = 2,
              std::string* err_out = nullptr,
              InferenceEp ep = InferenceEp::Auto);
    void reset() noexcept {
        session_.reset();
        lut_controller_.reset();
    }
    [[nodiscard]] bool ready() const noexcept { return session_.loaded(); }
    [[nodiscard]] int intra_threads() const noexcept { return session_.intra_threads(); }
    [[nodiscard]] ActiveExecutionProvider active_ep() const noexcept { return session_.active_ep(); }
    void set_outcome_hook(OrtSession::OutcomeHook hook, void* ctx) noexcept { session_.set_outcome_hook(hook, ctx); }

    void set_lut_config(const FishDetLutConfig& cfg) { lut_controller_.set_config(cfg); }
    FishDetLutConfig lut_config() const { return lut_controller_.config(); }
    void reset_lut_state() { lut_controller_.reset(); }
    const FishDetLutController& lut_controller() const noexcept { return lut_controller_; }

    [[nodiscard]] Result<std::vector<FishDetBox>> detect_result(const ImageView& bgr_frame,
                                                                double conf_fish = 0.20,
                                                                double conf_gold = 0.26,
                                                                double nms_iou = 0.45) const;

    std::vector<FishDetBox> detect(const ImageView& bgr_frame,
                                   double conf_fish = 0.20,
                                   double conf_gold = 0.26,
                                   double nms_iou = 0.45,
                                   bool* infer_ok = nullptr) const;

    [[nodiscard]] Result<std::vector<FishDetBox>> detect_in_roi_result(
        const ImageView& bgr_frame,
        const Rect& roi_rect,
        double conf_fish = 0.20,
        double conf_gold = 0.26,
        double nms_iou = 0.45,
        const ImageView& water_mask_small = {},
        const ImageView& pier_mask_small = {},
        const FishRoiPreprocessOptions& opts = FishRoiPreprocessOptions{}) const;

    std::vector<FishDetBox> detect_in_roi(const ImageView& bgr_frame,
                                          const Rect& roi_rect,
                                          double conf_fish = 0.20,
                                          double conf_gold = 0.26,
                                          double nms_iou = 0.45,
                                          const ImageView& water_mask_small = {},
                                          const ImageView& pier_mask_small = {},
                                          const FishRoiPreprocessOptions& opts = FishRoiPreprocessOptions{},
                                          bool* infer_ok = nullptr) const;

    std::vector<FishDetBox> detect_with_ocean_mask(
        const ImageView& bgr_frame,
        const ImageView& ocean_mask_small,
        const ImageView& pier_mask_small = {},
        double conf_fish = 0.20,
        double conf_gold = 0.26,
        double nms_iou = 0.45,
        bool fallback_full_frame = true,
        const FishRoiPreprocessOptions& opts = FishRoiPreprocessOptions{},
        Rect* out_used_roi = nullptr,
        bool* infer_ok = nullptr) const;

    static std::optional<Rect> compute_ocean_search_roi(
        const ImageView& ocean_mask_small,
        int src_w,
        int src_h,
        const FishRoiPreprocessOptions& opts = FishRoiPreprocessOptions{});

    static std::vector<float> preprocess_letterbox(const ImageView& bgr_frame,
                                                   FishLetterboxMeta* out_meta = nullptr,
                                                   const FishDetLutTable* lut = nullptr);
    static std::vector<float> preprocess_letterbox_roi(
        const ImageView& bgr_frame,
        const Rect& roi_rect,
        FishLetterboxMeta* out_meta = nullptr,
        const ImageView& water_mask_small = {},
        const ImageView& pier_mask_small = {},
        const FishRoiPreprocessOptions& opts = FishRoiPreprocessOptions{},
        const FishDetLutTable* lut = nullptr);
    static std::vector<FishDetBox> decode_output(const float* raw_output,
                                                 const std::vector<int64_t>& out_shape,
                                                 const FishLetterboxMeta& meta,
                                                 double conf_fish = 0.20,
                                                 double conf_gold = 0.26,
                                                 double nms_iou = 0.45);
    static std::vector<FishDetBox> nms_per_class(std::vector<FishDetBox> candidates, double nms_iou);

private:
    OrtSession session_;
    mutable FishDetLutController lut_controller_;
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

    explicit BeachDetectorAI(int default_input_w = kDefaultFullW,
                             int default_input_h = kDefaultFullH) noexcept;

    bool load(const std::filesystem::path& model_path,
              int intra_threads = 1,
              std::string* err_out = nullptr,
              InferenceEp ep = InferenceEp::Auto);
    void reset() noexcept;
    [[nodiscard]] bool ready() const noexcept { return session_.loaded(); }
    [[nodiscard]] int intra_threads() const noexcept { return session_.intra_threads(); }
    [[nodiscard]] ActiveExecutionProvider active_ep() const noexcept { return session_.active_ep(); }
    void set_outcome_hook(OrtSession::OutcomeHook hook, void* ctx) noexcept { session_.set_outcome_hook(hook, ctx); }
    [[nodiscard]] int input_width() const noexcept { return input_w_; }
    [[nodiscard]] int input_height() const noexcept { return input_h_; }

    [[nodiscard]] Result<std::vector<BeachDetection>> detect_result(const ImageView& bgr_frame,
                                                                    float conf = kDefaultConf,
                                                                    float nms_iou = kDefaultNmsIou) const;

    std::vector<BeachDetection> detect(const ImageView& bgr_frame,
                                       float conf = kDefaultConf,
                                       float nms_iou = kDefaultNmsIou) const;

    [[nodiscard]] Result<std::vector<BeachDetection>> detect_crop_result(const ImageView& bgr_frame,
                                                                         Point center_xy,
                                                                         int crop_size = kDefaultCropSize,
                                                                         float conf = kDefaultConf,
                                                                         float nms_iou = kDefaultNmsIou) const;

    std::vector<BeachDetection> detect_crop(const ImageView& bgr_frame,
                                            Point center_xy,
                                            int crop_size = kDefaultCropSize,
                                            float conf = kDefaultConf,
                                            float nms_iou = kDefaultNmsIou) const;

    static Rect compute_crop_rect(int frame_w,
                                  int frame_h,
                                  Point center_xy,
                                  int crop_size = kDefaultCropSize) noexcept;
    static std::vector<float> letterbox_bgr(const ImageView& bgr_frame,
                                            int input_w,
                                            int input_h,
                                            BeachLetterboxMeta* out_meta = nullptr,
                                            int offset_x = 0,
                                            int offset_y = 0,
                                            int clip_w = 0,
                                            int clip_h = 0);
    static std::vector<BeachDetection> decode_yolo15(const float* raw_output,
                                                     const std::vector<int64_t>& out_shape,
                                                     const BeachLetterboxMeta& meta,
                                                     float conf = kDefaultConf,
                                                     float nms_iou = kDefaultNmsIou);
    static std::vector<BeachDetection> nms_per_class(std::vector<BeachDetection> candidates, float nms_iou);

private:
    OrtSession session_;
    int default_input_w_ = kDefaultFullW;
    int default_input_h_ = kDefaultFullH;
    int input_w_ = kDefaultFullW;
    int input_h_ = kDefaultFullH;
};

// ---- 4. 模型精度变体解析与 CoastalAiBundle（底层统一委托 ModelRegistry 管理 9 模型） ----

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
    bool enable_beach_seg = true;
    bool load_beachcombing_detectors = true;
    bool lazy_load = false;
    double idle_ttl_s = 120.0;
    bool auto_touch_on_inference = false;
    std::filesystem::path nnapi_cache_path;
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
    double last_probe_ms = 0.0;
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

    CoastalAiBundle();
    ~CoastalAiBundle();
    CoastalAiBundle(const CoastalAiBundle&) = delete;
    CoastalAiBundle& operator=(const CoastalAiBundle&) = delete;

    // 仅记录配置与预算、零启动加载（供生产按需懒加载与空闲释放使用）。
    void configure_lazy(const ResourceResolver& resolver, const CoastalAiLoadOptions& opts);

    bool load_from_resolver(const ResourceResolver& resolver, int intra_threads = 2);

    // 生产与测试统一加载入口（强制 <=50% CPU 核数硬上限、变体回退与 NNAPI/XNNPACK 策略；lazy_load=true 时仅配置）。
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
    const CoastalAiLoadReport& load_report() const noexcept { return load_report_; }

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
