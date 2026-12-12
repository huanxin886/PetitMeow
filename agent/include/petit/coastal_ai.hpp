#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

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
};

class FishDetectorOnnx {
public:
    static constexpr int kInputW = 640;
    static constexpr int kInputH = 384;

    bool load(const std::filesystem::path& model_path,
              int intra_threads = 2,
              std::string* err_out = nullptr);
    void reset() noexcept { session_.reset(); }
    bool ready() const noexcept { return session_.loaded(); }

    std::vector<FishDetBox> detect(const ImageView& bgr_frame,
                                   double conf_fish = 0.20,
                                   double conf_gold = 0.26,
                                   double nms_iou = 0.45) const;

    static std::vector<float> preprocess_letterbox(const ImageView& bgr_frame,
                                                   FishLetterboxMeta* out_meta = nullptr);
    static std::vector<FishDetBox> decode_output(const float* raw_output,
                                                 const std::vector<int64_t>& out_shape,
                                                 const FishLetterboxMeta& meta,
                                                 double conf_fish = 0.20,
                                                 double conf_gold = 0.26,
                                                 double nms_iou = 0.45);
    static std::vector<FishDetBox> nms_per_class(std::vector<FishDetBox> candidates, double nms_iou);

private:
    OrtSession session_;
};

// ---- 4. 模型集合加载辅助（单模型独立加载，缺失时优雅回退纯视觉） ----

struct CoastalAiBundle {
    ReticleClassifierAI reticle;
    CoastalSegmenterAI segmenter;
    FishDetectorOnnx fish;

    bool load_from_resolver(const ResourceResolver& resolver, int intra_threads = 2);
};

} // namespace petit
