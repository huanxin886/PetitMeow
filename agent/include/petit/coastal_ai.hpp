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

#include "petit/fish_det_lut.hpp"
#include "petit/image.hpp"
#include "petit/ort_session.hpp"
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
              std::string* err_out = nullptr);
    void reset() noexcept { session_.reset(); }
    bool ready() const noexcept { return session_.loaded(); }
    int intra_threads() const noexcept { return session_.intra_threads(); }

    std::optional<ReticleClassification> classify(const ImageView& bgr_frame,
                                                  int cx,
                                                  int cy,
                                                  double ui_scale = 1.0,
                                                  double vertical_scale = 1.0) const;

    // 离线预处理与后处理辅助函数（零 ORT 依赖，便于纯 CPU 单测验证）。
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
    double land_ratio = 0.0; // class 0 非海非栈桥陆地占比，用于核验 3 类语义互补完备性
    int src_width = 0;       // 输入原图尺寸，便于掩膜坐标缩放回原图空间
    int src_height = 0;
    int grid_width = 0;      // 模型推理网格尺寸（默认 320x192）
    int grid_height = 0;
    bool from_onnx = false;
};

class CoastalSegmenterAI {
public:
    static constexpr int kInputW = 320;
    static constexpr int kInputH = 192;

    bool load(const std::filesystem::path& model_path,
              int intra_threads = 2,
              std::string* err_out = nullptr);
    void reset() noexcept { session_.reset(); }
    bool ready() const noexcept { return session_.loaded(); }
    int intra_threads() const noexcept { return session_.intra_threads(); }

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

// ---- 2b. 内陆白线 + 内陆水域 + 耕种土路语义分割（默认 v7 4 类多光照 480x288，保留 v6 480x288 与 v4 3 类 320x192 可选） ----
// 通道语义：0 = background, 1 = white_line (p1 >= 0.42, 严禁开运算), 2 = inland_water (p2 >= 0.50, 3x3 椭圆开运算),
//          3 = tilled_soil (p3 >= 0.45, 3x3 椭圆开运算并按 water_mask 擦除；兼容旧 3 类模型输出)。

struct InlandLineModelSpec {
    std::string_view version;    // "v7" | "v6" | "v4"
    const char* model_id;        // "inland_seg_v7" | "inland_seg" | "inland_seg_v4"
    std::string_view stem;       // "inland_seg_v7" | "inland_seg" | "inland_seg_v4"
    int input_w = 480;
    int input_h = 288;
    bool is_v4_classic = false;
};

// 归一化内陆白线分割模型选择器：空串与 "v7" 返回 "v7"，支持 "v6"/"v4"，未知值返回空串。
std::string normalize_inland_line_model(std::string_view raw);
// 根据版本键返回对应模型规格（非法或空值默认返回 v7）。
InlandLineModelSpec inland_line_model_spec(std::string_view version) noexcept;

struct InlandSegResult {
    Image white_line_mask;       // 上采样至 out_w x out_h 的二值白线掩膜 (0/255，已按水体擦除)
    Image water_mask;            // 上采样至 out_w x out_h 的二值内陆水域掩膜 (0/255)
    Image soil_mask;             // 上采样至 out_w x out_h 的二值耕种土路掩膜 (0/255，3 类模型为空)
    Image white_line_mask_small; // grid_w x grid_h 网络尺度白线掩膜 (0/255)
    Image water_mask_small;      // grid_w x grid_h 网络尺度水域掩膜 (0/255，已 3x3 开运算)
    Image soil_mask_small;       // grid_w x grid_h 网络尺度耕种土路掩膜 (0/255，已 3x3 开运算)
    double white_line_ratio = 0.0;
    double water_ratio = 0.0;
    double soil_ratio = 0.0;
    double land_ratio = 0.0;
    int white_line_px = 0;       // out_w x out_h 尺度白线非零像素数
    int water_px = 0;            // out_w x out_h 尺度水域非零像素数
    int soil_px = 0;             // out_w x out_h 尺度耕种土路非零像素数
    int num_classes = 4;         // 模型输出通道数（3 或 4）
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
    static constexpr int kV4InputW = 320;
    static constexpr int kV4InputH = 192;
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
              std::string* err_out = nullptr);
    void reset() noexcept {
        session_.reset();
        input_w_ = default_input_w_;
        input_h_ = default_input_h_;
    }
    bool ready() const noexcept { return session_.loaded(); }
    int intra_threads() const noexcept { return session_.intra_threads(); }
    int input_width() const noexcept { return input_w_; }
    int input_height() const noexcept { return input_h_; }

    // out_w/out_h <= 0 时自动使用原图 bgr_frame 尺寸，并保留模型网格尺寸（v6: 480x288 / v4: 320x192）小图掩膜。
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
// 通道语义：0=SEG_OTHER, 1=SEG_DEEP_OCEAN, 2=SEG_SHALLOW_SHOAL, 3=SEG_BEACH_SAND（直接 argmax，不做强制开运算）。
// ImageNet Sub/Div 已内置于模型首层，严禁重复减均值除方差。

inline constexpr std::uint8_t kBeachSegOther = 0;
inline constexpr std::uint8_t kBeachSegDeepOcean = 1;
inline constexpr std::uint8_t kBeachSegShallowShoal = 2;
inline constexpr std::uint8_t kBeachSegBeachSand = 3;

struct BeachSegResult {
    Image class_mask; // Gray8 out_w x out_h（默认 320x192），像素值 0/1/2/3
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
              std::string* err_out = nullptr);
    void reset() noexcept;
    bool ready() const noexcept { return session_.loaded(); }
    int intra_threads() const noexcept { return session_.intra_threads(); }
    // 已实际触发 ORT 推理次数（用于验证开阔深海快路跳过零额外开销）。
    std::uint64_t inference_count() const noexcept { return inference_count_.load(std::memory_order_relaxed); }
    void reset_inference_count() const noexcept { inference_count_.store(0u, std::memory_order_relaxed); }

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
    // ROI 裁剪元信息（roi_w/roi_h <= 0 表示整帧，保持既有初始化 100% 向后兼容）。
    int roi_x = 0;
    int roi_y = 0;
    int roi_w = 0;
    int roi_h = 0;
};

struct FishRoiPreprocessOptions {
    bool suppress_non_water = true;
    // 320x180 网格外扩 2px（720p 约 8px），保护贴近浅蓝水线过渡带的真鱼影不被抹除。
    int mask_dilate_small_px = 2;
    // 非水域与木码头像素柔和混合向 YOLOv8 letterbox 中性灰 (114)，消除岸边暗斑且不引入黑边伪影。
    double suppress_blend = 0.72;
    int pad_px_720 = 36;
    double min_ocean_ratio = 0.015;
    double min_roi_w_720 = 240.0;
    double min_roi_h_720 = 180.0;
    // 720p 等效缩放倍率上限（<=0 表示不限；生产海面 ROI / 瞄准局部裁窗建议 0.62~0.72，
    // 防止 300x300 小窗被过度放大 2.5x 超出 YOLOv8n 鱼影训练尺度分布而掉检）。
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
              std::string* err_out = nullptr);
    void reset() noexcept {
        session_.reset();
        try {
            lut_controller_.reset();
        } catch (...) {
        }
    }
    bool ready() const noexcept { return session_.loaded(); }
    int intra_threads() const noexcept { return session_.intra_threads(); }

    void set_lut_config(const FishDetLutConfig& cfg) { lut_controller_.set_config(cfg); }
    FishDetLutConfig lut_config() const { return lut_controller_.config(); }
    void reset_lut_state() { lut_controller_.reset(); }
    const FishDetLutController& lut_controller() const noexcept { return lut_controller_; }

    std::vector<FishDetBox> detect(const ImageView& bgr_frame,
                                   double conf_fish = 0.20,
                                   double conf_gold = 0.26,
                                   double nms_iou = 0.45,
                                   bool* infer_ok = nullptr) const;

    // 紧致 ROI / 局部裁窗鱼影检测：在 roi_rect 内可选施加非水域与木码头低开销灰化抑制，
    // 再 letterbox 至 384x640 推理，并将检测框精确映射回原图坐标系。
    std::vector<FishDetBox> detect_in_roi(const ImageView& bgr_frame,
                                          const Rect& roi_rect,
                                          double conf_fish = 0.20,
                                          double conf_gold = 0.26,
                                          double nms_iou = 0.45,
                                          const ImageView& water_mask_small = {},
                                          const ImageView& pier_mask_small = {},
                                          const FishRoiPreprocessOptions& opts = FishRoiPreprocessOptions{},
                                          bool* infer_ok = nullptr) const;

    // 基于海面掩膜自动计算外扩安全边距的紧致外接框并检测；无海面或极小海面且 fallback_full_frame=true 时退回全图兜底。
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

// ---- 3b. 赶海 15 类 YOLOv8 检测器（beachcombing_det.onnx [1,3,544,960] & beachcombing_det_crop.onnx [1,3,384,384]） ----
// 输出 [1, 19, N] (4 box + 15 cls)，输入尺寸在 load() 时由 ORT 会话动态读取，共用 letterbox(114) + RGB/255 + YOLO15 解码。

inline constexpr int kBeachClassShrimp = 0;               // 虾 / shrimp
inline constexpr int kBeachClassCrab = 1;                 // 蟹 / crab
inline constexpr int kBeachClassHermitCrab = 2;           // 寄居蟹 / hermit_crab
inline constexpr int kBeachClassSeaUrchin = 3;            // 海胆 / sea_urchin
inline constexpr int kBeachClassShell = 4;                // 贝壳 / shell
inline constexpr int kBeachClassLangoustine = 5;          // 海螯虾 / langoustine
inline constexpr int kBeachClassLangoustineFront = 6;     // 海螯虾正面 / langoustine_front (LOBSTER_WARNINGS)
inline constexpr int kBeachClassClawedLobster = 7;        // 螯龙虾 / clawed_lobster
inline constexpr int kBeachClassClawedLobsterFront = 8;   // 螯龙虾正面 / clawed_lobster_front
inline constexpr int kBeachClassClawedLobsterRaised = 9;  // 螯龙虾举钳 / clawed_lobster_raised (LOBSTER_WARNINGS)
inline constexpr int kBeachClassSpinyLobster = 10;        // 龙虾 / spiny_lobster (Ignored)
inline constexpr int kBeachClassUnknown = 11;             // 未知 / unknown (Ignored)
inline constexpr int kBeachClassOther = 12;               // 其他 / other (Ignored)
inline constexpr int kBeachClassFishShadow = 13;          // 鱼影 / fish_shadow (Non-beachcombing)
inline constexpr int kBeachClassReefRock = 14;            // 礁岩 / reef_rock (擦除 deep_ocean 4px)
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
    int offset_x = 0; // detect_crop 左上角 cx0，解码坐标回加
    int offset_y = 0; // detect_crop 左上角 cy0
    int clip_w = 0;   // 原图全尺寸宽（<=0 时默认 offset_x + src_w）
    int clip_h = 0;   // 原图全尺寸高（<=0 时默认 offset_y + src_h）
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
              std::string* err_out = nullptr);
    void reset() noexcept;
    bool ready() const noexcept { return session_.loaded(); }
    int intra_threads() const noexcept { return session_.intra_threads(); }
    int input_width() const noexcept { return input_w_; }
    int input_height() const noexcept { return input_h_; }

    std::vector<BeachDetection> detect(const ImageView& bgr_frame,
                                       float conf = kDefaultConf,
                                       float nms_iou = kDefaultNmsIou) const;

    // Tracking-by-Crop 局部复核：围绕 center_xy 裁切 side=clamp(crop_size, 128, min(w,h)) 方形窗口推理，坐标回加 (cx0, cy0)。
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

// ---- 4. 模型精度变体解析、受控预算加载与自适应并发/串行推理辅助（单模型独立加载，缺失时优雅回退纯视觉） ----

struct ResolvedModelVariant {
    std::filesystem::path path;
    std::string rel_path;
    std::string filename;
    ModelPrecision requested = ModelPrecision::Auto;
    ModelPrecision resolved = ModelPrecision::Auto;
    bool fell_back = false;
    std::string fallback_reason;
};

// 按统一命名优先级解析模型精度变体（overrides > overlay > resource > fallback）：
// - fp32/auto: <stem>.onnx > <stem>_fp32.onnx
// - fp16     : <stem>_fp16.onnx > <stem>_fp16_weights.onnx
// - int8     : <stem>_int8.onnx > <stem>_int8_qdq_balanced.onnx > <stem>_int8_qdq_hiacc.onnx
//              > <stem>_int8_qdq_fast.onnx > 其余 <stem>_int8*.onnx（字典序第一）
// 对候选文件执行大小与 ONNX ModelProto 头校验；缺失或损坏时自动回退默认 <stem>.onnx 并标记 fell_back=true。
ResolvedModelVariant resolve_model_variant(const ResourceResolver& resolver,
                                           std::string_view dir,
                                           std::string_view stem,
                                           std::string_view precision_pref);

// 支持兼容旧目录列表的模型精度变体解析（先查 primary_dir，再按顺序查 fallback_dirs，保持三层目录优先级）。
ResolvedModelVariant resolve_model_variant(const ResourceResolver& resolver,
                                           std::string_view primary_dir,
                                           const std::vector<std::string_view>& fallback_dirs,
                                           std::string_view stem,
                                           std::string_view precision_pref);

struct CoastalAiLoadOptions {
    InferenceConfig inference = InferenceConfig::from_cores(1, 0);
    std::string coastal_seg_precision = "auto";
    std::string fish_det_precision = "auto";
    std::string reticle_cls_precision = "auto";
    std::string inland_seg_precision = "auto";
    std::string beach_seg_precision = "auto";
    std::string beachcombing_det_precision = "auto";
    std::string beachcombing_det_crop_precision = "auto";
    bool enable_beach_seg = true;
    bool load_beachcombing_detectors = true;
    bool fish_det_lut_enabled = false;
    FishDetLutConfig fish_det_lut{};

    // 读取 PETIT_ORT_THREADS、PETIT_FISH_DET_LUT* 与全部 7 项 PETIT_MODEL_PRECISION_* 环境变量。
    static CoastalAiLoadOptions from_env(int real_cores_override = 0) noexcept;
};

struct CoastalAiModelLoadStatus {
    std::string model_id;
    ModelPrecision requested = ModelPrecision::Auto;
    ModelPrecision resolved = ModelPrecision::Auto;
    std::string filename;
    std::string rel_path;
    int intra_threads = 0;
    bool ready = false;
    bool fell_back = false;
    std::string fallback_reason;
    std::string load_error;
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
    // 巡逻/连续帧：用上一帧 t-1 ocean_mask 先行构造 fish_det ROI，与当前帧 t coastal_seg 真并行。
    bool use_prev_mask_roi = true;
    // 静止镜头定点钓鱼：直接复用首帧缓存 seg，零重跑 coastal_seg。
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
    // 单实例按需常驻内陆分割模型（默认 v7 480x288；切换 v6/v4 时释放旧实例后再加载，避免多版本并存占内存）。
    mutable InlandSegmenterAI inland_seg;
    BeachSegmenterAI beach_seg;
    mutable BeachDetectorAI beach_det{BeachDetectorAI::kDefaultFullW, BeachDetectorAI::kDefaultFullH};
    mutable BeachDetectorAI beach_crop_det{BeachDetectorAI::kDefaultCropInputW, BeachDetectorAI::kDefaultCropInputH};

    bool load_from_resolver(const ResourceResolver& resolver, int intra_threads = 2);
    // 专模专用核数绑定加载（显式分核接口，保留向后兼容）。
    bool load_from_resolver_split(const ResourceResolver& resolver,
                                  int seg_threads = 2,
                                  int fish_threads = 2,
                                  int reticle_threads = 2);
    // 生产统一加载入口：强制执行 <=50% 真实 CPU 核数硬上限、预算门禁与分模型精度变体解析及损坏回退。
    bool load_from_resolver_with_options(const ResourceResolver& resolver,
                                         const CoastalAiLoadOptions& opts,
                                         std::vector<std::string>* diag_warnings = nullptr);
    // 按需线程安全懒加载赶海双检测器（load_beachcombing_detectors=false 初始化后首次进入赶海时调用，严守同一 effective_budget）。
    bool ensure_beachcombing_detectors_loaded(const ResourceResolver& resolver,
                                              std::vector<std::string>* diag_warnings = nullptr) const;
    // 统一内陆分割模型解析入口：默认 v7，按需切换 v6/v4（切换时释放旧版本）；缺失或失败时按 所选 -> v7 -> v6 -> v4 逐级回退。
    const InlandSegmenterAI* resolve_inland_segmenter(std::string_view line_model = "v7",
                                                      const ResourceResolver* resolver = nullptr,
                                                      bool* used_v4_out = nullptr,
                                                      std::vector<std::string>* diag_warnings = nullptr,
                                                      std::string* active_version_out = nullptr,
                                                      bool* fell_back_out = nullptr) const;

    std::string active_inland_version() const;
    bool allow_parallel() const noexcept { return allow_parallel_; }
    const CoastalAiLoadReport& load_report() const noexcept { return load_report_; }

    // 线程安全双模型推理入口：
    // - allow_parallel_ == true (budget >= 2) 时将 coastal_seg 与 fish_det 分派至独立线程并发执行；
    // - allow_parallel_ == false (budget == 1) 时严格串行：先 1 核 coastal_seg，再用本帧最新掩膜 1 核 fish_det。
    CoastalParallelResult segment_and_detect_fish_parallel(
        const ImageView& bgr_frame,
        const CoastalSegResult* prev_or_cached_seg = nullptr,
        const CoastalParallelOptions& opts = CoastalParallelOptions{}) const;

private:
    bool allow_parallel_ = true;
    mutable CoastalAiLoadReport load_report_{};
    mutable std::unique_ptr<std::mutex> lazy_inland_mu_ = std::make_unique<std::mutex>();
    mutable std::string active_inland_version_;
    mutable std::unique_ptr<std::mutex> lazy_beach_det_mu_ = std::make_unique<std::mutex>();
    std::string deferred_inland_seg_precision_ = "auto";
    int deferred_inland_seg_threads_ = 1;
    std::string deferred_beach_det_precision_ = "auto";
    std::string deferred_beach_crop_precision_ = "auto";
};

} // namespace petit
