#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/error.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/ort_session.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/types.hpp"

namespace petit {

namespace perception::onnx {
class VisionTelemetryObserver;
} // namespace perception::onnx

// ---- 砍树点 3 类语义分割模型（chop_tile_seg.onnx / chop_tile_seg_int8.onnx, [1,3,288,480] -> [1,3,288,480]） ----
// class 0: background, class 1: chop_tile (tile_thr=0.50 / grow_thr=0.25), class 2: tilled_soil (soil_thr=0.45)。
// M2 升级：遮罩擦除与滞后连通域 BFS 全程留在原生 480x288 网格，消除 1280x720 全分辨率 double 双线性上采样与拷贝。

struct ChopTileSegResult {
    Image tile_mask;          // out_w x out_h 二值砍树点掩膜 (0/255)
    int tile_px = 0;          // tile_mask 非零像素数
    Image soil_mask;          // out_w x out_h 二值耕种土路掩膜 (0/255)
    int soil_px = 0;          // soil_mask 非零像素数
    int src_width = 0;
    int src_height = 0;
    int grid_width = 0;
    int grid_height = 0;
    bool from_onnx = false;
};

class ChopTileSegmenterAI {
public:
    static constexpr int kInputW = 480;
    static constexpr int kInputH = 288;
    static constexpr int kNumClasses = 3;
    static constexpr double kDefaultTileThr = 0.50;
    static constexpr double kDefaultGrowThr = 0.25;
    static constexpr double kDefaultSoilThr = 0.45;

    bool load(const std::filesystem::path& model_path,
              int intra_threads = 1,
              std::string* err_out = nullptr,
              InferenceEp ep = InferenceEp::Auto);
    [[nodiscard]] Result<void> load_result(const std::filesystem::path& model_path,
                                           int intra_threads = 1,
                                           InferenceEp ep = InferenceEp::Auto);
    // 通过 ResourceResolver 解析 tree/chop_tile_seg[_int8].onnx，按 auto/显式精度与回退链加载。
    bool load_from_resolver(const ResourceResolver& resolver,
                            std::string_view precision_pref = "auto",
                            int intra_threads = 1,
                            std::vector<std::string>* diag_warnings = nullptr,
                            std::string* resolved_filename_out = nullptr,
                            InferenceEp ep = InferenceEp::Auto);
    void reset() noexcept { session_.reset(); }
    [[nodiscard]] bool ready() const noexcept { return session_.loaded(); }
    [[nodiscard]] int intra_threads() const noexcept { return session_.intra_threads(); }
    [[nodiscard]] ActiveExecutionProvider active_ep() const noexcept { return session_.active_ep(); }
    void set_outcome_hook(OrtSession::OutcomeHook hook, void* ctx) noexcept { session_.set_outcome_hook(hook, ctx); }
    void set_telemetry_observer(perception::onnx::VisionTelemetryObserver* observer) noexcept {
        telemetry_observer_ = observer;
    }

    // out_w/out_h <= 0 时自动输出与输入帧同尺寸的掩膜；支持双阈值滞后连通域补全（seed=0.50 / grow=0.25）。
    [[nodiscard]] Result<ChopTileSegResult> segment_result(const ImageView& bgr_frame,
                                                           int out_w = 0,
                                                           int out_h = 0,
                                                           double tile_thr = kDefaultTileThr,
                                                           double soil_thr = kDefaultSoilThr,
                                                           bool mask_hud_and_player = true,
                                                           const CoordMapper* mapper = nullptr,
                                                           double grow_thr = kDefaultGrowThr) const;

    // 已降采样至 480x288 的 BGR 帧直接推理（配合 FramePerception 消除同帧重复缩放）。
    [[nodiscard]] Result<ChopTileSegResult> segment_from_resized_result(
        const ImageView& resized_bgr_480x288,
        int src_w,
        int src_h,
        int out_w = 0,
        int out_h = 0,
        double tile_thr = kDefaultTileThr,
        double soil_thr = kDefaultSoilThr,
        bool mask_hud_and_player = true,
        const CoordMapper* mapper = nullptr,
        double grow_thr = kDefaultGrowThr) const;

    std::optional<ChopTileSegResult> segment(const ImageView& bgr_frame,
                                             int out_w = 0,
                                             int out_h = 0,
                                             double tile_thr = kDefaultTileThr,
                                             double soil_thr = kDefaultSoilThr,
                                             bool mask_hud_and_player = true,
                                             const CoordMapper* mapper = nullptr,
                                             double grow_thr = kDefaultGrowThr) const;

    // 离线预处理与后处理辅助函数（零 ORT 依赖，便于纯 CPU 单测验证）。
    static std::vector<float> preprocess_frame(const ImageView& bgr_frame,
                                               int input_w = kInputW,
                                               int input_h = kInputH);
    static void apply_chop_hud_and_player_mask(Image& mask, const CoordMapper* mapper = nullptr);
    static std::optional<ChopTileSegResult> postprocess_logits(const float* logits,
                                                               int grid_w,
                                                               int grid_h,
                                                               int out_w,
                                                               int out_h,
                                                               double tile_thr = kDefaultTileThr,
                                                               double soil_thr = kDefaultSoilThr,
                                                               bool mask_hud_and_player = true,
                                                               const CoordMapper* mapper = nullptr,
                                                               double grow_thr = kDefaultGrowThr);

private:
    OrtSession session_;
    std::string input_tensor_name_ = "input";
    perception::onnx::VisionTelemetryObserver* telemetry_observer_ = nullptr;
};

} // namespace petit
