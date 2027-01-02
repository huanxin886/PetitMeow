#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

// 物理验证 L0 独立静态库 petit_common 零向上依赖（本目标仅链接 PRIVATE petit_common）。
#include "petit/common/io/atomic_file.hpp"
#include "petit/common/io/binary_le.hpp"
#include "petit/common/io/dir_quota.hpp"
#include "petit/common/io/npy_reader.hpp"
#include "petit/common/math/angle.hpp"
#include "petit/common/math/stats.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/sha256.hpp"
#include "petit/common/vision/color.hpp"
#include "petit/common/vision/mask_ops.hpp"

namespace {

namespace fs = std::filesystem;

int g_failures = 0;

void expect_true(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

struct TempDirGuard {
    fs::path path;

    explicit TempDirGuard(const char* prefix) {
        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / (std::string(prefix) + "_" + std::to_string(ticks));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }

    ~TempDirGuard() noexcept {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

std::string read_all_bytes(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return {};
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

int count_tmp_files(const fs::path& dir) {
    std::error_code ec;
    int cnt = 0;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.find(".tmp.") != std::string::npos || name.ends_with(".tmp")) {
            ++cnt;
        }
    }
    return cnt;
}

std::vector<std::uint8_t> make_npy_bytes(std::uint8_t major,
                                         std::string_view header_dict,
                                         const void* payload,
                                         std::size_t payload_bytes) {
    std::string header(header_dict);
    if (header.empty() || header.back() != '\n') {
        header.push_back('\n');
    }
    const std::size_t prefix_len = (major == 1u) ? 10u : 12u;
    while (((prefix_len + header.size()) % 16u) != 0u) {
        header.insert(header.end() - 1, ' ');
    }

    std::vector<std::uint8_t> out;
    out.reserve(prefix_len + header.size() + payload_bytes);
    out.push_back(0x93u);
    out.push_back('N');
    out.push_back('U');
    out.push_back('M');
    out.push_back('P');
    out.push_back('Y');
    out.push_back(major);
    out.push_back(0u);
    const std::size_t hlen = header.size();
    if (major == 1u) {
        out.push_back(static_cast<std::uint8_t>(hlen & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((hlen >> 8) & 0xFFu));
    } else {
        out.push_back(static_cast<std::uint8_t>(hlen & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((hlen >> 8) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((hlen >> 16) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((hlen >> 24) & 0xFFu));
    }
    out.insert(out.end(), header.begin(), header.end());
    if (payload_bytes > 0u && payload != nullptr) {
        const auto* p = static_cast<const std::uint8_t*>(payload);
        out.insert(out.end(), p, p + payload_bytes);
    }
    return out;
}

void test_sha256_hasher() {
    using namespace petit::common;

    // NIST FIPS 180-4 标准向量：空串 / "abc" / 56B / 112B / 1M 'a'
    expect_true(sha256_hex_lower("") ==
                    "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
                "sha256 NIST empty");
    expect_true(sha256_hex_lower("abc") ==
                    "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
                "sha256 NIST abc");

    const std::string_view v56 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    const std::string_view v112 =
        "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmno"
        "ijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu";
    expect_true(sha256_hex_lower(v56) ==
                    "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
                "sha256 NIST 56-byte");
    expect_true(sha256_hex_lower(v112) ==
                    "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1",
                "sha256 NIST 112-byte");

    // 流式分片 + reset() 复用 + 空切片安全
    Sha256Hasher hasher;
    hasher.update(nullptr, 0u);
    hasher.update(v56.substr(0, 13));
    hasher.update(v56.substr(13, 0));
    hasher.update(v56.substr(13, 27));
    hasher.update(v56.substr(40));
    expect_true(hasher.finish_hex() ==
                    "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
                "Sha256Hasher streaming 56-byte");

    hasher.reset();
    hasher.update("ab", 2);
    hasher.update(std::string_view("c"));
    const auto bytes = hasher.finish();
    expect_true(bytes[0] == 0xbau && bytes[1] == 0x78u && bytes[31] == 0xadu,
                "Sha256Hasher reset + finish bytes");

    // 1,000,000 个 'a'（不规则分块流式更新）
    hasher.reset();
    const std::string block(1000u, 'a');
    std::size_t remaining = 1000000u;
    const std::size_t chunks[5] = {1u, 7u, 63u, 64u, 1000u};
    std::size_t idx = 0;
    while (remaining > 0u) {
        const std::size_t take = std::min(remaining, chunks[idx % 5u]);
        hasher.update(block.data(), take);
        remaining -= take;
        ++idx;
    }
    expect_true(hasher.finish_hex() ==
                    "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0",
                "Sha256Hasher NIST 1M 'a'");
}

void test_atomic_file_write() {
    using namespace petit::common;

    TempDirGuard root("petit_test_atomic_file");
    std::string err;

    // Fast 模式：自动创建多级父目录 + 覆盖写（含变短）+ 零残留 .tmp
    const fs::path fast_target = root.path / "nested" / "sub" / "fast.json";
    expect_true(write_file_atomic(fast_target, std::string_view(R"({"v":1,"payload":"abcdef"})"),
                                  AtomicWriteMode::Fast, &err),
                "atomic Fast initial write");
    expect_true(err.empty(), "atomic Fast err empty on success");
    expect_true(read_all_bytes(fast_target) == R"({"v":1,"payload":"abcdef"})", "atomic Fast content");
    expect_true(count_tmp_files(fast_target.parent_path()) == 0, "atomic Fast no leftover tmp");

    expect_true(write_file_atomic(fast_target, std::string_view(R"({"v":2})"),
                                  AtomicWriteMode::Fast, &err),
                "atomic Fast overwrite shorter");
    expect_true(read_all_bytes(fast_target) == R"({"v":2})", "atomic Fast overwritten content");
    expect_true(count_tmp_files(fast_target.parent_path()) == 0, "atomic Fast overwrite no leftover tmp");

    // Durable 模式：二进制含 NUL 字节 + 覆盖 + 0 字节文件 + 零残留 .tmp
    const fs::path durable_target = root.path / "durable.bin";
    const std::array<std::uint8_t, 6> bin_data = {0x00u, 0x11u, 0x22u, 0x00u, 0xFFu, 0x7Fu};
    expect_true(write_file_atomic(durable_target, std::span<const std::uint8_t>(bin_data),
                                  AtomicWriteMode::Durable, &err),
                "atomic Durable binary write");
    const std::string read_bin = read_all_bytes(durable_target);
    expect_true(read_bin.size() == bin_data.size() &&
                    std::memcmp(read_bin.data(), bin_data.data(), bin_data.size()) == 0,
                "atomic Durable binary exact match");
    expect_true(count_tmp_files(root.path) == 0, "atomic Durable no leftover tmp");

    expect_true(write_file_atomic(durable_target, std::string_view("durable_v2"),
                                  AtomicWriteMode::Durable, &err),
                "atomic Durable overwrite");
    expect_true(read_all_bytes(durable_target) == "durable_v2", "atomic Durable overwritten content");

    expect_true(write_file_atomic(durable_target, std::string_view(""),
                                  AtomicWriteMode::Durable, &err),
                "atomic Durable empty write");
    expect_true(read_all_bytes(durable_target).empty(), "atomic Durable empty content");
    expect_true(count_tmp_files(root.path) == 0, "atomic Durable empty no leftover tmp");

    // 失败路径与 RAII 自动清理校验
    expect_true(!write_file_atomic(fs::path{}, std::string_view("x"), AtomicWriteMode::Fast, &err),
                "atomic rejects empty target path");
    expect_true(!err.empty(), "atomic empty path sets error");

    expect_true(!write_file_atomic(durable_target, nullptr, 4u, AtomicWriteMode::Fast, &err),
                "atomic rejects null data with non-zero size");

    const fs::path missing_parent_target = root.path / "no_such_dir" / "file.txt";
    expect_true(!write_file_atomic(missing_parent_target, std::string_view("x"),
                                   AtomicWriteMode::Fast, &err, /*create_parent_dirs=*/false),
                "atomic fails when create_parent_dirs=false and parent missing");

    const fs::path dir_target = root.path / "existing_dir";
    std::error_code ec;
    fs::create_directories(dir_target, ec);
    expect_true(!write_file_atomic(dir_target, std::string_view("should_fail"),
                                   AtomicWriteMode::Durable, &err),
                "atomic Durable fails when target is directory");
    expect_true(!err.empty(), "atomic directory target sets error");
    expect_true(count_tmp_files(root.path) == 0, "atomic failed replace cleans up temp file");

    // 显式测试 TempFileGuard 未 commit 时析构自动删除临时文件
    const fs::path manual_tmp = make_unique_temp_path(root.path / "guard_test.dat");
    {
        TempFileGuard guard(manual_tmp);
        expect_true(write_temp_file(guard.path, "abc", 3u, AtomicWriteMode::Fast, &err),
                    "write_temp_file succeeds");
        expect_true(fs::exists(manual_tmp, ec), "temp file exists before guard scope ends");
    }
    expect_true(!fs::exists(manual_tmp, ec), "TempFileGuard removes uncommitted temp file");

    // #1936 file_error_reason 中文脱敏原因映射与错误路径脱敏校验
    expect_true(file_error_reason(0) == "系统未提供错误码", "file_error_reason(0)");
    expect_true(file_error_reason(ENOSPC) == "磁盘空间不足", "file_error_reason(ENOSPC)");
    expect_true(file_error_reason(EACCES) == "访问被拒绝", "file_error_reason(EACCES)");
    expect_true(file_error_reason(EPERM) == "访问被拒绝", "file_error_reason(EPERM)");
    expect_true(file_error_reason(EBUSY) == "被别的程序占用", "file_error_reason(EBUSY)");
    expect_true(file_error_reason(EDEADLK) == "被别的程序占用，等了约 10 秒仍未释放", "file_error_reason(EDEADLK)");
    expect_true(file_error_reason(ENOENT) == "文件或目录不存在", "file_error_reason(ENOENT)");
    expect_true(file_error_reason(99999) == "系统错误 99999", "file_error_reason(unknown)");
    expect_true(file_error_reason_win32(0ul) == "系统未提供错误码", "file_error_reason_win32(0)");
    expect_true(file_error_reason_win32(112ul) == "磁盘空间不足", "file_error_reason_win32(ERROR_DISK_FULL)");
    expect_true(file_error_reason_win32(5ul) == "访问被拒绝", "file_error_reason_win32(ERROR_ACCESS_DENIED)");
    expect_true(file_error_reason_win32(32ul) == "被别的程序占用", "file_error_reason_win32(ERROR_SHARING_VIOLATION)");
    expect_true(file_error_reason_win32(2ul) == "文件或目录不存在", "file_error_reason_win32(ERROR_FILE_NOT_FOUND)");

    // 失败错误信息严禁泄露绝对路径、私密目录名、文件名或 .tmp 路径
    const fs::path secret_missing = root.path / "secret_user_1936" / "missing_parent" / "secret_target.json";
    err.clear();
    expect_true(!write_file_atomic(secret_missing, std::string_view("x"),
                                   AtomicWriteMode::Fast, &err, /*create_parent_dirs=*/false),
                "atomic missing parent fails cleanly");
    expect_true(!err.empty(), "atomic missing parent sets sanitized error");
    expect_true(err.find("secret_user_1936") == std::string::npos, "error must not leak parent dir name");
    expect_true(err.find("secret_target.json") == std::string::npos, "error must not leak target filename");
    expect_true(err.find(".tmp.") == std::string::npos, "error must not leak temp filename");
    expect_true(err.find("文件或目录不存在") != std::string::npos || err.find("系统错误") != std::string::npos,
                "error uses sanitized Chinese reason");

    err.clear();
    expect_true(!write_file_atomic(dir_target, std::string_view("x"), AtomicWriteMode::Durable, &err),
                "atomic dir target fails cleanly");
    expect_true(err.find("existing_dir") == std::string::npos, "dir target error must not leak dir name");
    expect_true(err.find(".tmp.") == std::string::npos, "dir target error must not leak temp path");
}

void test_npy_reader() {
    using namespace petit::common;

    TempDirGuard root("petit_test_npy");

    // 1. |u1 (v1) + <u1 (v2)
    const std::array<std::uint8_t, 6> u8_vals = {1u, 2u, 3u, 4u, 5u, 6u};
    const auto npy_u1 = make_npy_bytes(1u, "{'descr': '|u1', 'fortran_order': False, 'shape': (2, 3), }",
                                       u8_vals.data(), u8_vals.size());
    const auto res_u1 = parse_npy_buffer(npy_u1.data(), npy_u1.size());
    expect_true(res_u1.ok() && res_u1.value.dtype == NpyDType::UInt8 &&
                    res_u1.value.descr == "|u1" && !res_u1.value.fortran_order &&
                    res_u1.value.shape.size() == 2u && res_u1.value.shape[0] == 2u &&
                    res_u1.value.shape[1] == 3u && res_u1.value.total_elements() == 6u &&
                    res_u1.value.raw_bytes.size() == 6u && res_u1.value.raw_bytes[5] == 6u,
                "npy |u1 v1 parse");

    const auto npy_lu1 = make_npy_bytes(2u, "{'descr': '<u1', 'fortran_order' :   True, 'shape': (6,), }",
                                        u8_vals.data(), u8_vals.size());
    const auto res_lu1 = parse_npy_buffer(npy_lu1.data(), npy_lu1.size());
    expect_true(res_lu1.ok() && res_lu1.value.dtype == NpyDType::UInt8 &&
                    res_lu1.value.descr == "<u1" && res_lu1.value.fortran_order &&
                    res_lu1.value.shape.size() == 1u && res_lu1.value.shape[0] == 6u,
                "npy <u1 v2 + fortran_order whitespace parse");

    // 2. <i4
    const std::array<std::int32_t, 3> i4_vals = {-10, 0, 42000};
    const auto npy_i4 = make_npy_bytes(1u, "{'descr': '<i4', 'fortran_order': False, 'shape': (3,), }",
                                       i4_vals.data(), i4_vals.size() * sizeof(std::int32_t));
    const auto res_i4 = parse_npy_buffer(npy_i4.data(), npy_i4.size());
    expect_true(res_i4.ok() && res_i4.value.dtype == NpyDType::Int32 &&
                    res_i4.value.element_size() == 4u && res_i4.value.raw_bytes.size() == 12u,
                "npy <i4 parse");
    std::int32_t decoded_i4 = 0;
    if (res_i4.ok() && res_i4.value.raw_bytes.size() >= 12u) {
        std::memcpy(&decoded_i4, res_i4.value.raw_bytes.data() + 8u, sizeof(decoded_i4));
    }
    expect_true(decoded_i4 == 42000, "npy <i4 payload decode");

    // 3. <f4 与 <f8 走磁盘 load_npy_buffer
    const std::array<float, 2> f4_vals = {1.5f, -2.25f};
    const auto npy_f4 = make_npy_bytes(1u, "{'descr': '<f4', 'fortran_order': False, 'shape': (2,), }",
                                       f4_vals.data(), f4_vals.size() * sizeof(float));
    const fs::path f4_path = root.path / "f4.npy";
    expect_true(write_file_atomic(f4_path, std::span<const std::uint8_t>(npy_f4)), "write f4.npy");
    const auto res_f4 = load_npy_buffer(f4_path);
    expect_true(res_f4.ok() && res_f4.value.dtype == NpyDType::Float32 &&
                    res_f4.value.raw_bytes.size() == 8u,
                "load_npy_buffer <f4");

    const std::array<double, 2> f8_vals = {3.1415926535, -0.125};
    const auto npy_f8 = make_npy_bytes(1u, "{'descr': '<f8', 'fortran_order':\tFalse, 'shape': (1, 2), }",
                                       f8_vals.data(), f8_vals.size() * sizeof(double));
    const fs::path f8_path = root.path / "f8.npy";
    expect_true(write_file_atomic(f8_path, std::span<const std::uint8_t>(npy_f8)), "write f8.npy");
    const auto res_f8 = load_npy_buffer(f8_path);
    expect_true(res_f8.ok() && res_f8.value.dtype == NpyDType::Float64 &&
                    res_f8.value.raw_bytes.size() == 16u,
                "load_npy_buffer <f8");
    double decoded_f8 = 0.0;
    if (res_f8.ok() && res_f8.value.raw_bytes.size() >= 8u) {
        std::memcpy(&decoded_f8, res_f8.value.raw_bytes.data(), sizeof(decoded_f8));
    }
    expect_true(std::abs(decoded_f8 - 3.1415926535) < 1e-12, "load_npy_buffer <f8 decode");

    // 4. 异常头部、不支持 dtype、溢出、截断与多余字节全部拒绝
    const std::array<std::uint8_t, 16> bad_magic = {'B', 'A', 'D', 'M', 'A', 'G', 1, 0, 1, 0, '{', '}'};
    expect_true(!parse_npy_buffer(bad_magic.data(), bad_magic.size()).ok(), "npy rejects bad magic");

    const auto bad_ver = make_npy_bytes(4u, "{'descr': '|u1', 'fortran_order': False, 'shape': (1,), }",
                                        u8_vals.data(), 1u);
    expect_true(!parse_npy_buffer(bad_ver.data(), bad_ver.size()).ok(), "npy rejects unsupported version 4");

    const auto bad_dtype = make_npy_bytes(1u, "{'descr': '<u2', 'fortran_order': False, 'shape': (1,), }",
                                          u8_vals.data(), 2u);
    expect_true(!parse_npy_buffer(bad_dtype.data(), bad_dtype.size()).ok(), "npy rejects unsupported dtype");

    const auto zero_dim = make_npy_bytes(1u, "{'descr': '|u1', 'fortran_order': False, 'shape': (2, 0), }",
                                         nullptr, 0u);
    expect_true(!parse_npy_buffer(zero_dim.data(), zero_dim.size()).ok(), "npy rejects zero dimension");

    const auto shape_overflow = make_npy_bytes(
        1u, "{'descr': '<f8', 'fortran_order': False, 'shape': (99999999999999999999999999,), }", nullptr, 0u);
    expect_true(!parse_npy_buffer(shape_overflow.data(), shape_overflow.size()).ok(),
                "npy rejects decimal dimension overflow");

    const auto mul_overflow = make_npy_bytes(
        1u, "{'descr': '<f8', 'fortran_order': False, 'shape': (4294967296, 4294967296), }", nullptr, 0u);
    expect_true(!parse_npy_buffer(mul_overflow.data(), mul_overflow.size()).ok(),
                "npy rejects shape product overflow");

    const auto cap_exceeded = make_npy_bytes(
        1u, "{'descr': '|u1', 'fortran_order': False, 'shape': (6,), }", u8_vals.data(), u8_vals.size());
    expect_true(!parse_npy_buffer(cap_exceeded.data(), cap_exceeded.size(), /*max_payload_bytes=*/4u).ok(),
                "npy rejects payload exceeding max_payload_bytes");

    // max_elements 预检拦截（即便字节上限宽松，读盘/分配载荷前按元素总数拦截）
    expect_true(!parse_npy_buffer(cap_exceeded.data(), cap_exceeded.size(),
                                  kDefaultMaxNpyPayloadBytes, /*max_elements=*/4u)
                     .ok(),
                "parse_npy_buffer rejects shape exceeding max_elements");
    expect_true(!load_npy_buffer(f4_path, kDefaultMaxNpyPayloadBytes, /*max_elements=*/1u).ok(),
                "load_npy_buffer rejects file exceeding max_elements before payload alloc");
    expect_true(load_npy_buffer(f4_path, kDefaultMaxNpyPayloadBytes, /*max_elements=*/2u).ok(),
                "load_npy_buffer allows file at exact max_elements boundary");

    auto truncated = npy_u1;
    truncated.pop_back();
    expect_true(!parse_npy_buffer(truncated.data(), truncated.size()).ok(), "npy rejects truncated payload");

    auto trailing = npy_u1;
    trailing.push_back(0x00u);
    expect_true(!parse_npy_buffer(trailing.data(), trailing.size()).ok(), "npy rejects trailing bytes");
    const fs::path trailing_path = root.path / "trailing.npy";
    expect_true(write_file_atomic(trailing_path, std::span<const std::uint8_t>(trailing)), "write trailing.npy");
    expect_true(!load_npy_buffer(trailing_path).ok(), "load_npy_buffer rejects trailing bytes");

    // 畸形超大 header_len (v2: 0x00020000 > 65536)
    std::vector<std::uint8_t> huge_hdr = {0x93u, 'N', 'U', 'M', 'P', 'Y', 2u, 0u, 0x00u, 0x00u, 0x02u, 0x00u};
    expect_true(!parse_npy_buffer(huge_hdr.data(), huge_hdr.size()).ok(), "npy rejects oversized header_len");
    expect_true(!load_npy_buffer(root.path / "nonexistent.npy").ok(), "load_npy_buffer rejects missing file");
}

void test_mask_ops_and_absdiff() {
    using namespace petit;
    using namespace petit::common;

    Image a(10, 10, PixelFormat::Gray8, 0);
    Image b(10, 10, PixelFormat::Gray8, 0);
    a.row(2)[2] = 255u;
    a.row(2)[4] = 200u;
    b.row(2)[4] = 100u; // <= 127
    b.row(6)[8] = 255u;

    expect_true(mask_or_inplace(a, b.view(), 127u), "mask_or_inplace valid");
    expect_true(a.row(2)[2] == 255u && a.row(2)[4] == 200u && a.row(6)[8] == 255u,
                "mask_or_inplace threshold semantics");
    expect_true(mask_count_nonzero(a.view(), 0u) == 3, "mask_count_nonzero full");
    expect_true(mask_count_nonzero(a.view(), 0u, Rect{0, 0, 5, 5}) == 2, "mask_count_nonzero roi");

    // 质心（像素坐标与归一化坐标）
    const MaskCentroid c_all = mask_centroid_norm(a.view(), 127u);
    expect_true(c_all.valid && c_all.count == 3, "mask_centroid_norm valid count");
    expect_true(std::abs(c_all.cx_px - (14.0 / 3.0)) < 1e-9 &&
                    std::abs(c_all.cy_px - (10.0 / 3.0)) < 1e-9,
                "mask_centroid_norm pixel coords");
    expect_true(std::abs(c_all.cx_norm - (14.0 / 30.0)) < 1e-9 &&
                    std::abs(c_all.cy_norm - (10.0 / 30.0)) < 1e-9,
                "mask_centroid_norm normalized coords");

    // 差集（带阈值：100 <= 127 不清零 (2,4)，255 > 127 清零 (6,8)）
    expect_true(mask_subtract_inplace(a, b.view(), 127u), "mask_subtract_inplace valid");
    expect_true(a.row(2)[4] == 200u && a.row(6)[8] == 0u && mask_count_nonzero(a.view(), 0u) == 2,
                "mask_subtract_inplace threshold semantics");

    // 尺寸不匹配拒绝
    Image wrong_size(4, 4, PixelFormat::Gray8, 0);
    expect_true(!mask_or_inplace(a, wrong_size.view()), "mask_or_inplace rejects size mismatch");
    expect_true(!mask_subtract_inplace(a, wrong_size.view()), "mask_subtract_inplace rejects size mismatch");

    // 空掩膜质心保留回退值
    Image empty_mask(10, 10, PixelFormat::Gray8, 0);
    const MaskCentroid c_empty = mask_centroid_norm(empty_mask.view(), 0u, {}, 0.25, 0.75);
    expect_true(!c_empty.valid && c_empty.count == 0 &&
                    std::abs(c_empty.cx_norm - 0.25) < 1e-9 &&
                    std::abs(c_empty.cy_norm - 0.75) < 1e-9,
                "mask_centroid_norm fallback on empty mask");

    // mean_absdiff_roi_gray：Gray8 + BGR24 Rec.601 + ROI + step + fallback
    Image g1(8, 8, PixelFormat::Gray8, 100u);
    Image g2(8, 8, PixelFormat::Gray8, 100u);
    for (int y = 2; y < 6; ++y) {
        for (int x = 2; x < 6; ++x) {
            g2.row(y)[x] = 120u;
        }
    }
    expect_true(std::abs(mean_absdiff_roi_gray(g1.view(), g2.view(), Rect{2, 2, 4, 4}) - 20.0) < 1e-9,
                "mean_absdiff_roi_gray Gray8 ROI");
    expect_true(std::abs(mean_absdiff_roi_gray(g1.view(), g2.view(), Rect{0, 0, 8, 8}, 2) - 5.0) < 1e-9,
                "mean_absdiff_roi_gray Gray8 strided");

    Image bgr_black(4, 4, PixelFormat::BGR24, 0u);
    Image bgr_red(4, 4, PixelFormat::BGR24, 0u);
    bgr_red.fill_bgr(0u, 0u, 200u); // Rec.601 luma = 0.299 * 200 = 59.8
    expect_true(std::abs(mean_absdiff_roi_gray(bgr_black.view(), bgr_red.view()) -
                         luma_rec601(0u, 0u, 200u)) < 1e-9,
                "mean_absdiff_roi_gray BGR24 Rec.601 exact");
    expect_true(std::abs(mean_absdiff_roi_gray(bgr_red.view(), wrong_size.view(), {}, 1, 255.0) -
                         luma_rec601(0u, 0u, 200u)) < 1e-9,
                "mean_absdiff_roi_gray cross-channel BGR24 vs Gray8");
    expect_true(std::abs(mean_absdiff_roi_gray(g1.view(), wrong_size.view(), {}, 1, 255.0) - 255.0) < 1e-9,
                "mean_absdiff_roi_gray size mismatch returns fallback");
}

void test_math_text_binary_primitives() {
    using namespace petit::common;

    // wrap_rad_pi
    expect_true(std::abs(wrap_rad_pi(0.0)) < 1e-12, "wrap_rad_pi 0");
    expect_true(std::abs(wrap_rad_pi(-0.0)) < 1e-12 && !std::signbit(wrap_rad_pi(-0.0)), "wrap_rad_pi -0");
    expect_true(std::abs(wrap_rad_pi(kPi) - (-kPi)) < 1e-12, "wrap_rad_pi +pi -> -pi");
    expect_true(std::abs(wrap_rad_pi(-kPi) - (-kPi)) < 1e-12, "wrap_rad_pi -pi -> -pi");
    expect_true(std::abs(wrap_rad_pi(1.5 * kPi) - (-0.5 * kPi)) < 1e-12, "wrap_rad_pi 3pi/2");
    expect_true(std::abs(wrap_rad_pi(-1.5 * kPi) - (0.5 * kPi)) < 1e-12, "wrap_rad_pi -3pi/2");
    expect_true(std::abs(wrap_rad_pi(5.0 * kPi) - (-kPi)) < 1e-12, "wrap_rad_pi 5pi");
    expect_true(wrap_rad_pi(std::numeric_limits<double>::quiet_NaN()) == 0.0, "wrap_rad_pi NaN");
    expect_true(wrap_rad_pi(std::numeric_limits<double>::infinity()) == 0.0, "wrap_rad_pi Inf");

    // ieq_ascii & compact_ascii_ws
    expect_true(ieq_ascii("Coastal_Fishing", "coastal_fishing"), "ieq_ascii mixed case");
    expect_true(ieq_ascii("钓鱼AbC", "钓鱼aBc"), "ieq_ascii preserves UTF-8");
    expect_true(!ieq_ascii("abc", "abcd"), "ieq_ascii length mismatch");
    expect_true(!ieq_ascii("abc", "abd"), "ieq_ascii content mismatch");
    expect_true(compact_ascii_ws(" UID:\t 123\r\n456 \v\f 友邻 ") == "UID:123456友邻",
                "compact_ascii_ws strips ASCII ws only");

    // binary_le
    const std::uint8_t le_buf[4] = {0x34u, 0x12u, 0xCDu, 0xABu};
    expect_true(read_le16(le_buf) == 0x1234u, "read_le16");
    expect_true(read_le32(le_buf) == 0xABCD1234u, "read_le32");

    // median_small
    std::vector<double> empty_v;
    expect_true(median_small(empty_v) == 0.0, "median_small empty");
    std::vector<double> odd_v = {9.0, 1.0, 5.0, 3.0, 7.0};
    expect_true(std::abs(median_small(odd_v) - 5.0) < 1e-12, "median_small odd");
    expect_true(std::abs(median_small(std::vector<double>{10.0, 2.0, 8.0, 4.0}) - 6.0) < 1e-12,
                "median_small even");
}

void test_dir_quota() {
    using namespace petit::common;

    // 1. 空路径与不存在目录安全返回且零异常、零错误。
    {
        const DirQuotaStats empty_st = prune_directory_quota(fs::path{}, DirQuotaOptions{});
        expect_true(empty_st.removed_files == 0u && empty_st.errors == 0u, "dir_quota empty path");
        const DirQuotaStats missing_st =
            prune_directory_quota(fs::temp_directory_path() / "petit_nonexistent_dir_quota_xyz", DirQuotaOptions{});
        expect_true(missing_st.removed_files == 0u && missing_st.errors == 0u, "dir_quota missing dir");
    }

    TempDirGuard root("petit_test_dir_quota");
    const auto now_ft = fs::file_time_type::clock::now();
    auto write_file_sized = [&](const fs::path& p, std::size_t bytes, std::chrono::seconds age) {
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        std::string buf(bytes, 'Q');
        ofs.write(buf.data(), static_cast<std::streamsize>(buf.size()));
        ofs.close();
        fs::last_write_time(p, now_ft - age, ec);
    };

    // 2. max_files + (mtime ASC, filename ASC) + 大小写不敏感 allowed_suffixes + 不递归子目录 + 不删目录本身。
    {
        const fs::path d = root.path / "case_files";
        fs::create_directories(d);
        const fs::path f_a = d / "a_same.png";
        const fs::path f_b = d / "b_same.PNG";
        const fs::path f_c = d / "c_new.json";
        const fs::path f_d = d / "d_newest.png";
        const fs::path unrelated = d / "keep.txt";
        const fs::path sub_file = d / "nested" / "old_nested.png";

        write_file_sized(f_a, 100u, std::chrono::seconds(500));
        write_file_sized(f_b, 100u, std::chrono::seconds(500)); // 与 f_a 同 mtime，按 filename ASC 应先删 f_a
        write_file_sized(f_c, 100u, std::chrono::seconds(200));
        write_file_sized(f_d, 100u, std::chrono::seconds(50));
        write_file_sized(unrelated, 4096u, std::chrono::seconds(9999));
        write_file_sized(sub_file, 2048u, std::chrono::seconds(9999));

        // 若宿主机允许创建符号链接，校验严格跳过 symlink 且不删外部目标。
        const fs::path outside_target = root.path / "outside_target.png";
        write_file_sized(outside_target, 500u, std::chrono::seconds(9999));
        const fs::path sym_path = d / "aaa_link.png";
        std::error_code sym_ec;
        fs::create_symlink(outside_target, sym_path, sym_ec);
        const bool symlink_created = !sym_ec;

        DirQuotaOptions opts{};
        opts.max_files = 3u;
        opts.allowed_suffixes = {".png", ".json"};
        const DirQuotaStats st = prune_directory_quota(d, opts);

        expect_true(fs::is_directory(d), "dir_quota never removes dir itself");
        expect_true(st.removed_files == 1u, "dir_quota max_files removed count");
        expect_true(st.removed_bytes == 100u, "dir_quota max_files removed bytes");
        expect_true(st.remaining_files == 3u, "dir_quota max_files remaining count");
        expect_true(st.remaining_bytes == 300u, "dir_quota max_files remaining bytes");
        expect_true(st.errors == 0u, "dir_quota max_files zero errors");
        expect_true(!fs::exists(f_a), "dir_quota tie-breaks same mtime by filename ASC (removes a_same.png)");
        expect_true(fs::exists(f_b), "dir_quota keeps b_same.PNG with case-insensitive suffix match");
        expect_true(fs::exists(f_c) && fs::exists(f_d), "dir_quota keeps newer files");
        expect_true(fs::exists(unrelated), "dir_quota skips non-whitelisted suffix");
        expect_true(fs::exists(sub_file), "dir_quota does not recurse into subdirectories");
        if (symlink_created) {
            expect_true(fs::is_symlink(sym_path), "dir_quota skips symlink itself");
            expect_true(fs::exists(outside_target), "dir_quota never removes symlink target");
        }
    }

    // 3. max_total_bytes + protected_paths（支持完整路径与纯文件名）。
    {
        const fs::path d = root.path / "case_bytes";
        fs::create_directories(d);
        const fs::path p0 = d / "0_oldest_protected.png";
        const fs::path p1 = d / "1_protected_by_name.png";
        const fs::path p2 = d / "2_evict_me.png";
        const fs::path p3 = d / "3_newest.png";
        write_file_sized(p0, 1000u, std::chrono::seconds(400));
        write_file_sized(p1, 1000u, std::chrono::seconds(300));
        write_file_sized(p2, 1000u, std::chrono::seconds(200));
        write_file_sized(p3, 1000u, std::chrono::seconds(100));

        DirQuotaOptions opts{};
        opts.max_total_bytes = 3200u;
        opts.allowed_suffixes = {".png"};
        opts.protected_paths = {p0, fs::path("1_protected_by_name.png")};
        const DirQuotaStats st = prune_directory_quota(d, opts);

        expect_true(st.removed_files == 1u && st.removed_bytes == 1000u, "dir_quota bytes eviction count");
        expect_true(st.remaining_files == 3u && st.remaining_bytes == 3000u, "dir_quota bytes remaining");
        expect_true(fs::exists(p0), "dir_quota protects full path");
        expect_true(fs::exists(p1), "dir_quota protects filename-only entry");
        expect_true(!fs::exists(p2), "dir_quota evicts oldest unprotected file");
        expect_true(fs::exists(p3), "dir_quota keeps newest file");
    }

    // 4. max_age_sec + stale_tmp（过期 tmp 清理，新鲜 tmp 保留，超龄受保护文件豁免）。
    {
        const fs::path d = root.path / "case_age_tmp";
        fs::create_directories(d);
        const fs::path old_evict = d / "old_evict.opt.onnx";
        const fs::path old_prot = d / "old_protected.opt.onnx";
        const fs::path fresh_keep = d / "fresh_keep.opt.onnx";
        const fs::path stale_tmp = d / "crash.opt.onnx.tmp.101.1";
        const fs::path fresh_tmp = d / "inflight.opt.onnx.tmp.102.2";

        write_file_sized(old_evict, 600u, std::chrono::seconds(7200));
        write_file_sized(old_prot, 600u, std::chrono::seconds(7200));
        write_file_sized(fresh_keep, 600u, std::chrono::seconds(60));
        write_file_sized(stale_tmp, 256u, std::chrono::seconds(600));
        write_file_sized(fresh_tmp, 256u, std::chrono::seconds(15));

        DirQuotaOptions opts{};
        opts.max_age_sec = 3600;
        opts.stale_tmp_max_age_sec = 300;
        opts.tmp_marker = ".opt.onnx.tmp.";
        opts.allowed_suffixes = {".opt.onnx"};
        opts.protected_paths = {old_prot};

        const DirQuotaStats st = prune_directory_quota(d, opts);
        expect_true(st.removed_files == 1u && st.removed_bytes == 600u, "dir_quota max_age removed");
        expect_true(st.removed_tmp_files == 1u, "dir_quota stale_tmp removed");
        expect_true(st.remaining_files == 2u && st.remaining_bytes == 1200u, "dir_quota remaining excludes tmp");
        expect_true(st.errors == 0u, "dir_quota age+tmp zero errors");
        expect_true(!fs::exists(old_evict), "dir_quota removes expired file");
        expect_true(fs::exists(old_prot), "dir_quota preserves protected expired file");
        expect_true(fs::exists(fresh_keep), "dir_quota preserves fresh file");
        expect_true(!fs::exists(stale_tmp), "dir_quota removes stale tmp");
        expect_true(fs::exists(fresh_tmp), "dir_quota preserves fresh tmp");
    }
}

} // namespace

int main() {
    test_sha256_hasher();
    test_atomic_file_write();
    test_npy_reader();
    test_mask_ops_and_absdiff();
    test_math_text_binary_primitives();
    test_dir_quota();

    if (g_failures > 0) {
        std::cerr << "[test_common_io_dedup] FAILED: " << g_failures << " assertion(s)\n";
        return 1;
    }
    std::cout << "[test_common_io_dedup] ALL PASSED\n";
    return 0;
}
