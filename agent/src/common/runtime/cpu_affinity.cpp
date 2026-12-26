#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "petit/cpu_affinity.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/text/ascii_str.hpp"

#if defined(__linux__)
#include <sched.h>
#endif

namespace petit {
namespace {

constexpr int kMaxSupportedCpuId = 1024;

std::optional<int> parse_cpu_dir_index(std::string_view name) noexcept {
    if (name.size() <= 3u || name.substr(0, 3) != "cpu") {
        return std::nullopt;
    }
    int value = 0;
    for (std::size_t i = 3u; i < name.size(); ++i) {
        const char ch = name[i];
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        const int digit = ch - '0';
        if (value > (kMaxSupportedCpuId - 1 - digit) / 10) {
            return std::nullopt;
        }
        value = value * 10 + digit;
    }
    return value;
}

std::optional<std::uint64_t> parse_positive_u64(std::string_view raw) noexcept {
    const std::string_view trimmed = common::trim_ascii_view(raw);
    if (trimmed.empty()) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    constexpr std::uint64_t kMaxU64 = std::numeric_limits<std::uint64_t>::max();
    for (char ch : trimmed) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        const auto digit = static_cast<std::uint64_t>(ch - '0');
        if (value > (kMaxU64 - digit) / 10u) {
            return std::nullopt;
        }
        value = value * 10u + digit;
    }
    return (value > 0u) ? std::optional<std::uint64_t>(value) : std::nullopt;
}

std::optional<std::uint64_t> read_freq_file_khz(const std::filesystem::path& path) noexcept {
    std::error_code ec;
    if (path.empty() || !std::filesystem::is_regular_file(path, ec) || ec) {
        return std::nullopt;
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return std::nullopt;
    }
    char buf[64] = {};
    ifs.read(buf, sizeof(buf));
    const std::streamsize n = ifs.gcount();
    if (n <= 0) {
        return std::nullopt;
    }
    return parse_positive_u64(std::string_view(buf, static_cast<std::size_t>(n)));
}

} // namespace

CpuClusterPlan classify_cpu_clusters(const std::vector<CpuCoreInfo>& cores) {
    CpuClusterPlan plan{};
    if (cores.size() < 2u) {
        return plan;
    }

    // 清洗非法核号与零频率，并按 cpu_id 去重合并（保留较大合法频率），防止异常重复项扭曲频档分布。
    std::map<int, std::uint64_t> dedup;
    for (const CpuCoreInfo& c : cores) {
        if (c.cpu_id < 0 || c.cpu_id >= kMaxSupportedCpuId || c.max_freq_khz == 0u) {
            continue;
        }
        auto it = dedup.find(c.cpu_id);
        if (it == dedup.end()) {
            dedup.emplace(c.cpu_id, c.max_freq_khz);
        } else if (c.max_freq_khz > it->second) {
            it->second = c.max_freq_khz;
        }
    }
    if (dedup.size() < 2u) {
        return plan;
    }

    // 收集去重升序频档（Android sysfs cpuinfo_max_freq 同一物理簇共享 policy，值精确相等；
    // 如骁龙 8 Gen 3 的 3302400 vs 3148800 仅差 4.6%，须严格按精确频档区分 Prime 与中核）。
    std::vector<std::uint64_t> freqs;
    freqs.reserve(dedup.size());
    for (const auto& [cpu_id, freq] : dedup) {
        (void)cpu_id;
        freqs.push_back(freq);
    }
    std::sort(freqs.begin(), freqs.end());
    freqs.erase(std::unique(freqs.begin(), freqs.end()), freqs.end());
    plan.distinct_freqs_khz = freqs;

    if (freqs.size() < 2u) {
        // 同构单簇（全部核心最高频一致），无需人为限制调度器。
        return plan;
    }

    const std::uint64_t min_freq = freqs.front();
    const std::uint64_t max_freq = freqs.back();
    if (freqs.size() >= 3u) {
        // >=3 档频异构（如 1+5+2 / 1+3+2+2 / 1+4+3 / 1+3+4）：
        // 避开最高频 Prime 超大核（防 Turbo 升压功耗暴涨及抢前台 3D 游戏线程）
        // 并避开最低频 Little 小核（防 A520 等小核引发 411ms 推理长尾），保留全部中核集群。
        for (const auto& [cpu_id, freq] : dedup) {
            if (freq > min_freq && freq < max_freq) {
                plan.preferred_cpus.push_back(cpu_id);
            }
        }
        if (!plan.preferred_cpus.empty()) {
            plan.strategy = CpuClusterStrategy::MidTierExcludePrimeAndLittle;
        }
        return plan;
    }

    // 2 档频异构（如 4+4 / 2+6 大+小）：避开最低频小核，选择高频性能核集群。
    for (const auto& [cpu_id, freq] : dedup) {
        if (freq == max_freq) {
            plan.preferred_cpus.push_back(cpu_id);
        }
    }
    if (!plan.preferred_cpus.empty()) {
        plan.strategy = CpuClusterStrategy::BigTierExcludeLittle;
    }
    return plan;
}

std::vector<CpuCoreInfo> read_cpu_core_infos_from_dir(const std::filesystem::path& sys_cpu_dir) {
    std::vector<CpuCoreInfo> out;
    std::error_code ec;
    if (sys_cpu_dir.empty() || !std::filesystem::is_directory(sys_cpu_dir, ec) || ec) {
        return out;
    }

    for (const auto& entry : std::filesystem::directory_iterator(sys_cpu_dir, ec)) {
        if (ec) {
            break;
        }
        std::error_code d_ec;
        if (!entry.is_directory(d_ec) || d_ec) {
            continue;
        }
        const std::string dir_name = entry.path().filename().string();
        const auto cpu_id = parse_cpu_dir_index(dir_name);
        if (!cpu_id.has_value()) {
            continue;
        }
        const std::filesystem::path cpufreq_dir = entry.path() / "cpufreq";
        auto freq = read_freq_file_khz(cpufreq_dir / "cpuinfo_max_freq");
        if (!freq.has_value()) {
            freq = read_freq_file_khz(cpufreq_dir / "scaling_max_freq");
        }
        if (freq.has_value()) {
            out.push_back(CpuCoreInfo{*cpu_id, *freq});
        }
    }

    std::sort(out.begin(), out.end(),
              [](const CpuCoreInfo& a, const CpuCoreInfo& b) { return a.cpu_id < b.cpu_id; });
    return out;
}

const CpuClusterPlan& cached_device_cpu_cluster_plan() {
    static const CpuClusterPlan kPlan = []() {
#if defined(__linux__)
        const auto infos = read_cpu_core_infos_from_dir(std::filesystem::path("/sys/devices/system/cpu"));
        return classify_cpu_clusters(infos);
#else
        return CpuClusterPlan{};
#endif
    }();
    return kPlan;
}

bool is_cpu_affinity_enabled_by_env() noexcept {
    const auto raw = common::get_runtime_env("PETIT_CPU_AFFINITY");
    if (!raw.has_value() || raw->empty()) {
        return true;
    }
    const std::string low = common::to_lower_ascii(common::trim_ascii_view(*raw));
    if (low == "0" || low == "off" || low == "false" || low == "disable" || low == "disabled") {
        return false;
    }
    return true;
}

ScopedCpuAffinity::ScopedCpuAffinity() noexcept {
    if (!is_cpu_affinity_enabled_by_env()) {
        return;
    }
    const CpuClusterPlan& plan = cached_device_cpu_cluster_plan();
    if (!plan.active()) {
        return;
    }
    try_apply(plan.preferred_cpus);
}

ScopedCpuAffinity::ScopedCpuAffinity(const std::vector<int>& preferred_cpus,
                                     bool respect_env) noexcept {
    if (preferred_cpus.empty()) {
        return;
    }
    if (respect_env && !is_cpu_affinity_enabled_by_env()) {
        return;
    }
    try_apply(preferred_cpus);
}

void ScopedCpuAffinity::try_apply(const std::vector<int>& preferred_cpus) noexcept {
#if defined(__linux__)
    static_assert(sizeof(cpu_set_t) <= sizeof(saved_mask_storage_),
                  "saved_mask_storage_ must fit platform cpu_set_t");
    static_assert(alignof(cpu_set_t) <= alignof(std::max_align_t),
                  "saved_mask_storage_ alignment must satisfy cpu_set_t");

    cpu_set_t orig_mask;
    CPU_ZERO(&orig_mask);
    if (::sched_getaffinity(0, sizeof(orig_mask), &orig_mask) != 0) {
        return;
    }

    // 仅取目标核心与当前线程允许核心（cgroup/cpuset）的交集，避免被内核因超集拒绝或突破系统隔离。
    cpu_set_t target_mask;
    CPU_ZERO(&target_mask);
    int intersected_count = 0;
    for (int cpu_id : preferred_cpus) {
        if (cpu_id >= 0 && cpu_id < CPU_SETSIZE && CPU_ISSET(cpu_id, &orig_mask)) {
            CPU_SET(cpu_id, &target_mask);
            ++intersected_count;
        }
    }
    if (intersected_count <= 0) {
        return;
    }
    if (std::memcmp(&orig_mask, &target_mask, sizeof(orig_mask)) == 0) {
        return;
    }
    if (::sched_setaffinity(0, sizeof(target_mask), &target_mask) != 0) {
        // 权限受限（SELinux/seccomp）或核心临时 offline 时静默降级，零副作用。
        return;
    }
    std::memcpy(saved_mask_storage_, &orig_mask, sizeof(orig_mask));
    applied_ = true;
#else
    (void)preferred_cpus;
#endif
}

ScopedCpuAffinity::~ScopedCpuAffinity() noexcept {
#if defined(__linux__)
    if (applied_) {
        cpu_set_t orig_mask;
        std::memcpy(&orig_mask, saved_mask_storage_, sizeof(orig_mask));
        (void)::sched_setaffinity(0, sizeof(orig_mask), &orig_mask);
    }
#endif
}

} // namespace petit
