#include "petit/perception/onnx/model_probe.hpp"

#include <algorithm>
#include <cstddef>
#include <fstream>
#include <system_error>
#include <vector>

#include "petit/common/io/binary_le.hpp"
#include "petit/common/text/ascii_str.hpp"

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
    const std::uint32_t bmp_size = common::read_le32(data + 2);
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

bool read_stream_varint(std::ifstream& ifs, std::uint64_t& out) noexcept {
    out = 0;
    for (int i = 0; i < 10; ++i) {
        int ch = ifs.get();
        if (ch == EOF) {
            return false;
        }
        const std::uint8_t byte = static_cast<std::uint8_t>(ch);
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

bool parse_quant_scheme_entry(const std::uint8_t* data, std::size_t len, std::string& out_value) {
    std::size_t pos = 0;
    std::string_view key;
    std::string_view val;
    while (pos < len) {
        std::uint64_t tag = 0;
        if (!read_protobuf_varint(data, len, pos, tag)) return false;
        const std::uint64_t wire_type = tag & 0x07u;
        const std::uint64_t field_num = tag >> 3u;
        if (wire_type != 2u) return false;
        std::uint64_t slen = 0;
        if (!read_protobuf_varint(data, len, pos, slen) || slen > len - pos) return false;
        const std::string_view sv(reinterpret_cast<const char*>(data + pos), static_cast<std::size_t>(slen));
        if (field_num == 1u) key = sv;
        else if (field_num == 2u) val = sv;
        pos += static_cast<std::size_t>(slen);
    }
    if (key != "petit.quant_scheme") {
        return false;
    }
    out_value = common::to_lower_ascii(common::trim_ascii_view(val));
    return true;
}

bool skip_protobuf_field_in_buf(const std::uint8_t* data,
                                std::size_t len,
                                std::size_t& pos,
                                std::uint64_t wire_type) noexcept {
    if (wire_type == 0u) {
        std::uint64_t ignored = 0;
        return read_protobuf_varint(data, len, pos, ignored);
    }
    if (wire_type == 1u) {
        if (len - pos < 8u) return false;
        pos += 8u;
        return true;
    }
    if (wire_type == 2u) {
        std::uint64_t slen = 0;
        if (!read_protobuf_varint(data, len, pos, slen) || slen > len - pos) return false;
        pos += static_cast<std::size_t>(slen);
        return true;
    }
    if (wire_type == 5u) {
        if (len - pos < 4u) return false;
        pos += 4u;
        return true;
    }
    return false;
}

bool attr_is_cast_to_fp16(const std::uint8_t* data, std::size_t len) noexcept {
    constexpr std::uint64_t kOnnxTensorFloat16 = 10u;
    std::size_t pos = 0;
    bool is_to_attr = false;
    bool has_fp16_val = false;
    while (pos < len) {
        std::uint64_t tag = 0;
        if (!read_protobuf_varint(data, len, pos, tag)) return false;
        const std::uint64_t wire_type = tag & 0x07u;
        const std::uint64_t field_num = tag >> 3u;
        if (field_num == 1u && wire_type == 2u) {
            std::uint64_t slen = 0;
            if (!read_protobuf_varint(data, len, pos, slen) || slen > len - pos) return false;
            const std::string_view name(reinterpret_cast<const char*>(data + pos), static_cast<std::size_t>(slen));
            is_to_attr = (name == "to");
            pos += static_cast<std::size_t>(slen);
        } else if (field_num == 3u && wire_type == 0u) {
            std::uint64_t ival = 0;
            if (!read_protobuf_varint(data, len, pos, ival)) return false;
            has_fp16_val = (ival == kOnnxTensorFloat16);
        } else {
            if (!skip_protobuf_field_in_buf(data, len, pos, wire_type)) return false;
        }
    }
    return is_to_attr && has_fp16_val;
}

bool node_casts_to_fp16(const std::uint8_t* data, std::size_t len) noexcept {
    std::size_t pos = 0;
    bool is_cast = false;
    bool has_to_fp16 = false;
    while (pos < len) {
        std::uint64_t tag = 0;
        if (!read_protobuf_varint(data, len, pos, tag)) return false;
        const std::uint64_t wire_type = tag & 0x07u;
        const std::uint64_t field_num = tag >> 3u;
        if (field_num == 4u && wire_type == 2u) {
            std::uint64_t slen = 0;
            if (!read_protobuf_varint(data, len, pos, slen) || slen > len - pos) return false;
            const std::string_view op(reinterpret_cast<const char*>(data + pos), static_cast<std::size_t>(slen));
            is_cast = (op == "Cast");
            pos += static_cast<std::size_t>(slen);
        } else if (field_num == 5u && wire_type == 2u) {
            std::uint64_t alen = 0;
            if (!read_protobuf_varint(data, len, pos, alen) || alen > len - pos) return false;
            if (attr_is_cast_to_fp16(data + pos, static_cast<std::size_t>(alen))) {
                has_to_fp16 = true;
            }
            pos += static_cast<std::size_t>(alen);
        } else {
            if (!skip_protobuf_field_in_buf(data, len, pos, wire_type)) return false;
        }
    }
    return is_cast && has_to_fp16;
}

// 扫描 GraphProto 前若干 NodeProto（field 1）识别 Cast(to=FLOAT16)，扫描完立刻 seek 到 graph_end 保持 <0.05ms。
bool probe_graph_fp16_activation_cast(std::ifstream& ifs, std::uint64_t graph_end) {
    constexpr int kMaxProbeNodes = 64;
    constexpr int kMaxGraphFields = 256;
    constexpr std::uint64_t kMaxNodeBytes = 8192u;
    int probed_nodes = 0;
    bool found = false;
    for (int i = 0; i < kMaxGraphFields && probed_nodes < kMaxProbeNodes && !found; ++i) {
        const auto cur_pos = ifs.tellg();
        if (cur_pos < 0 || static_cast<std::uint64_t>(cur_pos) >= graph_end) {
            break;
        }
        std::uint64_t tag = 0;
        if (!read_stream_varint(ifs, tag)) {
            break;
        }
        const std::uint64_t wire_type = tag & 0x07u;
        const std::uint64_t field_num = tag >> 3u;
        if (wire_type == 0u) {
            std::uint64_t ignored = 0;
            if (!read_stream_varint(ifs, ignored)) break;
        } else if (wire_type == 1u) {
            if (!ifs.seekg(8, std::ios::cur)) break;
        } else if (wire_type == 5u) {
            if (!ifs.seekg(4, std::ios::cur)) break;
        } else if (wire_type == 2u) {
            std::uint64_t plen = 0;
            if (!read_stream_varint(ifs, plen)) break;
            const auto after_len = ifs.tellg();
            if (after_len < 0 || plen > graph_end - static_cast<std::uint64_t>(after_len)) break;
            if (field_num == 1u) {
                ++probed_nodes;
                if (plen > 0u && plen <= kMaxNodeBytes) {
                    std::vector<std::uint8_t> node_buf(static_cast<std::size_t>(plen));
                    ifs.read(reinterpret_cast<char*>(node_buf.data()), static_cast<std::streamsize>(plen));
                    if (static_cast<std::uint64_t>(ifs.gcount()) != plen) break;
                    if (node_casts_to_fp16(node_buf.data(), node_buf.size())) {
                        found = true;
                        break;
                    }
                } else {
                    if (!ifs.seekg(static_cast<std::streamoff>(plen), std::ios::cur)) break;
                }
            } else {
                // 已过前置 NodeProto 段进入权重 initializer（field 5）且尚未命中时直接结束图扫描。
                if (field_num == 5u && probed_nodes > 0) {
                    break;
                }
                if (!ifs.seekg(static_cast<std::streamoff>(plen), std::ios::cur)) break;
            }
        } else {
            break;
        }
    }
    ifs.clear();
    ifs.seekg(static_cast<std::streamoff>(graph_end), std::ios::beg);
    return found;
}

// 遍历 ModelProto 顶层字段：抽检 graph 前置节点（field 7）与 metadata_props（field 14），seek 跳过大权重保持 <0.05ms。
void read_onnx_model_probe_fields(std::ifstream& ifs, std::uint64_t total_size, OnnxModelDescriptor& desc) {
    constexpr int kMaxTopLevelFields = 128;
    constexpr std::uint64_t kMaxMetaEntryBytes = 4096u;
    ifs.clear();
    ifs.seekg(0, std::ios::beg);
    for (int i = 0; i < kMaxTopLevelFields; ++i) {
        const auto cur_pos = ifs.tellg();
        if (cur_pos < 0 || static_cast<std::uint64_t>(cur_pos) >= total_size) {
            break;
        }
        std::uint64_t tag = 0;
        if (!read_stream_varint(ifs, tag)) {
            break;
        }
        const std::uint64_t wire_type = tag & 0x07u;
        const std::uint64_t field_num = tag >> 3u;
        if (wire_type == 0u) {
            std::uint64_t ignored = 0;
            if (!read_stream_varint(ifs, ignored)) break;
        } else if (wire_type == 1u) {
            if (!ifs.seekg(8, std::ios::cur)) break;
        } else if (wire_type == 5u) {
            if (!ifs.seekg(4, std::ios::cur)) break;
        } else if (wire_type == 2u) {
            std::uint64_t plen = 0;
            if (!read_stream_varint(ifs, plen)) break;
            const auto after_len = ifs.tellg();
            if (after_len < 0 || plen > total_size - static_cast<std::uint64_t>(after_len)) break;
            if (field_num == 7u && plen > 0u) {
                const std::uint64_t graph_end = static_cast<std::uint64_t>(after_len) + plen;
                if (probe_graph_fp16_activation_cast(ifs, graph_end)) {
                    desc.has_fp16_activation_cast = true;
                }
            } else if (field_num == 14u && plen > 0u && plen <= kMaxMetaEntryBytes) {
                std::vector<std::uint8_t> entry(static_cast<std::size_t>(plen));
                ifs.read(reinterpret_cast<char*>(entry.data()), static_cast<std::streamsize>(plen));
                if (static_cast<std::uint64_t>(ifs.gcount()) != plen) break;
                std::string scheme;
                if (parse_quant_scheme_entry(entry.data(), entry.size(), scheme)) {
                    desc.quant_scheme = std::move(scheme);
                }
            } else {
                if (!ifs.seekg(static_cast<std::streamoff>(plen), std::ios::cur)) break;
            }
        } else {
            break;
        }
    }
}

bool is_legacy_int8_filename(std::string_view filename) noexcept {
    const std::string low = common::to_lower_ascii(filename);
    return low.find("_int8.") != std::string::npos || low.find("_int8_") != std::string::npos;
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
        if (desc.has_magic_ok) {
            read_onnx_model_probe_fields(ifs, desc.size_bytes, desc);
        }
    }
    return desc;
}

bool should_use_xnnpack_for_model(const std::filesystem::path& model_path,
                                  std::string* skip_reason_out) {
    if (skip_reason_out != nullptr) skip_reason_out->clear();
    const OnnxModelDescriptor desc = inspect_onnx_model_descriptor(model_path);
    // 全图纯 FP16 激活模型（含 Cast(to=FLOAT16)）在 ARM64 XNNPACK 上会产生严重异常输出，强制直走 CPU EP。
    if (desc.has_fp16_activation_cast) {
        if (skip_reason_out != nullptr) *skip_reason_out = "fp16_activation_graph";
        return false;
    }
    // 仅对经真机实测验证的 XNNPACK 原生量化方案（s8s8）放行加速，拒绝 u8s8 与未验证方案。
    if (desc.quant_scheme == "s8s8") {
        return true;
    }
    if (!desc.quant_scheme.empty()) {
        if (skip_reason_out != nullptr) *skip_reason_out = "quant_scheme=" + desc.quant_scheme;
        return false;
    }
    if (is_legacy_int8_filename(desc.filename)) {
        if (skip_reason_out != nullptr) *skip_reason_out = "legacy_u8s8_int8";
        return false;
    }
    return true;
}

bool should_prefer_int8_for_cpu_mlas(const std::filesystem::path& model_path,
                                     std::string* reason_out) {
    if (reason_out != nullptr) reason_out->clear();
    const OnnxModelDescriptor desc = inspect_onnx_model_descriptor(model_path);
    if (!desc.exists || !desc.has_magic_ok) {
        if (reason_out != nullptr) *reason_out = "invalid_model_file";
        return false;
    }
    if (desc.has_fp16_activation_cast) {
        if (reason_out != nullptr) *reason_out = "fp16_activation_graph";
        return false;
    }
    // 经 CPU MLAS 门禁实测验证的 QDQ 量化方案（s8s8 / u8s8）在多核设备上兼具更低能耗与延迟，直接优先选用。
    if (desc.quant_scheme == "s8s8" || desc.quant_scheme == "u8s8") {
        return true;
    }
    if (!desc.quant_scheme.empty()) {
        if (reason_out != nullptr) *reason_out = "unsupported_quant_scheme=" + desc.quant_scheme;
        return false;
    }
    if (reason_out != nullptr) *reason_out = "untagged_legacy_int8";
    return false;
}

} // namespace petit
