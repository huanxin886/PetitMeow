#include "ort_cache.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <system_error>
#include <vector>

#include "petit/common/runtime/runtime_env.hpp"
#include "petit/perception/onnx/model_probe.hpp"

#ifdef _WIN32
#include <process.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

#if (defined(__linux__) || defined(__ANDROID__)) && (defined(__aarch64__) || defined(__arm__))
#include <sys/auxv.h>
#if defined(__has_include)
#if __has_include(<asm/hwcap.h>)
#include <asm/hwcap.h>
#endif
#endif
#endif

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__GNUC__) || defined(__clang__)
#include <cpuid.h>
#endif
#endif

namespace petit::perception::onnx {

namespace {

constexpr std::string_view kOptOnnxSuffix = ".opt.onnx";
constexpr std::string_view kOptOnnxTmpMarker = ".opt.onnx.tmp.";

std::uint64_t fnv1a_update(std::uint64_t hash, const void* data, std::size_t n) noexcept {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < n; ++i) {
        hash ^= static_cast<std::uint64_t>(bytes[i]);
        hash *= 1099511628211ull;
    }
    return hash;
}

std::uint64_t fnv1a_update_field(std::uint64_t hash, std::string_view field) noexcept {
    constexpr std::uint8_t kSep = 0x1Fu;
    hash = fnv1a_update(hash, &kSep, 1u);
    if (!field.empty()) {
        hash = fnv1a_update(hash, field.data(), field.size());
    }
    return hash;
}

bool ends_with(std::string_view text, std::string_view suffix) noexcept {
    return text.size() >= suffix.size() &&
           text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string path_filename_utf8(const std::filesystem::path& p) {
    const auto u8 = p.filename().u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

void append_isa_part(std::string& out, std::string_view part) {
    if (!out.empty()) {
        out.push_back('-');
    }
    out.append(part);
}

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
void query_cpuid(std::uint32_t leaf,
                 std::uint32_t subleaf,
                 std::uint32_t& eax,
                 std::uint32_t& ebx,
                 std::uint32_t& ecx,
                 std::uint32_t& edx) noexcept {
    eax = 0u;
    ebx = 0u;
    ecx = 0u;
    edx = 0u;
#if defined(_MSC_VER)
    int regs[4] = {0, 0, 0, 0};
    __cpuidex(regs, static_cast<int>(leaf), static_cast<int>(subleaf));
    eax = static_cast<std::uint32_t>(regs[0]);
    ebx = static_cast<std::uint32_t>(regs[1]);
    ecx = static_cast<std::uint32_t>(regs[2]);
    edx = static_cast<std::uint32_t>(regs[3]);
#elif defined(__GNUC__) || defined(__clang__)
    unsigned int a = 0u, b = 0u, c = 0u, d = 0u;
    if (__get_cpuid_count(leaf, subleaf, &a, &b, &c, &d) != 0) {
        eax = a;
        ebx = b;
        ecx = c;
        edx = d;
    }
#endif
}

std::uint64_t read_xcr0_x86() noexcept {
#if defined(_MSC_VER)
    return static_cast<std::uint64_t>(_xgetbv(0));
#else
    std::uint32_t eax = 0u;
    std::uint32_t edx = 0u;
    // 直接发射 XGETBV 指令字节，避免通用 x86-64 编译目标缺少 -mxsave 时报编译错；调用前已校验 OSXSAVE 位。
    __asm__ __volatile__(".byte 0x0f, 0x01, 0xd0" : "=a"(eax), "=d"(edx) : "c"(0u));
    return (static_cast<std::uint64_t>(edx) << 32u) | static_cast<std::uint64_t>(eax);
#endif
}

X86IsaFlags probe_x86_isa_flags() noexcept {
    X86IsaFlags flags{};
    std::uint32_t max_leaf = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    query_cpuid(0u, 0u, max_leaf, ebx, ecx, edx);
    if (max_leaf < 1u) {
        return flags;
    }

    std::uint32_t eax1 = 0u, ebx1 = 0u, ecx1 = 0u, edx1 = 0u;
    query_cpuid(1u, 0u, eax1, ebx1, ecx1, edx1);
    flags.sse42 = (ecx1 & (1u << 20u)) != 0u;
    const bool osxsave = (ecx1 & (1u << 27u)) != 0u;
    const bool cpu_avx = (ecx1 & (1u << 28u)) != 0u;
    const bool cpu_fma = (ecx1 & (1u << 12u)) != 0u;
    const bool cpu_f16c = (ecx1 & (1u << 29u)) != 0u;

    bool os_avx = false;
    bool os_avx512 = false;
    if (osxsave) {
        const std::uint64_t xcr0 = read_xcr0_x86();
        os_avx = (xcr0 & 0x6ull) == 0x6ull;
        os_avx512 = os_avx && ((xcr0 & 0xE0ull) == 0xE0ull);
    }

    flags.avx = os_avx && cpu_avx;
    flags.fma = os_avx && cpu_fma;
    flags.f16c = os_avx && cpu_f16c;

    if (max_leaf >= 7u) {
        std::uint32_t eax7 = 0u, ebx7 = 0u, ecx7 = 0u, edx7 = 0u;
        query_cpuid(7u, 0u, eax7, ebx7, ecx7, edx7);
        flags.avx2 = os_avx && ((ebx7 & (1u << 5u)) != 0u);
        flags.avx512f = os_avx512 && ((ebx7 & (1u << 16u)) != 0u);
        flags.avx512vnni = os_avx512 && ((ecx7 & (1u << 11u)) != 0u);
        if (eax7 >= 1u) {
            std::uint32_t eax71 = 0u, ebx71 = 0u, ecx71 = 0u, edx71 = 0u;
            query_cpuid(7u, 1u, eax71, ebx71, ecx71, edx71);
            flags.avxvnni = os_avx && ((eax71 & (1u << 4u)) != 0u);
        }
    }
    return flags;
}
#endif

#if (defined(__linux__) || defined(__ANDROID__)) && defined(__aarch64__)
Arm64IsaFlags probe_arm64_isa_flags_auxv() noexcept {
    // 使用内核 ELF 辅助向量（getauxval）安全探测，避免在 Android SELinux 沙盒下访问 /proc/cpuinfo 被拒。
#ifndef AT_HWCAP
    constexpr unsigned long kAtHwcap = 16ul;
#else
    constexpr unsigned long kAtHwcap = AT_HWCAP;
#endif
#ifndef AT_HWCAP2
    constexpr unsigned long kAtHwcap2 = 26ul;
#else
    constexpr unsigned long kAtHwcap2 = AT_HWCAP2;
#endif
#ifndef HWCAP_ASIMDHP
    constexpr unsigned long kHwcapAsimdhp = 1ul << 10u;
#else
    constexpr unsigned long kHwcapAsimdhp = HWCAP_ASIMDHP;
#endif
#ifndef HWCAP_ASIMDDP
    constexpr unsigned long kHwcapAsimddp = 1ul << 20u;
#else
    constexpr unsigned long kHwcapAsimddp = HWCAP_ASIMDDP;
#endif
#ifndef HWCAP_SVE
    constexpr unsigned long kHwcapSve = 1ul << 22u;
#else
    constexpr unsigned long kHwcapSve = HWCAP_SVE;
#endif
#ifndef HWCAP2_I8MM
    constexpr unsigned long kHwcap2I8mm = 1ul << 13u;
#else
    constexpr unsigned long kHwcap2I8mm = HWCAP2_I8MM;
#endif
#ifndef HWCAP2_BF16
    constexpr unsigned long kHwcap2Bf16 = 1ul << 14u;
#else
    constexpr unsigned long kHwcap2Bf16 = HWCAP2_BF16;
#endif

    const unsigned long hwcap = ::getauxval(kAtHwcap);
    const unsigned long hwcap2 = ::getauxval(kAtHwcap2);
    Arm64IsaFlags flags{};
    flags.asimdhp = (hwcap & kHwcapAsimdhp) != 0ul;
    flags.asimddp = (hwcap & kHwcapAsimddp) != 0ul;
    flags.sve = (hwcap & kHwcapSve) != 0ul;
    flags.i8mm = (hwcap2 & kHwcap2I8mm) != 0ul;
    flags.bf16 = (hwcap2 & kHwcap2Bf16) != 0ul;
    return flags;
}
#endif

std::string compute_runtime_cpu_isa_fingerprint() {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    return format_x86_isa_fingerprint(probe_x86_isa_flags());
#elif (defined(__linux__) || defined(__ANDROID__)) && defined(__aarch64__)
    return format_arm64_isa_fingerprint(probe_arm64_isa_flags_auxv());
#elif (defined(__linux__) || defined(__ANDROID__)) && defined(__arm__)
#ifndef AT_HWCAP
    constexpr unsigned long kAtHwcap = 16ul;
#else
    constexpr unsigned long kAtHwcap = AT_HWCAP;
#endif
#ifndef HWCAP_NEON
    constexpr unsigned long kHwcapNeon = 1ul << 12u;
#else
    constexpr unsigned long kHwcapNeon = HWCAP_NEON;
#endif
#ifndef HWCAP_VFPv4
    constexpr unsigned long kHwcapVfpv4 = 1ul << 16u;
#else
    constexpr unsigned long kHwcapVfpv4 = HWCAP_VFPv4;
#endif
    const unsigned long hwcap = ::getauxval(kAtHwcap);
    std::string out;
    if ((hwcap & kHwcapNeon) != 0ul) append_isa_part(out, "neon");
    if ((hwcap & kHwcapVfpv4) != 0ul) append_isa_part(out, "vfpv4");
    return out.empty() ? std::string("arm-base") : out;
#elif defined(__aarch64__) || defined(_M_ARM64)
    return "neon";
#else
    return "generic";
#endif
}

} // namespace

std::string sanitize_ort_cache_token(std::string_view raw, std::size_t max_len) {
    std::string out;
    const std::size_t cap = (max_len > 0u) ? std::min(raw.size(), max_len) : raw.size();
    out.reserve(cap);
    for (std::size_t i = 0; i < cap; ++i) {
        const auto c = static_cast<unsigned char>(raw[i]);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    return out.empty() ? std::string("unknown") : out;
}

std::filesystem::path resolve_ort_cache_dir() {
    if (const auto env_dir = common::get_runtime_env("PETIT_ORT_CACHE_DIR");
        env_dir.has_value() && !env_dir->empty()) {
        return std::filesystem::path(*env_dir);
    }
    std::error_code tec;
    const std::filesystem::path tmp = std::filesystem::temp_directory_path(tec);
    if (tec || tmp.empty()) {
        return {};
    }
    return tmp / "petit_ort_opt_cache";
}

std::string_view detect_ort_runtime_abi_tag() noexcept {
#if defined(__ANDROID__)
#if defined(__aarch64__)
    return "arm64-v8a";
#elif defined(__arm__)
    return "armeabi-v7a";
#elif defined(__x86_64__)
    return "x86_64";
#elif defined(__i386__)
    return "x86";
#else
    return "android-unknown";
#endif
#elif defined(_WIN32)
#if defined(__x86_64__) || defined(_M_X64)
    return "win-x64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return "win-arm64";
#elif defined(__i386__) || defined(_M_IX86)
    return "win-x86";
#else
    return "win-unknown";
#endif
#elif defined(__APPLE__)
#if defined(__aarch64__)
    return "macos-arm64";
#elif defined(__x86_64__)
    return "macos-x64";
#else
    return "macos-unknown";
#endif
#elif defined(__linux__)
#if defined(__aarch64__)
    return "linux-arm64";
#elif defined(__x86_64__)
    return "linux-x64";
#elif defined(__arm__)
    return "linux-arm";
#elif defined(__i386__)
    return "linux-x86";
#else
    return "linux-unknown";
#endif
#else
    return "unknown-abi";
#endif
}

std::string format_arm64_isa_fingerprint(const Arm64IsaFlags& flags) {
    std::string out;
    if (flags.asimddp) append_isa_part(out, "dp");
    if (flags.i8mm) append_isa_part(out, "i8mm");
    if (flags.asimdhp) append_isa_part(out, "fp16");
    if (flags.bf16) append_isa_part(out, "bf16");
    if (flags.sve) append_isa_part(out, "sve");
    return out.empty() ? std::string("neon") : out;
}

std::string format_x86_isa_fingerprint(const X86IsaFlags& flags) {
    std::string out;
    if (flags.avx512f) {
        append_isa_part(out, "avx512");
        if (flags.avx512vnni) append_isa_part(out, "vnni512");
    } else if (flags.avx2) {
        append_isa_part(out, "avx2");
    } else if (flags.avx) {
        append_isa_part(out, "avx");
    } else if (flags.sse42) {
        append_isa_part(out, "sse42");
    }
    if (flags.avxvnni) append_isa_part(out, "avxvnni");
    if (flags.fma) append_isa_part(out, "fma");
    if (flags.f16c) append_isa_part(out, "f16c");
    return out.empty() ? std::string("x86-base") : out;
}

std::string detect_ort_cpu_isa_fingerprint() {
    static const std::string kCached = compute_runtime_cpu_isa_fingerprint();
    return kCached;
}

std::filesystem::path resolve_ort_opt_cache_path_with_context(
    const std::filesystem::path& model_path,
    ActiveExecutionProvider ep,
    std::string_view ort_version,
    const OrtCacheContext& ctx) {
    if (ctx.cache_dir.empty()) {
        return {};
    }
    std::error_code ec;
    const auto fsize = static_cast<std::uint64_t>(std::filesystem::file_size(model_path, ec));
    if (ec || fsize < 8u) {
        return {};
    }

    std::ifstream ifs(model_path, std::ios::binary);
    if (!ifs.is_open()) {
        return {};
    }
    constexpr std::size_t kChunk = 65536u;
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(std::min<std::uint64_t>(fsize, kChunk)));
    std::uint64_t hash = 14695981039346656037ull;
    hash = fnv1a_update(hash, &fsize, sizeof(fsize));
    std::uint64_t total_read = 0u;
    while (ifs) {
        ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = ifs.gcount();
        if (got <= 0) {
            break;
        }
        hash = fnv1a_update(hash, buf.data(), static_cast<std::size_t>(got));
        total_read += static_cast<std::uint64_t>(got);
    }
    if (total_read != fsize) {
        return {};
    }

    const std::string_view ep_str(active_ep_to_string(ep));
    const std::string_view abi_raw = ctx.abi_tag.empty() ? detect_ort_runtime_abi_tag() : std::string_view(ctx.abi_tag);
    const std::string isa_fallback = ctx.cpu_isa_fingerprint.empty() ? detect_ort_cpu_isa_fingerprint() : std::string();
    const std::string_view isa_raw = ctx.cpu_isa_fingerprint.empty() ? std::string_view(isa_fallback)
                                                                     : std::string_view(ctx.cpu_isa_fingerprint);

    hash = fnv1a_update_field(hash, ep_str);
    hash = fnv1a_update_field(hash, ort_version);
    hash = fnv1a_update_field(hash, abi_raw);
    hash = fnv1a_update_field(hash, isa_raw);

    char hex[17];
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(hash));
    const auto stem_u8 = model_path.stem().u8string();
    const std::string stem =
        sanitize_ort_cache_token(std::string_view(reinterpret_cast<const char*>(stem_u8.data()), stem_u8.size()));
    const std::string abi_tok = sanitize_ort_cache_token(abi_raw, 24u);
    const std::string isa_tok = sanitize_ort_cache_token(isa_raw, 40u);
    const std::string ver_tok = sanitize_ort_cache_token(ort_version, 24u);

    // SetOptimizedModelFilePath 在 ORT_ENABLE_ALL 下写出的是 ONNX protobuf（非 FlatBuffer .ort），用 .opt.onnx 后缀避免误解析。
    return ctx.cache_dir / (stem + "_" + hex + "_" + std::string(ep_str) + "_" + abi_tok + "_" + isa_tok + "_" +
                            ver_tok + ".opt.onnx");
}

std::filesystem::path resolve_ort_opt_cache_path(const std::filesystem::path& model_path,
                                                 ActiveExecutionProvider ep,
                                                 std::string_view ort_version) {
    OrtCacheContext ctx{};
    ctx.cache_dir = resolve_ort_cache_dir();
    ctx.abi_tag = std::string(detect_ort_runtime_abi_tag());
    ctx.cpu_isa_fingerprint = detect_ort_cpu_isa_fingerprint();
    return resolve_ort_opt_cache_path_with_context(model_path, ep, ort_version, ctx);
}

std::filesystem::path make_ort_cache_tmp_path(const std::filesystem::path& cache_file) {
    static std::atomic<std::uint64_t> seq{0};
#ifdef _WIN32
    const auto pid = static_cast<std::uint64_t>(::_getpid());
#else
    const auto pid = static_cast<std::uint64_t>(::getpid());
#endif
    const auto n = seq.fetch_add(1u, std::memory_order_relaxed) + 1u;
    std::filesystem::path tmp = cache_file;
    tmp += ".tmp." + std::to_string(pid) + "." + std::to_string(n);
    return tmp;
}

bool replace_ort_cache_file_atomic(const std::filesystem::path& src, const std::filesystem::path& dst) noexcept {
#ifdef _WIN32
    return ::MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    std::error_code ec;
    std::filesystem::rename(src, dst, ec);
    return !ec;
#endif
}

bool is_valid_ort_cache_file(const std::filesystem::path& cache_file) {
    if (cache_file.empty()) {
        return false;
    }
    const OnnxModelDescriptor desc = inspect_onnx_model_descriptor(cache_file);
    return desc.exists && desc.size_bytes >= 8u && desc.has_magic_ok;
}

OrtCachePruneStats prune_ort_cache_dir(const std::filesystem::path& cache_dir,
                                       const std::filesystem::path& protected_file,
                                       const OrtCachePruneLimits& limits) {
    OrtCachePruneStats stats{};
    std::error_code ec;
    if (cache_dir.empty() || !std::filesystem::is_directory(cache_dir, ec) || ec) {
        return stats;
    }

    struct CacheEntry {
        std::filesystem::path path;
        std::string filename;
        std::uint64_t size_bytes = 0;
        std::filesystem::file_time_type mtime{};
        bool is_protected = false;
    };

    const std::string protected_name = protected_file.empty() ? std::string() : path_filename_utf8(protected_file);
    const auto now_file_time = std::filesystem::file_time_type::clock::now();
    const auto stale_age = std::chrono::seconds(std::max<std::int64_t>(0, limits.stale_tmp_max_age_sec));

    std::vector<CacheEntry> entries;
    std::uint64_t total_bytes = 0;

    for (const auto& dirent :
         std::filesystem::directory_iterator(cache_dir, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (ec) {
            break;
        }
        std::error_code item_ec;
        if (!dirent.is_regular_file(item_ec) || item_ec) {
            continue;
        }
        const std::filesystem::path p = dirent.path();
        const std::string fname = path_filename_utf8(p);

        if (fname.find(kOptOnnxTmpMarker) != std::string::npos) {
            const auto mtime = dirent.last_write_time(item_ec);
            if (!item_ec && (now_file_time - mtime) >= stale_age) {
                std::error_code rm_ec;
                if (std::filesystem::remove(p, rm_ec) && !rm_ec) {
                    ++stats.removed_stale_tmp_files;
                }
            }
            continue;
        }
        if (!ends_with(fname, kOptOnnxSuffix)) {
            continue;
        }

        const auto fsize = static_cast<std::uint64_t>(dirent.file_size(item_ec));
        if (item_ec) {
            continue;
        }
        const auto mtime = dirent.last_write_time(item_ec);
        if (item_ec) {
            continue;
        }
        bool is_prot = (!protected_name.empty() && fname == protected_name);
        if (!is_prot && !protected_file.empty()) {
            std::error_code eq_ec;
            is_prot = std::filesystem::equivalent(p, protected_file, eq_ec) && !eq_ec;
        }

        total_bytes += fsize;
        entries.push_back(CacheEntry{p, fname, fsize, mtime, is_prot});
    }

    stats.remaining_cache_files = entries.size();
    stats.remaining_bytes = total_bytes;

    const bool over_files = (limits.max_files > 0u) && (stats.remaining_cache_files > limits.max_files);
    const bool over_bytes = (limits.max_total_bytes > 0u) && (stats.remaining_bytes > limits.max_total_bytes);
    if (!over_files && !over_bytes) {
        return stats;
    }

    std::sort(entries.begin(), entries.end(), [](const CacheEntry& a, const CacheEntry& b) {
        if (a.mtime != b.mtime) {
            return a.mtime < b.mtime;
        }
        return a.filename < b.filename;
    });

    for (const auto& entry : entries) {
        const bool still_over_files = (limits.max_files > 0u) && (stats.remaining_cache_files > limits.max_files);
        const bool still_over_bytes = (limits.max_total_bytes > 0u) && (stats.remaining_bytes > limits.max_total_bytes);
        if (!still_over_files && !still_over_bytes) {
            break;
        }
        if (entry.is_protected) {
            continue;
        }
        std::error_code rm_ec;
        if (std::filesystem::remove(entry.path, rm_ec) && !rm_ec) {
            ++stats.removed_cache_files;
            stats.removed_bytes += entry.size_bytes;
            --stats.remaining_cache_files;
            stats.remaining_bytes = (stats.remaining_bytes >= entry.size_bytes)
                                        ? (stats.remaining_bytes - entry.size_bytes)
                                        : 0u;
        }
    }

    return stats;
}

} // namespace petit::perception::onnx
