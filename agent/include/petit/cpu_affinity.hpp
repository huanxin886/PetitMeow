#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <vector>

namespace petit {

// 单颗逻辑 CPU 的拓扑频率摘要（用于大小核异构分簇，便于宿主机纯函数单测覆盖全机型）。
struct CpuCoreInfo {
    int cpu_id = -1;
    std::uint64_t max_freq_khz = 0; // 来自 cpuinfo_max_freq（kHz），0 表示缺失或无效
};

// 异构多核推理亲和性选核策略。
enum class CpuClusterStrategy : std::uint8_t {
    None = 0,                         // 同构单簇、有效核不足或输入非法（不绑定亲和性）
    MidTierExcludePrimeAndLittle = 1, // >=3 档频异构（如 1+5+2 / 1+3+2+2 / 1+4+3）：选中核，避开 Prime 超大核与 Little 小核
    BigTierExcludeLittle = 2,         // 2 档频异构（如 4+4 / 2+6 大+小）：避开最低频小核，选高频性能核
};

// 将异构分簇策略映射为稳定 ASCII 策略名，供诊断汇总与日志复用。
[[nodiscard]] constexpr const char* cpu_cluster_strategy_name(CpuClusterStrategy strategy) noexcept {
    switch (strategy) {
    case CpuClusterStrategy::None: return "none";
    case CpuClusterStrategy::MidTierExcludePrimeAndLittle: return "mid_tier";
    case CpuClusterStrategy::BigTierExcludeLittle: return "big_tier";
    }
    return "none";
}

// 分簇决策结果。
struct CpuClusterPlan {
    CpuClusterStrategy strategy = CpuClusterStrategy::None;
    std::vector<int> preferred_cpus;               // 升序去重后的目标亲和 CPU ID 列表
    std::vector<std::uint64_t> distinct_freqs_khz; // 升序排列的合法频档（用于诊断与测试）

    [[nodiscard]] bool active() const noexcept {
        return strategy != CpuClusterStrategy::None && !preferred_cpus.empty();
    }
};

// 纯函数：按核心最高频识别异构集群并输出推荐推理核集。
// - 过滤非法 cpu_id（< 0 或 >= 1024）与 max_freq_khz == 0；重复 cpu_id 去重并取较大频；
// - >=3 档频（如 1+5+2、1+3+2+2、1+3+4）：剔除最高频 Prime 与最低频 Little，保留全部中核；
// - 2 档频（如 4+4、2+6）：剔除最低频小核，保留性能核；
// - 单簇同构或有效核 < 2：返回 None。
[[nodiscard]] CpuClusterPlan classify_cpu_clusters(const std::vector<CpuCoreInfo>& cores);

// 扫描指定 sysfs CPU 目录下的 cpu[0-9]+/cpufreq/{cpuinfo_max_freq,scaling_max_freq}。
[[nodiscard]] std::vector<CpuCoreInfo> read_cpu_core_infos_from_dir(
    const std::filesystem::path& sys_cpu_dir);

// 进程级缓存的当前设备 CPU 集群方案（Linux/Android 首次探测 /sys/devices/system/cpu，其他平台返回 None）。
[[nodiscard]] const CpuClusterPlan& cached_device_cpu_cluster_plan();

// 查询环境变量 PETIT_CPU_AFFINITY 开关（默认开启；设为 0/off/false/disable/disabled 时一键关闭）。
[[nodiscard]] bool is_cpu_affinity_enabled_by_env() noexcept;

// RAII 作用域线程 CPU 亲和性守卫：
// - Linux/Android 且存在有效异构目标核集时，将当前线程收窄至 (目标核集 ∩ 当前允许核集)，
//   既在 ORT CreateSession 期间令新建线程池 worker 继承中核掩码，又在 Run 期间保护主推理线程；
// - 析构自动恢复原掩码；权限不足/系统调用失败/交集为空/非 Linux 平台均静默降级零副作用。
class ScopedCpuAffinity {
public:
    ScopedCpuAffinity() noexcept;
    explicit ScopedCpuAffinity(const std::vector<int>& preferred_cpus,
                               bool respect_env = true) noexcept;
    ~ScopedCpuAffinity() noexcept;

    ScopedCpuAffinity(const ScopedCpuAffinity&) = delete;
    ScopedCpuAffinity& operator=(const ScopedCpuAffinity&) = delete;
    ScopedCpuAffinity(ScopedCpuAffinity&&) = delete;
    ScopedCpuAffinity& operator=(ScopedCpuAffinity&&) = delete;

    [[nodiscard]] bool applied() const noexcept { return applied_; }

private:
    void try_apply(const std::vector<int>& preferred_cpus) noexcept;

    bool applied_ = false;
#if defined(__linux__)
    // 隐藏平台 cpu_set_t 具体定义，避免公共头文件引入 <sched.h> 宏污染。
    alignas(std::max_align_t) unsigned char saved_mask_storage_[256]{};
#endif
};

} // namespace petit
