#include "petit/perception/onnx/model_probe.hpp"

#include <algorithm>
#include <cstddef>
#include <fstream>
#include <system_error>

namespace petit {
namespace {

bool read_protobuf_varint(const std::uint8_t* data,
                          std::size_t len,
                          std::size_t& pos,
                          std::uint64_t& out) noexcept {
    out = 0;
    for (int i = 0; i < 10; ++i) {
        if (pos >= len) {
            return false;
        }
        const std::uint8_t byte = data[pos++];
        // 标准 uint64 varint 第 10 字节仅允许 1 位有效载荷且不可继续。
        if (i == 9 && byte > 0x01u) {
            return false;
        }
        out |= static_cast<std::uint64_t>(byte & 0x7Fu) << (static_cast<unsigned>(i) * 7u);
        if ((byte & 0x80u) == 0u) {
            return true;
        }
    }
    return false;
}

bool is_canonical_bmp_header(const std::uint8_t* data,
                             std::size_t len,
                             std::uint64_t total_file_bytes) noexcept {
    if (len < 10u || total_file_bytes < 14u || data[0] != 0x42u || data[1] != 0x4Du) {
        return false;
    }
    const std::uint32_t bmp_size =
        static_cast<std::uint32_t>(data[2]) |
        (static_cast<std::uint32_t>(data[3]) << 8u) |
        (static_cast<std::uint32_t>(data[4]) << 16u) |
        (static_cast<std::uint32_t>(data[5]) << 24u);
    const bool reserved_zero =
        (data[6] == 0u && data[7] == 0u && data[8] == 0u && data[9] == 0u);
    return reserved_zero && static_cast<std::uint64_t>(bmp_size) == total_file_bytes;
}

bool has_onnx_model_proto_magic(const std::uint8_t* data,
                                std::size_t len,
                                std::uint64_t total_file_bytes) noexcept {
    if (data == nullptr || len < 2u || total_file_bytes < len) {
        return false;
    }
    // 排除与 field 8 (opset_import = 0x42) 首字节冲突的标准 BMP 文件头 ("BM" + u32 size + 0x00000000)。
    if (is_canonical_bmp_header(data, len, total_file_bytes)) {
        return false;
    }

    std::size_t pos = 0;
    std::uint64_t tag = 0;
    if (!read_protobuf_varint(data, len, pos, tag)) {
        return false;
    }
    const std::uint64_t wire_type = tag & 0x07u;
    const std::uint64_t field_num = tag >> 3u;

    // 仅接受 ONNX ModelProto 规范顶层字段及其最小规范 varint tag 字节长。
    bool known_field = false;
    if (wire_type == 0u && pos == 1u) {
        known_field = (field_num == 1u || field_num == 5u);
    } else if (wire_type == 2u) {
        if (pos == 1u) {
            known_field = (field_num == 2u || field_num == 3u || field_num == 4u ||
                           field_num == 6u || field_num == 7u || field_num == 8u ||
                           field_num == 14u);
        } else if (pos == 2u) {
            known_field = (field_num == 20u || field_num == 25u || field_num == 26u);
        }
    }
    if (!known_field) {
        return false;
    }

    std::uint64_t payload_varint = 0;
    if (!read_protobuf_varint(data, len, pos, payload_varint)) {
        return false;
    }
    if (wire_type == 0u) {
        if (field_num == 1u) {
            return payload_varint >= 1u && payload_varint <= 1000u;
        }
        return true;
    }
    const std::uint64_t remaining = total_file_bytes - static_cast<std::uint64_t>(pos);
    return payload_varint <= remaining;
}

} // namespace

OnnxModelDescriptor inspect_onnx_model_descriptor(const std::filesystem::path& model_path) {
    OnnxModelDescriptor desc{};
    const auto u8name = model_path.filename().u8string();
    desc.filename.assign(u8name.begin(), u8name.end());
    if (model_path.empty()) {
        return desc;
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(model_path, ec) || ec) {
        return desc;
    }
    const auto fsize = std::filesystem::file_size(model_path, ec);
    if (ec) {
        return desc;
    }
    desc.exists = true;
    desc.size_bytes = static_cast<std::uint64_t>(fsize);
    if (desc.size_bytes < 2u) {
        return desc;
    }
    std::ifstream ifs(model_path, std::ios::binary);
    if (!ifs.is_open()) {
        return desc;
    }
    constexpr std::size_t kHeaderProbeBytes = 64u;
    const auto to_read = static_cast<std::size_t>(
        std::min<std::uint64_t>(desc.size_bytes, kHeaderProbeBytes));
    std::uint8_t header[kHeaderProbeBytes] = {};
    ifs.read(reinterpret_cast<char*>(header), static_cast<std::streamsize>(to_read));
    const auto nread = ifs.gcount();
    if (nread >= 2) {
        desc.has_magic_ok = has_onnx_model_proto_magic(
            header, static_cast<std::size_t>(nread), desc.size_bytes);
    }
    return desc;
}

} // namespace petit
