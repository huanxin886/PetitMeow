#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace petit::common {

// L0 零外部依赖流式 SHA-256（FIPS 180-4），供快照摘要、地图指纹与匿名化账号哈希共享。
class Sha256Hasher {
public:
    Sha256Hasher() noexcept;

    void reset() noexcept;
    void update(const void* data, std::size_t len) noexcept;
    void update(std::string_view data) noexcept;

    // 结束当前哈希计算并返回 32 字节摘要（若需继续复用同一对象，请先调用 reset()）。
    [[nodiscard]] std::array<std::uint8_t, 32> finish() noexcept;
    [[nodiscard]] std::string finish_hex();

private:
    void compress(const std::uint8_t* block) noexcept;

    std::array<std::uint32_t, 8> h_{};
    std::array<std::uint8_t, 64> buffer_{};
    std::size_t buffer_len_ = 0;
    std::uint64_t total_len_ = 0;
};

[[nodiscard]] std::array<std::uint8_t, 32> sha256_bytes(std::string_view data) noexcept;
[[nodiscard]] std::string sha256_hex_lower(std::string_view data);

} // namespace petit::common
