#include "petit/common/io/npy_reader.hpp"

#include <cstring>
#include <fstream>
#include <limits>
#include <string_view>

#include "petit/common/io/binary_le.hpp"

namespace petit::common {

namespace {

std::size_t dtype_element_size(NpyDType dt) noexcept {
    switch (dt) {
    case NpyDType::UInt8: return 1u;
    case NpyDType::Int32: return 4u;
    case NpyDType::Float32: return 4u;
    case NpyDType::Float64: return 8u;
    case NpyDType::Unknown: return 0u;
    }
    return 0u;
}

NpyDType parse_descr_dtype(std::string_view descr) noexcept {
    if (descr == "|u1" || descr == "<u1" || descr == "u1") {
        return NpyDType::UInt8;
    }
    if (descr == "<i4" || descr == "i4") {
        return NpyDType::Int32;
    }
    if (descr == "<f4" || descr == "f4" || descr == "float32") {
        return NpyDType::Float32;
    }
    if (descr == "<f8" || descr == "f8" || descr == "float64") {
        return NpyDType::Float64;
    }
    return NpyDType::Unknown;
}

bool is_header_ws(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

struct ParsedNpyHeader {
    NpyDType dtype = NpyDType::Unknown;
    std::string descr;
    std::vector<std::size_t> shape;
    bool fortran_order = false;
    std::size_t payload_bytes = 0;
};

Result<ParsedNpyHeader> parse_header_dict(std::string_view header,
                                          std::size_t max_payload_bytes,
                                          std::size_t max_elements) {
    ParsedNpyHeader out{};

    // 解析 'fortran_order'（允许冒号前后存在任意空白）。
    if (const std::size_t fpos = header.find("fortran_order"); fpos != std::string_view::npos) {
        const std::size_t fcolon = header.find(':', fpos);
        if (fcolon == std::string_view::npos) {
            return Result<ParsedNpyHeader>::failure(ErrorCode::StorageIoFailed, "npy fortran_order 缺少冒号");
        }
        std::size_t vpos = fcolon + 1u;
        while (vpos < header.size() && is_header_ws(header[vpos])) {
            ++vpos;
        }
        if (header.compare(vpos, 4u, "True") == 0) {
            out.fortran_order = true;
        } else if (header.compare(vpos, 5u, "False") == 0) {
            out.fortran_order = false;
        } else {
            return Result<ParsedNpyHeader>::failure(ErrorCode::StorageIoFailed, "npy fortran_order 值无效");
        }
    }

    // 解析 'descr'。
    const std::size_t dpos = header.find("descr");
    if (dpos == std::string_view::npos) {
        return Result<ParsedNpyHeader>::failure(ErrorCode::StorageIoFailed, "npy 缺少 descr 字段");
    }
    const std::size_t dcolon = header.find(':', dpos);
    if (dcolon == std::string_view::npos) {
        return Result<ParsedNpyHeader>::failure(ErrorCode::StorageIoFailed, "npy descr 缺少冒号");
    }
    const std::size_t q1 = header.find_first_of("'\"", dcolon + 1u);
    if (q1 == std::string_view::npos) {
        return Result<ParsedNpyHeader>::failure(ErrorCode::StorageIoFailed, "npy descr 缺少引号");
    }
    const char quote = header[q1];
    const std::size_t q2 = header.find(quote, q1 + 1u);
    if (q2 == std::string_view::npos) {
        return Result<ParsedNpyHeader>::failure(ErrorCode::StorageIoFailed, "npy descr 引号未闭合");
    }
    out.descr.assign(header.substr(q1 + 1u, q2 - q1 - 1u));
    out.dtype = parse_descr_dtype(out.descr);
    if (out.dtype == NpyDType::Unknown) {
        return Result<ParsedNpyHeader>::failure(
            ErrorCode::StorageIoFailed, "不支持的 npy dtype: " + out.descr);
    }

    // 解析 'shape': (d0, d1, ...)。
    const std::size_t spos = header.find("shape");
    if (spos == std::string_view::npos) {
        return Result<ParsedNpyHeader>::failure(ErrorCode::StorageIoFailed, "npy 缺少 shape 字段");
    }
    const std::size_t lp = header.find('(', spos);
    if (lp == std::string_view::npos) {
        return Result<ParsedNpyHeader>::failure(ErrorCode::StorageIoFailed, "npy shape 缺少左括号");
    }
    const std::size_t rp = header.find(')', lp + 1u);
    if (rp == std::string_view::npos) {
        return Result<ParsedNpyHeader>::failure(ErrorCode::StorageIoFailed, "npy shape 缺少右括号");
    }

    const std::string_view tuple_str = header.substr(lp + 1u, rp - lp - 1u);
    std::size_t pos = 0;
    while (pos < tuple_str.size()) {
        while (pos < tuple_str.size() && (is_header_ws(tuple_str[pos]) || tuple_str[pos] == ',')) {
            ++pos;
        }
        if (pos >= tuple_str.size()) {
            break;
        }
        if (tuple_str[pos] < '0' || tuple_str[pos] > '9') {
            return Result<ParsedNpyHeader>::failure(ErrorCode::StorageIoFailed, "npy shape 含非法字符");
        }
        std::size_t dim = 0;
        while (pos < tuple_str.size() && tuple_str[pos] >= '0' && tuple_str[pos] <= '9') {
            const std::size_t digit = static_cast<std::size_t>(tuple_str[pos] - '0');
            if (dim > (std::numeric_limits<std::size_t>::max() - digit) / 10u) {
                return Result<ParsedNpyHeader>::failure(ErrorCode::StorageIoFailed, "npy shape 维度溢出");
            }
            dim = dim * 10u + digit;
            ++pos;
        }
        out.shape.push_back(dim);
    }
    if (out.shape.empty()) {
        return Result<ParsedNpyHeader>::failure(ErrorCode::StorageIoFailed, "npy shape 为空");
    }

    // 防乘法溢出计算总元素数与总载荷字节数。
    std::size_t total_elems = 1u;
    for (std::size_t d : out.shape) {
        if (d == 0u) {
            return Result<ParsedNpyHeader>::failure(ErrorCode::StorageIoFailed, "npy shape 含零维度");
        }
        if (total_elems > std::numeric_limits<std::size_t>::max() / d) {
            return Result<ParsedNpyHeader>::failure(ErrorCode::StorageIoFailed, "npy shape 元素总数溢出");
        }
        total_elems *= d;
    }
    if (max_elements > 0u && total_elems > max_elements) {
        return Result<ParsedNpyHeader>::failure(ErrorCode::StorageIoFailed, "npy 元素总数超出安全上限");
    }

    const std::size_t elem_size = dtype_element_size(out.dtype);
    if (elem_size == 0u || total_elems > std::numeric_limits<std::size_t>::max() / elem_size) {
        return Result<ParsedNpyHeader>::failure(ErrorCode::StorageIoFailed, "npy 载荷字节数溢出");
    }
    out.payload_bytes = total_elems * elem_size;
    if (out.payload_bytes > max_payload_bytes) {
        return Result<ParsedNpyHeader>::failure(ErrorCode::StorageIoFailed, "npy 载荷尺寸超出安全上限");
    }
    return Result<ParsedNpyHeader>::success(std::move(out));
}

bool parse_magic_and_header_span(const std::uint8_t* prefix,
                                 std::size_t prefix_size,
                                 std::size_t& out_header_offset,
                                 std::size_t& out_header_len,
                                 std::string& out_err) {
    if (prefix_size < 10u) {
        out_err = "npy 头部截断";
        return false;
    }
    if (prefix[0] != 0x93u || std::memcmp(prefix + 1, "NUMPY", 5) != 0) {
        out_err = "无效 npy 魔数";
        return false;
    }
    const std::uint8_t major = prefix[6];
    if (major == 1u) {
        out_header_len = static_cast<std::size_t>(read_le16(prefix + 8));
        out_header_offset = 10u;
    } else if (major == 2u || major == 3u) {
        if (prefix_size < 12u) {
            out_err = "npy v2/v3 头部截断";
            return false;
        }
        out_header_len = static_cast<std::size_t>(read_le32(prefix + 8));
        out_header_offset = 12u;
    } else {
        out_err = "不支持的 npy 版本";
        return false;
    }
    if (out_header_len == 0u || out_header_len > kMaxNpyHeaderBytes) {
        out_err = "npy 头部长度异常";
        return false;
    }
    return true;
}

} // namespace

std::size_t NpyBuffer::element_size() const noexcept {
    return dtype_element_size(dtype);
}

std::size_t NpyBuffer::total_elements() const noexcept {
    if (shape.empty()) {
        return 0u;
    }
    std::size_t total = 1u;
    for (std::size_t d : shape) {
        if (d == 0u || total > std::numeric_limits<std::size_t>::max() / d) {
            return 0u;
        }
        total *= d;
    }
    return total;
}

Result<NpyBuffer> parse_npy_buffer(const std::uint8_t* data,
                                   std::size_t size,
                                   std::size_t max_payload_bytes,
                                   std::size_t max_elements) {
    if (data == nullptr || size == 0u) {
        return Result<NpyBuffer>::failure(ErrorCode::StorageIoFailed, "npy 缓冲区为空");
    }
    std::size_t header_offset = 0;
    std::size_t header_len = 0;
    std::string err;
    if (!parse_magic_and_header_span(data, size, header_offset, header_len, err)) {
        return Result<NpyBuffer>::failure(ErrorCode::StorageIoFailed, std::move(err));
    }
    if (header_len > size - header_offset) {
        return Result<NpyBuffer>::failure(ErrorCode::StorageIoFailed, "npy 头部超出文件长度");
    }
    const std::string_view header(reinterpret_cast<const char*>(data + header_offset), header_len);
    auto parsed_hdr = parse_header_dict(header, max_payload_bytes, max_elements);
    if (!parsed_hdr.ok()) {
        return Result<NpyBuffer>::failure(parsed_hdr.code, parsed_hdr.error);
    }

    const std::size_t data_offset = header_offset + header_len;
    const std::size_t remain = size - data_offset;
    if (remain != parsed_hdr.value.payload_bytes) {
        return Result<NpyBuffer>::failure(ErrorCode::StorageIoFailed, "npy 载荷长度与 shape 不匹配");
    }

    NpyBuffer out{};
    out.dtype = parsed_hdr.value.dtype;
    out.descr = std::move(parsed_hdr.value.descr);
    out.shape = std::move(parsed_hdr.value.shape);
    out.fortran_order = parsed_hdr.value.fortran_order;
    out.raw_bytes.assign(data + data_offset, data + size);
    return Result<NpyBuffer>::success(std::move(out));
}

Result<NpyBuffer> load_npy_buffer(const std::filesystem::path& path,
                                  std::size_t max_payload_bytes,
                                  std::size_t max_elements) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return Result<NpyBuffer>::failure(
            ErrorCode::StorageIoFailed, "无法打开 npy 文件: " + path.string());
    }

    // 先读取前 8 字节魔数与版本号，再按版本读 2/4 字节头长，避免整文件预读畸形大文件。
    std::uint8_t prefix[12] = {};
    ifs.read(reinterpret_cast<char*>(prefix), 8);
    if (ifs.gcount() != 8) {
        return Result<NpyBuffer>::failure(
            ErrorCode::StorageIoFailed, "无效 npy 魔数: " + path.string());
    }
    const std::size_t len_bytes = (prefix[6] == 1u) ? 2u : ((prefix[6] == 2u || prefix[6] == 3u) ? 4u : 0u);
    if (len_bytes == 0u) {
        if (prefix[0] != 0x93u || std::memcmp(prefix + 1, "NUMPY", 5) != 0) {
            return Result<NpyBuffer>::failure(
                ErrorCode::StorageIoFailed, "无效 npy 魔数: " + path.string());
        }
        return Result<NpyBuffer>::failure(ErrorCode::StorageIoFailed, "不支持的 npy 版本");
    }
    ifs.read(reinterpret_cast<char*>(prefix + 8), static_cast<std::streamsize>(len_bytes));
    if (static_cast<std::size_t>(ifs.gcount()) != len_bytes) {
        return Result<NpyBuffer>::failure(ErrorCode::StorageIoFailed, "npy 头部长度字段截断");
    }

    std::size_t header_offset = 0;
    std::size_t header_len = 0;
    std::string err;
    if (!parse_magic_and_header_span(prefix, 8u + len_bytes, header_offset, header_len, err)) {
        return Result<NpyBuffer>::failure(ErrorCode::StorageIoFailed, std::move(err));
    }

    std::string header(header_len, '\0');
    ifs.read(header.data(), static_cast<std::streamsize>(header_len));
    if (static_cast<std::size_t>(ifs.gcount()) != header_len) {
        return Result<NpyBuffer>::failure(ErrorCode::StorageIoFailed, "npy 头部读取失败");
    }

    auto parsed_hdr = parse_header_dict(header, max_payload_bytes, max_elements);
    if (!parsed_hdr.ok()) {
        return Result<NpyBuffer>::failure(parsed_hdr.code, parsed_hdr.error);
    }

    const std::size_t payload_bytes = parsed_hdr.value.payload_bytes;
    NpyBuffer out{};
    out.dtype = parsed_hdr.value.dtype;
    out.descr = std::move(parsed_hdr.value.descr);
    out.shape = std::move(parsed_hdr.value.shape);
    out.fortran_order = parsed_hdr.value.fortran_order;
    out.raw_bytes.resize(payload_bytes);

    ifs.read(reinterpret_cast<char*>(out.raw_bytes.data()), static_cast<std::streamsize>(payload_bytes));
    if (static_cast<std::size_t>(ifs.gcount()) != payload_bytes) {
        return Result<NpyBuffer>::failure(ErrorCode::StorageIoFailed, "npy 数据载荷截断");
    }
    // 校验文件尾部无多余字节，确保与 shape * elem_size 严格一致。
    char extra = 0;
    if (ifs.read(&extra, 1) && ifs.gcount() > 0) {
        return Result<NpyBuffer>::failure(ErrorCode::StorageIoFailed, "npy 存在多余尾部字节");
    }

    return Result<NpyBuffer>::success(std::move(out));
}

} // namespace petit::common
