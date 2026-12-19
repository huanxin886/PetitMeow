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
};

[[nodiscard]] OnnxModelDescriptor inspect_onnx_model_descriptor(const std::filesystem::path& model_path);

} // namespace petit
