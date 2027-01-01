#pragma once

#include <initializer_list>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace petit::common {

// 判断是否为宿主进程内托管的 Petit/PI 环境变量键（PETIT_* / PI_*）。
[[nodiscard]] bool is_managed_runtime_env_key(std::string_view key) noexcept;

// 线程安全读取运行时环境变量（L0 统一入口，避免 Android 进程内模式调用不线程安全的 POSIX setenv/unsetenv）：
// - 若该键在托管快照中存在显式覆写值，直接返回该值；
// - 若该键在托管快照中处于显式清除状态（tombstone，上一轮存在但本轮未传入），直接返回 std::nullopt，
//   不再回退读取 OS 进程环境变量；
// - 若该键未被托管快照覆写，则回退读取 std::getenv（兼容 CLI 子进程及直接调用 setenv/_putenv_s 的离线单测）。
[[nodiscard]] std::optional<std::string> get_runtime_env(std::string_view key) noexcept;

// 读取运行时环境变量，不存在时返回 fallback（空字符串值仍视作已设置，与 std::getenv 语义一致）。
[[nodiscard]] std::string get_runtime_env_or(std::string_view key, std::string_view fallback = {});

// 原子替换进程内托管环境变量快照（仅接受 PETIT_* / PI_* 键；不触碰 OS 进程全局 environ）：
// 上一轮托管快照中存在、但新 env_map 未包含的键会被标记为显式清除（std::nullopt），确保跨轮次不残留旧值。
void set_managed_runtime_env(const std::map<std::string, std::string>& env_map);

// 按键增量更新托管环境变量快照中的指定 PETIT_* / PI_* 键（保留未出现在 updates 中的既有托管键值）；
// 若某键对应值为 std::nullopt 则写入显式清除 tombstone，确保热复用切换轮次时不残留旧值。
void patch_managed_runtime_env(
    const std::map<std::string, std::optional<std::string>>& updates);

// 显式清除单个托管环境变量键（仅接受 PETIT_* / PI_* 键），使其在托管快照中返回 std::nullopt。
void unset_managed_runtime_env(std::string_view key);

// 查询指定键当前是否位于进程托管快照中（含显式覆写值与显式清除 tombstone，不回退读取 OS 环境变量）。
[[nodiscard]] bool try_get_managed_runtime_env(std::string_view key,
                                                 std::optional<std::string>& out_value) noexcept;

// 从进程托管快照中精确移除指定 PETIT_* / PI_* 键（同时移除覆写值与 tombstone），
// 保留快照中其它无关托管键；若移除后快照已无剩余条目，则重置快照指针使 has_managed_runtime_env() 返回 false。
void erase_managed_runtime_env_keys(std::initializer_list<std::string_view> keys);

// 清空全部托管快照并退出托管覆写状态，恢复完全回退读取 OS 进程环境变量。
void clear_managed_runtime_env() noexcept;

// 查询当前托管快照是否包含任何活跃条目（覆写或显式清除）。
[[nodiscard]] bool has_managed_runtime_env() noexcept;

} // namespace petit::common
