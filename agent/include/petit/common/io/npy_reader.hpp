#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "petit/common/runtime/error.hpp"

namespace petit::common {

inline constexpr std::size_t kMaxNpyHeaderBytes = 65536u;
inline constexpr std::size_t kDefaultMaxNpyPayloadBytes = 256u * 1024u * 1024u;

enum class NpyDType : std::uint8_t {
    Unknown = 0,
    UInt8,   // |u1, <u1, u1
    Int32,   // <i4, i4
    Float32, // <f4, f4, float32
    Float64, // <f8, f8, float64
};

// 通用 NumPy .npy 解析缓冲区（保留强类型 dtype、原始 descr、shape、列优先标记与原始载荷字节）。
struct NpyBuffer {
    NpyDType dtype = NpyDType::Unknown;
    std::string descr;
    std::vector<std::size_t> shape;
    bool fortran_order = false;
    std::vector<std::uint8_t> raw_bytes;

    [[nodiscard]] std::size_t element_size() const noexcept;
    [[nodiscard]] std::size_t total_elements() const noexcept;
};

// 从内存字节流解析 .npy（支持 v1/v2/v3、|u1/<u1/<i4/<f4/<f8、fortran_order 冒号后可选空白，含头长、元素数与溢出校验）。
// max_elements 为 0 表示仅按 max_payload_bytes 限制，非 0 时在分配载荷前校验总元素数不越界。
[[nodiscard]] Result<NpyBuffer> parse_npy_buffer(
    const std::uint8_t* data,
    std::size_t size,
    std::size_t max_payload_bytes = kDefaultMaxNpyPayloadBytes,
    std::size_t max_elements = 0u);

// 从磁盘文件加载并解析 .npy，先校验魔数/头部长度与元素数/字节上限再读载荷，防止畸形文件触发异常内存分配。
[[nodiscard]] Result<NpyBuffer> load_npy_buffer(
    const std::filesystem::path& path,
    std::size_t max_payload_bytes = kDefaultMaxNpyPayloadBytes,
    std::size_t max_elements = 0u);

} // namespace petit::common
