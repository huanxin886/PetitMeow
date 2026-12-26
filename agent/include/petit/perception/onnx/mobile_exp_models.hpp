#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/error.hpp"
#include "petit/image.hpp"
#include "petit/ncnn_session.hpp"
#include "petit/ort_session.hpp"
#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/resource_resolver.hpp"

namespace petit {
class CoastalSegmenterAI;
class InlandSegmenterAI;
class FishDetectorOnnx;
class BackpackItemRecognizer;
namespace perception::onnx {
class VisionTelemetryObserver;
}

// ---- 5 类海岸合并轻分割契约（mobile_exp/coastal_unified_seg, [1,3,192,320] -> [1,5,192,320]） ----

inline constexpr std::uint8_t kUnifiedSegOther = 0;
inline constexpr std::uint8_t kUnifiedSegDeepOcean = 1;
inline constexpr std::uint8_t kUnifiedSegShallowShoal = 2;
inline constexpr std::uint8_t kUnifiedSegBeachSand = 3;
inline constexpr std::uint8_t kUnifiedSegWoodenPier = 4;

struct CoastalUnifiedSegResult {
    Image deep_ocean_mask;    // out_w x out_h, 0/255（纯深海，严禁混入浅滩）
    Image shallow_shoal_mask; // out_w x out_h, 0/255（赶海浅滩）
    Image beach_sand_mask;    // out_w x out_h, 0/255（沙滩）
    Image wooden_pier_mask;   // out_w x out_h, 0/255（木码头）
    Image class_mask;         // out_w x out_h, 0..4 互斥类别索引图
    double other_ratio = 0.0;
    double deep_ocean_ratio = 0.0;
    double shallow_shoal_ratio = 0.0;
    double beach_sand_ratio = 0.0;
    double wooden_pier_ratio = 0.0;
    int src_width = 0;
    int src_height = 0;
    int grid_width = 0;
    int grid_height = 0;
    bool from_model = false;
    ActiveExecutionProvider active_ep = ActiveExecutionProvider::Cpu;
};

// 手游极速 5 类海岸合并轻分割模型封装（支持 NCNN / ORT 双轨加载，单次前向同步产出深海/浅滩/沙滩/木码头）。
class CoastalUnifiedSegmenterAI {
public:
    static constexpr int kInputW = 320;
    static constexpr int kInputH = 192;
    static constexpr int kNumClasses = 5;

    CoastalUnifiedSegmenterAI() = default;
    CoastalUnifiedSegmenterAI(const CoastalUnifiedSegmenterAI&) = delete;
    CoastalUnifiedSegmenterAI& operator=(const CoastalUnifiedSegmenterAI&) = delete;
    CoastalUnifiedSegmenterAI(CoastalUnifiedSegmenterAI&&) noexcept = default;
    CoastalUnifiedSegmenterAI& operator=(CoastalUnifiedSegmenterAI&&) noexcept = default;

    bool load_ncnn(const std::filesystem::path& param_path,
                   const std::filesystem::path& bin_path,
                   int intra_threads = 2,
                   std::string* err_out = nullptr);

    bool load_onnx(const std::filesystem::path& model_path,
                   int intra_threads = 2,
                   std::string* err_out = nullptr,
                   InferenceEp ep = InferenceEp::Auto);

    void reset() noexcept {
        ncnn_session_.reset();
        ort_session_.reset();
        input_tensor_name_ = "images";
    }

    [[nodiscard]] bool ready() const noexcept { return ncnn_session_.loaded() || ort_session_.loaded(); }
    [[nodiscard]] bool using_ncnn() const noexcept { return ncnn_session_.loaded(); }
    [[nodiscard]] int intra_threads() const noexcept {
        return ncnn_session_.loaded() ? ncnn_session_.intra_threads() : ort_session_.intra_threads();
    }
    [[nodiscard]] ActiveExecutionProvider active_ep() const noexcept {
        return ncnn_session_.loaded() ? ncnn_session_.active_ep() : ort_session_.active_ep();
    }
    void set_outcome_hook(OrtSession::OutcomeHook hook, void* ctx) noexcept {
        ncnn_session_.set_outcome_hook(hook, ctx);
        ort_session_.set_outcome_hook(hook, ctx);
    }
    void set_telemetry_observer(perception::onnx::VisionTelemetryObserver* observer) noexcept {
        telemetry_observer_ = observer;
    }

    [[nodiscard]] Result<CoastalUnifiedSegResult> segment_result(
        const ImageView& bgr_frame, int out_w = 320, int out_h = 180) const;

    std::optional<CoastalUnifiedSegResult> segment(
        const ImageView& bgr_frame, int out_w = 320, int out_h = 180) const;

    static std::optional<CoastalUnifiedSegResult> postprocess_5class_logits(
        const float* logits, int grid_w, int grid_h, int out_w = 320, int out_h = 180);

private:
    NcnnSession ncnn_session_;
    OrtSession ort_session_;
    std::string input_tensor_name_ = "images";
    perception::onnx::VisionTelemetryObserver* telemetry_observer_ = nullptr;
};

namespace perception::onnx {

enum class ModelId : std::uint8_t;

inline constexpr std::string_view kMobileExpModelDir = "mobile_exp";
inline constexpr std::string_view kMobileExpCoastalUnifiedStem = "coastal_unified_seg";
inline constexpr std::string_view kMobileExpInlandLiteStem = "inland_seg_lite";
inline constexpr std::string_view kMobileExpFishDetStem = "fish_det_mobile";
inline constexpr std::string_view kMobileExpBackpackItemStem = "backpack_item";
inline constexpr std::string_view kMobileExpBackpackBankFilename = "backpack_item_bank.bin";
inline constexpr std::string_view kMobileExpBackpackCatalogFilename = "backpack_item_catalog.json";

struct MobileExpNcnnPair {
    std::filesystem::path param_path;
    std::filesystem::path bin_path;
    std::string filename;
    std::string rel_path;
};

struct MobileExpOnnxCandidate {
    std::filesystem::path path;
    std::string filename;
    std::string rel_path;
    ModelPrecision resolved = ModelPrecision::Auto;
};

struct MobileExpLoadOutcome {
    bool loaded = false;
    ActiveExecutionProvider active_ep = ActiveExecutionProvider::Cpu;
    ModelPrecision resolved = ModelPrecision::Auto;
    std::string filename;
    std::string rel_path;
    bool fell_back = false;
    std::string fallback_reason;
    std::string detail;
    double session_ms = 0.0;
};

#if defined(__aarch64__) || defined(_M_ARM64)
inline constexpr bool kMobileExpHostIsArm64 = true;
#else
inline constexpr bool kMobileExpHostIsArm64 = false;
#endif

// 判断指定槽位是否参与 experimental_mobile_models（coastal_seg / inland_seg / fish_det / backpack_item）。
[[nodiscard]] bool is_mobile_exp_eligible_model(ModelId id) noexcept;
// 判断指定槽位是否仅存在 mobile_exp/ 产物、无现网经典重模型回退（如 backpack_item）。
[[nodiscard]] bool is_mobile_exp_only_model(ModelId id) noexcept;
[[nodiscard]] std::string_view mobile_exp_stem_for_model(ModelId id) noexcept;

// 移动端极速模型路由纯函数策略判定（支持任意宿主机单测全覆盖）：
// - InferenceEp::Cpu：始终仅走 ORT（不尝试 NCNN）；
// - InferenceEp::Ncnn：全架构优先 NCNN，失败回退 ORT；
// - InferenceEp::Auto：ARM64 优先 NCNN（失败回退 ORT），x86_64/非 ARM64 优先 ORT（缺失或失败回退 NCNN）。
[[nodiscard]] bool mobile_exp_prefers_ort_first(InferenceEp ep,
                                                bool is_arm64 = kMobileExpHostIsArm64) noexcept;

// 解析 mobile_exp/<stem>.ncnn.param+.ncnn.bin（优先）或 mobile_exp/<stem>.param+.bin。
[[nodiscard]] std::optional<MobileExpNcnnPair> resolve_mobile_exp_ncnn_pair(
    const ResourceResolver& resolver,
    std::string_view stem);

// 解析 mobile_exp/<stem>_int8.onnx（优先）或 mobile_exp/<stem>.onnx（做 ONNX 魔数校验）。
[[nodiscard]] std::vector<MobileExpOnnxCandidate> resolve_mobile_exp_onnx_candidates(
    const ResourceResolver& resolver,
    std::string_view stem,
    std::string* corrupt_reason_out = nullptr);

// 对开启 experimental_mobile_models 的手游极速模型槽位执行双轨加载：
// - InferenceEp::Cpu：直接跳过 NCNN，尝试 mobile_exp/ 同构 ONNX 走 Stock ORT CPU；
// - InferenceEp::Ncnn：全架构优先 NCNN，失败回退 ORT；
// - InferenceEp::Auto：ARM64 优先 NCNN->ORT，非 ARM64/x86_64 优先 ORT(U8S7/INT8)->NCNN；
// - 全部不可用时返回 loaded=false 与详细原因，由上层 ModelRegistry 无感回退现网经典模型。
struct MobileExpSlotTargets {
    CoastalSegmenterAI* coastal_seg = nullptr;
    InlandSegmenterAI* inland_seg = nullptr;
    FishDetectorOnnx* fish_det = nullptr;
    BackpackItemRecognizer* backpack_item = nullptr;
};

[[nodiscard]] MobileExpLoadOutcome try_load_mobile_exp_slot(ModelId id,
                                                            const MobileExpSlotTargets& targets,
                                                            const ResourceResolver& resolver,
                                                            int intra_threads,
                                                            InferenceEp ep,
                                                            std::vector<std::string>* diag_warnings = nullptr,
                                                            bool is_arm64 = kMobileExpHostIsArm64);

} // namespace perception::onnx

} // namespace petit
