#pragma once

#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/perception/onnx/model_probe.hpp"
#include "petit/types.hpp"

namespace petit {

// 极简鱼影检测结构与后处理滤波（保留供 water_fish_vision 融合与离线模拟单测注入；
// 所有 Letterbox / YOLO / NMS 算子统一委托至 petit::perception::onnx::ops，零重复实现）。

struct LetterboxInfo {
    int input_size = 640;
    int resized_w = 0;
    int resized_h = 0;
    int pad_x = 0;
    int pad_y = 0;
    double scale = 1.0;
    int src_w = 0;
    int src_h = 0;
};

struct RawYoloTensor {
    int dim0 = 1;
    int dim1 = 0;
    int dim2 = 0;
    std::vector<float> data;
};

struct FishDetection {
    double x1 = 0.0;
    double y1 = 0.0;
    double x2 = 0.0;
    double y2 = 0.0;
    double score = 0.0;
    int class_id = 0;

    double width() const noexcept { return x2 - x1; }
    double height() const noexcept { return y2 - y1; }
    double area() const noexcept { return (x2 > x1 && y2 > y1) ? (x2 - x1) * (y2 - y1) : 0.0; }
    Point center() const noexcept {
        return {static_cast<int>(std::lround((x1 + x2) * 0.5)),
                static_cast<int>(std::lround((y1 + y2) * 0.5))};
    }
};

struct FishDetectOptions {
    double conf_threshold = 0.38;
    double nms_iou = 0.45;
    int fish_class_id = 0;
    double max_box_side_720 = 220.0;
    double min_box_area_720 = 140.0;
    double min_water_ratio = 0.22;
    int water_dilate_px = 15;
    bool respect_fish_detect_roi = true;
    ImageView water_mask{};
};

// 离线测试替身注入接口（生产路径全部走 FishDetectorOnnx + ModelRegistry，无生产实现）。
class IFishInferenceEngine {
public:
    virtual ~IFishInferenceEngine() = default;
    virtual bool is_loaded() const = 0;
    virtual Result<RawYoloTensor> run(const std::vector<float>& nchw_rgb_input,
                                      int input_w,
                                      int input_h) = 0;
};

std::vector<float> preprocess_fish_letterbox(const ImageView& bgr,
                                             int input_size,
                                             LetterboxInfo& out_info,
                                             Image* out_letterbox_bgr = nullptr);

std::vector<FishDetection> decode_yolo_fish_output(const RawYoloTensor& tensor,
                                                   const LetterboxInfo& info,
                                                   double conf_threshold = 0.38,
                                                   double nms_iou = 0.45,
                                                   int fish_class_id = 0);

std::vector<int> nms_boxes(const std::vector<FishDetection>& boxes, double iou_threshold);

// 遮蔽移动端左下摇杆与右下动作按钮簇，消除 HUD 控件引起的鱼影假阳性。
void mask_hud_for_fish_detect(Image& bgr_frame, const CoordMapper& mapper);

class FishDetector {
public:
    static constexpr int kInputSize = 640;

    FishDetector() = default;
    explicit FishDetector(std::shared_ptr<IFishInferenceEngine> engine);

    void set_engine(std::shared_ptr<IFishInferenceEngine> engine);
    [[nodiscard]] bool available() const;

    std::vector<FishDetection> detect(const ImageView& frame,
                                      const CoordMapper& mapper,
                                      const FishDetectOptions& opts = {}) const;

private:
    std::shared_ptr<IFishInferenceEngine> engine_;
};

struct FishOnnxFusionOptions {
    double conf_threshold = 0.40;
    double nms_iou = 0.45;
    int fish_class_id = 0;
    int min_y_720 = 92;
    int max_y_720 = 575;
    int margin_x_720 = 55;
    double max_side_720 = 220.0;
    double min_area_720 = 140.0;
    int water_pad_px_720 = 15;
    double min_box_water_ratio = 0.30;
    int min_water_area_720 = 8000;
    bool normalize_strong_sunset = true;
    bool mask_hud = true;
    std::optional<Point> exclude_xy;
    double exclude_rx_720 = 78.0;
    double exclude_ry_720 = 54.0;
    ImageView water_mask{};
};

std::vector<FishDetection> detect_fish_onnx_fused(const ImageView& frame,
                                                  const CoordMapper& mapper,
                                                  const FishDetector* fallback_detector,
                                                  const FishOnnxFusionOptions& opts = {});

} // namespace petit
