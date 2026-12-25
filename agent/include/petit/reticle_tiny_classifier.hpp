#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "petit/common/runtime/error.hpp"
#include "petit/image.hpp"
#include "petit/perception/onnx/coastal_models.hpp"

namespace petit {

// 零 ORT 依赖、零堆分配的纯 C++ 两级准星 4 类分类器（none / miss / solid / red）：
// - L1（4.7 KB INT8 静态权重，~11 us）：在 24x24x6 物理不变特征栅格上直接零拷贝前向，
//   对超高置信度的常规背景/实线/虚线即时早退（red 红叉永远不早退，强制进入 L2 精判）；
// - L2（55.3 KB INT8 静态权重，行流式无分支 SIMD 展开）：精确等价于原版 reticle_cls.onnx，
//   在栈上完成精确 INTER_AREA 缩图与 5 层 CNN 推理，在独立 Eval 集上保持 100% Top-1 一致。
// 全程不创建 OrtSession（省去 ~26 MB RSS 与 ~10 ms 加载），且彻底消除每帧 Image crop 堆分配。
class ReticleTinyClassifier {
public:
    static constexpr int kBaseCropW = ReticleClassifierAI::kBaseCropW;
    static constexpr int kBaseCropH = ReticleClassifierAI::kBaseCropH;
    static constexpr int kInputSize = ReticleClassifierAI::kInputSize;

    // L1 高置信早退阈值（经独立 Eval 132 样本与独立 Red Holdout 351 样本校准，保持 100% Top-1 且零新增误判）。
    static constexpr double kDefaultL1NoneThreshold = 0.90;
    static constexpr double kDefaultL1MissThreshold = 0.93;
    static constexpr double kDefaultL1SolidThreshold = 0.93;

    struct EvalDetail {
        ReticleClassification result{};
        bool early_exited_l1 = false;
    };

    // 静态只读权重字节数（L1 + L2 全部 int8 权值、反量化缩放因子与偏置总计）。
    [[nodiscard]] static std::size_t static_weight_bytes() noexcept;

    // 默认两级级联分类入口（零堆分配）。
    [[nodiscard]] static Result<ReticleClassification> classify_result(
        const ImageView& bgr_frame,
        int cx,
        int cy,
        double ui_scale = 1.0,
        double vertical_scale = 1.0) noexcept;

    // 带早退诊断信息的分类入口（供单测与微基准核验 L1 命中率）。
    [[nodiscard]] static Result<EvalDetail> classify_with_detail(
        const ImageView& bgr_frame,
        int cx,
        int cy,
        double ui_scale = 1.0,
        double vertical_scale = 1.0) noexcept;

    // 仅运行 L1 极速路径（供微基准验证 < 0.02 ms 延迟）。
    [[nodiscard]] static Result<ReticleClassification> classify_l1_only(
        const ImageView& bgr_frame,
        int cx,
        int cy,
        double ui_scale = 1.0,
        double vertical_scale = 1.0) noexcept;

    // 仅运行 L2 精确路径（供与原版 FP32 reticle_cls.onnx 逐样本对齐测试）。
    [[nodiscard]] static Result<ReticleClassification> classify_l2_exact(
        const ImageView& bgr_frame,
        int cx,
        int cy,
        double ui_scale = 1.0,
        double vertical_scale = 1.0) noexcept;

    // 从已对齐的 96x96 RGB24 字节缓冲区直接执行 L2 精确推理（供离线基准复用）。
    [[nodiscard]] static std::optional<ReticleClassification> classify_rgb96_l2(
        const std::uint8_t* rgb96) noexcept;
};

} // namespace petit
