#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include "petit/perception/onnx/ep_policy.hpp"

namespace petit::perception::onnx {

// 区分「首次从原始 .onnx 生成 .opt.onnx 缓存」与「命中已校验 .opt.onnx 缓存加载」，
// 用强类型枚举替代裸 bool，防止调用点误传导致命中缓存仍重复执行图优化。
enum class OrtCacheLoadMode : std::uint8_t {
    GenerateFromRawModel = 0,
    LoadPreOptimizedCache = 1,
};

// 返回与加载模式对应的 ORT GraphOptimizationLevel 原始整数值（0=ORT_DISABLE_ALL, 99=ORT_ENABLE_ALL）。
// ort_session.cpp 侧通过 static_assert 与 onnxruntime_c_api.h 枚举常量编译期双向锁死，避免本头文件暴露第三方 C API。
[[nodiscard]] constexpr int ort_graph_opt_level_for_mode(OrtCacheLoadMode mode) noexcept {
    return (mode == OrtCacheLoadMode::LoadPreOptimizedCache) ? 0 : 99;
}

// ARM64 运行期 SIMD 特性集合（对应 Linux/Android getauxval AT_HWCAP / AT_HWCAP2 位）。
struct Arm64IsaFlags {
    bool asimdhp = false; // FP16
    bool asimddp = false; // SDOT / UDOT dotprod
    bool i8mm = false;    // INT8 matrix multiply
    bool bf16 = false;    // BF16
    bool sve = false;     // SVE
};

// x86 / x86_64 运行期 SIMD 特性集合（对应 CPUID + OSXSAVE/XGETBV 状态）。
struct X86IsaFlags {
    bool sse42 = false;
    bool avx = false;
    bool avx2 = false;
    bool fma = false;
    bool f16c = false;
    bool avx512f = false;
    bool avx512vnni = false;
    bool avxvnni = false;
};

// 可注入缓存环境上下文，用于生产默认探测与单测离线构造多 ABI / 多 ISA 隔离场景。
struct OrtCacheContext {
    std::filesystem::path cache_dir;
    std::string abi_tag;
    std::string cpu_isa_fingerprint;
};

// 缓存目录自动淘汰上限：按文件数与总字节数双重封顶，防止版本升级或模型热更后无限膨胀。
struct OrtCachePruneLimits {
    std::size_t max_files = 32u;
    std::uint64_t max_total_bytes = 128ull * 1024ull * 1024ull; // 128 MiB
    std::int64_t stale_tmp_max_age_sec = 300;                   // 清理 5 分钟前的崩溃遗留 .tmp 文件
};

// 单次缓存目录清理的观测统计。
struct OrtCachePruneStats {
    std::size_t removed_cache_files = 0;
    std::size_t removed_stale_tmp_files = 0;
    std::uint64_t removed_bytes = 0;
    std::size_t remaining_cache_files = 0;
    std::uint64_t remaining_bytes = 0;
};

[[nodiscard]] std::string sanitize_ort_cache_token(std::string_view raw, std::size_t max_len = 64u);
[[nodiscard]] std::filesystem::path resolve_ort_cache_dir();

// 编译期 ABI 标识（如 arm64-v8a / armeabi-v7a / x86_64 / win-x64 / linux-x64）。
[[nodiscard]] std::string_view detect_ort_runtime_abi_tag() noexcept;

// 纯函数 ISA 指纹格式化，便于离线单测精确覆盖不同硬件特性组合。
[[nodiscard]] std::string format_arm64_isa_fingerprint(const Arm64IsaFlags& flags);
[[nodiscard]] std::string format_x86_isa_fingerprint(const X86IsaFlags& flags);

// 运行期安全探测当前 CPU ISA 指纹（进程内缓存一次）：
// Android/Linux ARM 走 getauxval(AT_HWCAP/AT_HWCAP2)，x86/x86_64 走 CPUID+XGETBV，全程零 /proc/cpuinfo 读取。
[[nodiscard]] std::string detect_ort_cpu_isa_fingerprint();

// 组装全文件 FNV-1a + EP + ORT 版本 + ABI + CPU ISA 指纹的 .opt.onnx 缓存路径。
[[nodiscard]] std::filesystem::path resolve_ort_opt_cache_path_with_context(
    const std::filesystem::path& model_path,
    ActiveExecutionProvider ep,
    std::string_view ort_version,
    const OrtCacheContext& ctx);

[[nodiscard]] std::filesystem::path resolve_ort_opt_cache_path(
    const std::filesystem::path& model_path,
    ActiveExecutionProvider ep,
    std::string_view ort_version);

[[nodiscard]] std::filesystem::path make_ort_cache_tmp_path(const std::filesystem::path& cache_file);
[[nodiscard]] bool replace_ort_cache_file_atomic(const std::filesystem::path& src,
                                                 const std::filesystem::path& dst) noexcept;
[[nodiscard]] bool is_valid_ort_cache_file(const std::filesystem::path& cache_file);

// 对缓存目录内的 *.opt.onnx 执行总量与文件数上限淘汰（按最后修改时间从旧到新），
// 始终保留 protected_file 且绝不删除非缓存文件；同时清理超时的崩溃遗留 *.opt.onnx.tmp.* 文件。
[[nodiscard]] OrtCachePruneStats prune_ort_cache_dir(
    const std::filesystem::path& cache_dir,
    const std::filesystem::path& protected_file = {},
    const OrtCachePruneLimits& limits = {});

} // namespace petit::perception::onnx
