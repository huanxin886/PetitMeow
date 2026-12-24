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
    std::string filename;
    std::string quant_scheme; // 来自 metadata_props["petit.quant_scheme"]（小写），缺失为空
};

[[nodiscard]] OnnxModelDescriptor inspect_onnx_model_descriptor(const std::filesystem::path& model_path);

// 在 Auto（XNNPACK -> CPU）策略下判断指定模型是否允许挂接 XNNPACK EP：
// - FP32 / FP16-B 与显式标记 petit.quant_scheme=s8s8/u8u8 的模型返回 true（享受 XNNPACK+KleidiAI 加速）；
// - 未标 s8s8/u8u8 的旧版 *_int8.onnx（或显式标记 u8s8）跳过 XNNPACK 直走 CPU EP，
//   规避 ORT v1.29.0 XNNPACK 拒绝 QUINT8xQCINT8 引发的回退降速与坐标漂移。
[[nodiscard]] bool should_use_xnnpack_for_model(const std::filesystem::path& model_path,
                                                std::string* skip_reason_out = nullptr);

} // namespace petit
