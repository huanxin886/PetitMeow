#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/error.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/ort_session.hpp"
#include "petit/resource_resolver.hpp"

namespace petit::perception::onnx {
class ModelRegistry;
struct ModelRegistryConfig;
struct ModelSlotStatus;
class VisionTelemetryObserver;
} // namespace petit::perception::onnx

namespace petit {

// 5 类视角泛化分割结果（chop_viewgen_seg.onnx，类别：0=bg, 1=white_line, 2=inland_water, 3=tilled_soil, 4=chop_tile）。
struct ChopViewGenSegResult {
    Image white_line_mask; // Gray8 (0/255)
    Image water_mask;      // Gray8 (0/255)
    Image soil_mask;       // Gray8 (0/255)
    Image chop_tile_mask;  // Gray8 (0/255)
    int white_line_px = 0;
    int water_px = 0;
    int soil_px = 0;
    int chop_tile_px = 0;
    int grid_width = 0;
    int grid_height = 0;
    int src_width = 0;
    int src_height = 0;
    bool from_onnx = false;
};

// 低视角后退砍树画面（归一化 1280x720）中的单个砍树点候选。
struct LowAngleTile {
    int side = 0; // -1 = left, +1 = right
    double cx = 0.0;
    double cy = 0.0;
    double dx_from_feet = 0.0;
    int area = 0;
    Rect bbox{};
};

// 从 5 类分割掩膜提取的低视角后退砍树观测（归一化 1280x720）。
struct LowAngleObs {
    bool valid_rail = false;
    bool has_stub = false;
    double rail_x_at_feet = 640.0;
    double rail_x_at_bottom = 640.0;
    double rail_angle_deg = 0.0; // 屏幕倾角（+ 表示随 y 增大向右倾斜）
    int rail_fit_rows = 0;
    bool bottom_continues = false;

    int branch_side = 0; // -1 = 左拐岔路, +1 = 右拐岔路, 0 = 无
    int turn_sign = 0;   // +1 = 顺时针转镜, -1 = 逆时针转镜（右岔路 -> -1, 左岔路 -> +1）
    int branch_px = 0;

    bool dead_end = false;
    int white_line_px = 0;
    int bottom_soil_px = 0;
    int wl_y_max = 0;

    std::vector<LowAngleTile> tiles;
    std::optional<LowAngleTile> ready_tile;
    std::optional<LowAngleTile> approach_tile;
};

// 低视角后退砍树防复砍视觉记忆：随角色后退追踪已砍站点向上滚动（cy 减小）。
class BackwardChopMemory {
public:
    struct Entry {
        int side = 0; // -1 left, +1 right
        double pred_dx = 0.0;
        double pred_cy = 0.0;
        int missed_frames = 0;
    };

    static constexpr double kStationaryDyPx = 52.0;
    static constexpr double kUpwardMaxPx = 135.0;
    static constexpr double kDownwardTolPx = 24.0;
    static constexpr double kLateralTolPx = 145.0;
    static constexpr double kSameRowAbsorbDyPx = 44.0;
    static constexpr double kForgetY = 420.0;
    static constexpr double kStepBackwardProgressPx = 62.0;

    void reset() noexcept { entries_.clear(); }
    void remember_chopped(const LowAngleTile& tile);
    void advance_backward(double shift_px = kStepBackwardProgressPx);
    void observe(const std::vector<LowAngleTile>& visible_tiles);
    [[nodiscard]] bool is_chopped(const LowAngleTile& tile) const noexcept;
    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }

private:
    std::vector<Entry> entries_;
};

// 解析归一化低视角俯仰角 u in [0.0, 1.0]（0.0=保持手动视角，[0.15,0.95] 归一化，(1,100] 百分比，>100 旧像素/1680）。
[[nodiscard]] std::optional<double> parse_low_angle_pitch_u(std::string_view raw) noexcept;
[[nodiscard]] std::optional<double> normalize_low_angle_pitch_u(double val) noexcept;
[[nodiscard]] bool is_valid_low_angle_pitch_u(double val) noexcept;

// 5 类视角泛化分割槽位实现（chop_viewgen_seg[_int8].onnx，[1,3,288,480] -> [1,5,288,480]）。
// 生产路径统一由 L1 ModelRegistry 托管（懒加载、空闲卸载、NNAPI/XNNPACK 策略与 ModelMetrics）。
class ChopViewGenSegmenterAI {
public:
    static constexpr int kInputW = 480;
    static constexpr int kInputH = 288;
    static constexpr int kNumClasses = 5;
    static constexpr double kDefaultWhiteLineThr = 0.45;
    static constexpr double kDefaultWaterThr = 0.50;
    static constexpr double kDefaultSoilThr = 0.45;
    static constexpr double kDefaultTileThr = 0.48;

    [[nodiscard]] Result<void> load_result(const std::filesystem::path& model_path,
                                           int intra_threads = 1,
                                           InferenceEp ep = InferenceEp::Auto);
    bool load(const std::filesystem::path& model_path,
              int intra_threads = 1,
              std::string* err_out = nullptr,
              InferenceEp ep = InferenceEp::Auto);

    // 通过临时绑定至自身的 ModelRegistry 解析 tree/chop_viewgen_seg[_int8].onnx，确保解析与 EP 策略单一真源。
    bool load_from_resolver(const ResourceResolver& resolver,
                            std::string_view precision_pref = "auto",
                            int intra_threads = 1,
                            std::vector<std::string>* diag_warnings = nullptr,
                            std::string* resolved_filename_out = nullptr,
                            InferenceEp ep = InferenceEp::Auto);

    void reset() noexcept {
        session_.reset();
        input_tensor_name_.clear();
    }
    [[nodiscard]] bool ready() const noexcept { return session_.loaded(); }
    [[nodiscard]] int intra_threads() const noexcept { return session_.intra_threads(); }
    [[nodiscard]] ActiveExecutionProvider active_ep() const noexcept { return session_.active_ep(); }
    void set_outcome_hook(OrtSession::OutcomeHook hook, void* ctx) noexcept { session_.set_outcome_hook(hook, ctx); }
    void set_telemetry_observer(perception::onnx::VisionTelemetryObserver* observer) noexcept {
        telemetry_observer_ = observer;
    }

    [[nodiscard]] Result<ChopViewGenSegResult> segment_from_resized_result(
        const ImageView& resized_bgr_480x288,
        int src_w,
        int src_h,
        int out_w = 1280,
        int out_h = 720,
        double white_line_thr = kDefaultWhiteLineThr,
        double water_thr = kDefaultWaterThr,
        double soil_thr = kDefaultSoilThr,
        double tile_thr = kDefaultTileThr,
        bool apply_roi_and_hud = true,
        const CoordMapper* mapper = nullptr) const;

    [[nodiscard]] Result<ChopViewGenSegResult> segment_result(
        const ImageView& bgr_frame,
        int out_w = 1280,
        int out_h = 720,
        double white_line_thr = kDefaultWhiteLineThr,
        double water_thr = kDefaultWaterThr,
        double soil_thr = kDefaultSoilThr,
        double tile_thr = kDefaultTileThr,
        bool apply_roi_and_hud = true,
        const CoordMapper* mapper = nullptr) const;

    std::optional<ChopViewGenSegResult> segment(
        const ImageView& bgr_frame,
        int out_w = 1280,
        int out_h = 720,
        double white_line_thr = kDefaultWhiteLineThr,
        double water_thr = kDefaultWaterThr,
        double soil_thr = kDefaultSoilThr,
        double tile_thr = kDefaultTileThr,
        bool apply_roi_and_hud = true,
        const CoordMapper* mapper = nullptr) const;

    static std::vector<float> preprocess_frame(const ImageView& bgr_frame,
                                               int input_w = kInputW,
                                               int input_h = kInputH);

    static void apply_low_angle_masks(Image& white_line_mask,
                                      Image& soil_mask,
                                      Image& chop_tile_mask,
                                      const CoordMapper* mapper = nullptr);

    static std::optional<ChopViewGenSegResult> postprocess_logits(
        const float* logits,
        int grid_w,
        int grid_h,
        int out_w,
        int out_h,
        double white_line_thr = kDefaultWhiteLineThr,
        double water_thr = kDefaultWaterThr,
        double soil_thr = kDefaultSoilThr,
        double tile_thr = kDefaultTileThr,
        bool apply_roi_and_hud = true,
        const CoordMapper* mapper = nullptr);

private:
    OrtSession session_;
    std::string input_tensor_name_ = "input";
    perception::onnx::VisionTelemetryObserver* telemetry_observer_ = nullptr;
};

// 面向业务侧的兼容门面：严格委托 L1 ModelRegistry 托管 chop_viewgen_seg，严禁绕过注册表裸建 OrtSession。
class ChopViewgenAI {
public:
    // 借用外部统一 ModelRegistry（推荐生产路径，与 CoastalAiBundle 共享生命周期与空闲卸载）。
    explicit ChopViewgenAI(perception::onnx::ModelRegistry* external_registry = nullptr);
    ~ChopViewgenAI();

    ChopViewgenAI(const ChopViewgenAI&) = delete;
    ChopViewgenAI& operator=(const ChopViewgenAI&) = delete;

    void configure(const ResourceResolver& resolver,
                   const perception::onnx::ModelRegistryConfig& cfg);

    bool load_from_resolver(const ResourceResolver& resolver,
                            std::string_view precision_pref = "auto",
                            int intra_threads = 1,
                            std::vector<std::string>* diag_warnings = nullptr,
                            std::string* resolved_filename_out = nullptr,
                            InferenceEp ep = InferenceEp::Auto,
                            double now_s = 0.0);

    [[nodiscard]] Result<void> ensure_loaded(double now_s = 0.0,
                                             int thread_override = 0,
                                             std::vector<std::string>* diag_warnings = nullptr);
    bool release() noexcept;
    std::size_t release_idle(double now_s, double idle_ttl_s = -1.0) noexcept;

    [[nodiscard]] bool ready() const noexcept;
    [[nodiscard]] perception::onnx::ModelSlotStatus status() const;
    [[nodiscard]] perception::onnx::ModelRegistry& registry() noexcept;
    [[nodiscard]] const perception::onnx::ModelRegistry& registry() const noexcept;

    [[nodiscard]] Result<ChopViewGenSegResult> segment_result(
        const ImageView& bgr_frame,
        double now_s = 0.0,
        int out_w = 1280,
        int out_h = 720,
        double white_line_thr = ChopViewGenSegmenterAI::kDefaultWhiteLineThr,
        double water_thr = ChopViewGenSegmenterAI::kDefaultWaterThr,
        double soil_thr = ChopViewGenSegmenterAI::kDefaultSoilThr,
        double tile_thr = ChopViewGenSegmenterAI::kDefaultTileThr,
        bool apply_roi_and_hud = true,
        const CoordMapper* mapper = nullptr);

    std::optional<ChopViewGenSegResult> segment(
        const ImageView& bgr_frame,
        int out_w = 1280,
        int out_h = 720,
        double white_line_thr = ChopViewGenSegmenterAI::kDefaultWhiteLineThr,
        double water_thr = ChopViewGenSegmenterAI::kDefaultWaterThr,
        double soil_thr = ChopViewGenSegmenterAI::kDefaultSoilThr,
        double tile_thr = ChopViewGenSegmenterAI::kDefaultTileThr,
        bool apply_roi_and_hud = true,
        const CoordMapper* mapper = nullptr,
        double now_s = 0.0);

private:
    std::unique_ptr<perception::onnx::ModelRegistry> owned_registry_;
    perception::onnx::ModelRegistry* registry_ = nullptr;
};

// 解析 1280x720 white_line / soil / chop_tile 掩膜为 LowAngleObs（PR #787 几何）。
[[nodiscard]] LowAngleObs analyze_low_angle_masks(const ImageView& white_line_mask,
                                                  const ImageView& soil_mask,
                                                  const ImageView& chop_tile_mask,
                                                  const BackwardChopMemory* memory = nullptr);

// 低视角后退砍树路尽头遮挡分类（PR #1253）：区分真实开阔尽头与掉落果实遮挡白线。
enum class LowAngleRouteEndKind {
    Continuation,
    ClearEnd,
    Uncertain,
};

[[nodiscard]] LowAngleRouteEndKind classify_low_angle_route_end(const ImageView& bgr_frame,
                                                                const LowAngleObs& obs);

} // namespace petit
