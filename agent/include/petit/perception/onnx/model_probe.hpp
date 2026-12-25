#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace petit {

// 轻量 ONNX ModelProto 文件描述符（零 protobuf 依赖，仅返回 basename，绝不暴露绝对路径）。
struct OnnxModelDescriptor {
    bool exists = false;
    std::uint64_t size_bytes = 0;
    bool has_magic_ok = false;
    bool has_fp16_activation_cast = false; // 图中存在 Cast(to=FLOAT16/10) 激活降精度节点（如全图纯 FP16 模型）
    std::string filename;
    std::string quant_scheme; // 来自 metadata_props["petit.quant_scheme"]（小写），缺失为空
};

[[nodiscard]] OnnxModelDescriptor inspect_onnx_model_descriptor(const std::filesystem::path& model_path);

// 在 Auto（XNNPACK -> CPU）实验路径下判断指定模型是否允许挂接 XNNPACK EP：
// - FP32 / FP16-B（仅 Cast(to=FLOAT) 权重升精度）与经实测验证的 petit.quant_scheme=s8s8 返回 true；
// - 纯 FP16 激活图（含 Cast(to=FLOAT16)）在 ARM64 XNNPACK 上会产生严重异常输出，跳过 XNNPACK 直走 CPU；
// - 未标 s8s8 的旧版 *_int8.onnx（或 u8s8 等未验证方案）跳过 XNNPACK 直走 CPU，规避卷积回退降速与坐标漂移。
[[nodiscard]] bool should_use_xnnpack_for_model(const std::filesystem::path& model_path,
                                                std::string* skip_reason_out = nullptr);

// CPU EP (MLAS) 多核默认精度策略：判断给定 INT8 模型是否经门禁实测验证适合在多核 CPU MLAS 下优先选用。
// - 带 petit.quant_scheme=s8s8 或 u8s8 元数据且不含纯 FP16 激活降精度的合法模型返回 true；
// - 无元数据标记的旧版遗留 *_int8.onnx 或未验证量化方案返回 false（仅单核低配机强制 INT8，多核回退 FP32）。
[[nodiscard]] bool should_prefer_int8_for_cpu_mlas(const std::filesystem::path& model_path,
                                                   std::string* reason_out = nullptr);

} // namespace petit
