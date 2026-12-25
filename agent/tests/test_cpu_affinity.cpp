#include "test_framework.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

// 物理验证 L0 独立隔离：仅依赖 petit_common，不引入任何 L1/L2/L3 头文件。
#include "petit/cpu_affinity.hpp"

namespace {

namespace fs = std::filesystem;

class ScopedEnvGuard {
public:
    ScopedEnvGuard(const char* key, std::optional<std::string> next_val) : key_(key) {
        if (const char* old = std::getenv(key); old != nullptr) {
            prev_ = std::string(old);
        }
        apply(next_val);
    }
    ~ScopedEnvGuard() { apply(prev_); }

private:
    void apply(const std::optional<std::string>& val) {
#ifdef _WIN32
        _putenv_s(key_.c_str(), val.has_value() ? val->c_str() : "");
#else
        if (val.has_value()) {
            setenv(key_.c_str(), val->c_str(), 1);
        } else {
            unsetenv(key_.c_str());
        }
#endif
    }

    std::string key_;
    std::optional<std::string> prev_;
};

struct ScopedTempDir {
    fs::path path;

    explicit ScopedTempDir(const std::string& tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("petit_cpu_affinity_test_" + tag + "_" + std::to_string(stamp));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void write_text_file(const fs::path& p, const std::string& text) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
}

} // namespace

PETIT_TEST(ClassifyCpuClustersMultiTierTopologies) {
    using namespace petit;

    // 1. 4 簇旗舰 SoC（骁龙 8 Gen 3 RMX3888 实机拓扑 1+3+2+2）：
    //    剔除 A520 小核 (cpu0,1) 与 X4 Prime 超大核 (cpu7)，选中全部 5 颗 A720 中核 (cpu2..6)。
    {
        const std::vector<CpuCoreInfo> s8g3 = {
            {0, 2265600}, {1, 2265600},
            {2, 2956800}, {3, 2956800},
            {4, 3148800}, {5, 3148800}, {6, 3148800},
            {7, 3302400},
        };
        const CpuClusterPlan plan = classify_cpu_clusters(s8g3);
        EXPECT_TRUE(plan.active());
        EXPECT_EQ(plan.strategy, CpuClusterStrategy::MidTierExcludePrimeAndLittle);
        EXPECT_EQ(plan.distinct_freqs_khz.size(), std::size_t{4});
        const std::vector<int> expected = {2, 3, 4, 5, 6};
        EXPECT_TRUE(plan.preferred_cpus == expected);
    }

    // 2. 3 簇典型拓扑（1+5+2，如 2 小 + 5 中 + 1 超大，乱序输入仍返回升序核号）。
    {
        const std::vector<CpuCoreInfo> topo_1_5_2 = {
            {7, 3300000}, {0, 2000000}, {5, 2900000}, {1, 2000000},
            {2, 2900000}, {6, 2900000}, {3, 2900000}, {4, 2900000},
        };
        const CpuClusterPlan plan = classify_cpu_clusters(topo_1_5_2);
        EXPECT_TRUE(plan.active());
        EXPECT_EQ(plan.strategy, CpuClusterStrategy::MidTierExcludePrimeAndLittle);
        EXPECT_EQ(plan.distinct_freqs_khz.size(), std::size_t{3});
        const std::vector<int> expected = {2, 3, 4, 5, 6};
        EXPECT_TRUE(plan.preferred_cpus == expected);
    }

    // 3. 3 簇经典拓扑（1+3+4，如骁龙 8 Gen 1 / 888）：选中 3 颗中核 (cpu4,5,6)。
    {
        const std::vector<CpuCoreInfo> topo_1_3_4 = {
            {0, 1804800}, {1, 1804800}, {2, 1804800}, {3, 1804800},
            {4, 2496000}, {5, 2496000}, {6, 2496000},
            {7, 2995200},
        };
        const CpuClusterPlan plan = classify_cpu_clusters(topo_1_3_4);
        EXPECT_TRUE(plan.active());
        EXPECT_EQ(plan.strategy, CpuClusterStrategy::MidTierExcludePrimeAndLittle);
        const std::vector<int> expected = {4, 5, 6};
        EXPECT_TRUE(plan.preferred_cpus == expected);
    }

    // 4. 2 簇大+小（4+4 与 2+6）：避开最低频小核，选择性能核集群。
    {
        const std::vector<CpuCoreInfo> topo_4_4 = {
            {0, 1800000}, {1, 1800000}, {2, 1800000}, {3, 1800000},
            {4, 2400000}, {5, 2400000}, {6, 2400000}, {7, 2400000},
        };
        const CpuClusterPlan plan = classify_cpu_clusters(topo_4_4);
        EXPECT_TRUE(plan.active());
        EXPECT_EQ(plan.strategy, CpuClusterStrategy::BigTierExcludeLittle);
        const std::vector<int> expected = {4, 5, 6, 7};
        EXPECT_TRUE(plan.preferred_cpus == expected);
    }
    {
        const std::vector<CpuCoreInfo> topo_2_6 = {
            {0, 1800000}, {1, 1800000}, {2, 1800000},
            {3, 1800000}, {4, 1800000}, {5, 1800000},
            {6, 2600000}, {7, 2600000},
        };
        const CpuClusterPlan plan = classify_cpu_clusters(topo_2_6);
        EXPECT_TRUE(plan.active());
        EXPECT_EQ(plan.strategy, CpuClusterStrategy::BigTierExcludeLittle);
        const std::vector<int> expected = {6, 7};
        EXPECT_TRUE(plan.preferred_cpus == expected);
    }
}

PETIT_TEST(ClassifyCpuClustersHomogeneousAndInvalidInputs) {
    using namespace petit;

    // 1. 同构单簇（桌面 CPU / 模拟器）：不做亲和性绑定。
    {
        const std::vector<CpuCoreInfo> homo = {
            {0, 3200000}, {1, 3200000}, {2, 3200000}, {3, 3200000},
        };
        const CpuClusterPlan plan = classify_cpu_clusters(homo);
        EXPECT_FALSE(plan.active());
        EXPECT_EQ(plan.strategy, CpuClusterStrategy::None);
        EXPECT_TRUE(plan.preferred_cpus.empty());
        EXPECT_EQ(plan.distinct_freqs_khz.size(), std::size_t{1});
    }

    // 2. 空输入、单核、全非法 cpu_id / 0 频率、越界核号均安全返回 None。
    EXPECT_FALSE(classify_cpu_clusters({}).active());
    EXPECT_FALSE(classify_cpu_clusters({{0, 2400000}}).active());
    EXPECT_FALSE(classify_cpu_clusters({{-1, 2400000}, {1024, 3000000}, {0, 0}, {1, 0}}).active());

    // 3. 重复 cpu_id 去重（按较大合法频率合并）+ 混入非法条目仍稳定得出正确中核集。
    {
        const std::vector<CpuCoreInfo> noisy = {
            {-2, 9999999},
            {2048, 8888888},
            {0, 0},
            {0, 1800000},
            {0, 1800000},
            {1, 2400000},
            {1, 2600000}, // 去重取 2600000
            {2, 2600000},
            {3, 3200000},
        };
        const CpuClusterPlan plan = classify_cpu_clusters(noisy);
        EXPECT_TRUE(plan.active());
        EXPECT_EQ(plan.strategy, CpuClusterStrategy::MidTierExcludePrimeAndLittle);
        const std::vector<int> expected = {1, 2};
        EXPECT_TRUE(plan.preferred_cpus == expected);
    }
}

PETIT_TEST(ReadSysfsCpuCoreInfosEnvSwitchAndScopedGuard) {
    using namespace petit;

    // 1. 模拟 Android /sys/devices/system/cpu 目录：同时测试 cpuinfo_max_freq、scaling_max_freq 回退与杂项忽略。
    ScopedTempDir tmp("sysfs");
    const fs::path sys_cpu = tmp.path / "cpu";
    write_text_file(sys_cpu / "cpu0/cpufreq/cpuinfo_max_freq", "2265600\n");
    write_text_file(sys_cpu / "cpu1/cpufreq/scaling_max_freq", "2265600\r\n"); // 无 cpuinfo_max_freq 回退 scaling_max_freq
    write_text_file(sys_cpu / "cpu2/cpufreq/cpuinfo_max_freq", "2956800\n");
    write_text_file(sys_cpu / "cpu3/cpufreq/cpuinfo_max_freq", "2956800\n");
    write_text_file(sys_cpu / "cpu4/cpufreq/cpuinfo_max_freq", "3148800\n");
    write_text_file(sys_cpu / "cpu5/cpufreq/cpuinfo_max_freq", "3148800\n");
    write_text_file(sys_cpu / "cpu6/cpufreq/cpuinfo_max_freq", "3148800\n");
    write_text_file(sys_cpu / "cpu7/cpufreq/cpuinfo_max_freq", "3302400\n");
    // 非法/无关目录与损坏文件必须安全跳过，不崩溃不污染结果。
    write_text_file(sys_cpu / "cpu8/cpufreq/cpuinfo_max_freq", "not_a_number\n");
    write_text_file(sys_cpu / "cpufreq/policy0/cpuinfo_max_freq", "9999999\n");
    write_text_file(sys_cpu / "cpuidle/driver", "psci\n");

    const auto infos = read_cpu_core_infos_from_dir(sys_cpu);
    EXPECT_EQ(infos.size(), std::size_t{8});
    EXPECT_EQ(infos[0].cpu_id, 0);
    EXPECT_EQ(infos[1].cpu_id, 1);
    EXPECT_EQ(infos[1].max_freq_khz, std::uint64_t{2265600});
    EXPECT_EQ(infos[7].cpu_id, 7);
    EXPECT_EQ(infos[7].max_freq_khz, std::uint64_t{3302400});

    const CpuClusterPlan plan = classify_cpu_clusters(infos);
    EXPECT_TRUE(plan.active());
    EXPECT_EQ(plan.strategy, CpuClusterStrategy::MidTierExcludePrimeAndLittle);
    const std::vector<int> expected = {2, 3, 4, 5, 6};
    EXPECT_TRUE(plan.preferred_cpus == expected);

    // 不存在的 sysfs 路径安全返回空列表。
    EXPECT_TRUE(read_cpu_core_infos_from_dir(tmp.path / "nonexistent_dir").empty());

    // 2. 环境变量 PETIT_CPU_AFFINITY 开关解析（默认开启，0/off/false/disable 关闭）。
    {
        ScopedEnvGuard g("PETIT_CPU_AFFINITY", std::nullopt);
        EXPECT_TRUE(is_cpu_affinity_enabled_by_env());
    }
    for (const char* off_val : {"0", "off", "OFF", " false ", "disable", "DISABLED"}) {
        ScopedEnvGuard g("PETIT_CPU_AFFINITY", std::string(off_val));
        EXPECT_FALSE(is_cpu_affinity_enabled_by_env());
        // 关闭时 ScopedCpuAffinity 绝不应用亲和性。
        const ScopedCpuAffinity guard({0, 1}, /*respect_env=*/true);
        EXPECT_FALSE(guard.applied());
    }
    for (const char* on_val : {"1", "on", "true", "auto"}) {
        ScopedEnvGuard g("PETIT_CPU_AFFINITY", std::string(on_val));
        EXPECT_TRUE(is_cpu_affinity_enabled_by_env());
    }

    // 3. 构造/析构无副作用（含空列表与越界核号，跨 Windows/Linux 均安全）。
    {
        const ScopedCpuAffinity empty_guard({}, /*respect_env=*/false);
        EXPECT_FALSE(empty_guard.applied());
        const ScopedCpuAffinity bad_guard({-1, 9999}, /*respect_env=*/false);
        EXPECT_FALSE(bad_guard.applied());
        const ScopedCpuAffinity default_guard;
#if !defined(__linux__)
        EXPECT_FALSE(default_guard.applied());
#else
        (void)default_guard.applied();
#endif
    }
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
        }
    }
    std::cout << "[test_cpu_affinity] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
