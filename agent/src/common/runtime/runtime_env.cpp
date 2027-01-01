#include "petit/common/runtime/runtime_env.hpp"

#include <array>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>

namespace petit::common {
namespace {

struct ManagedEnvSnapshot {
    // key -> optional<string>:
    //   has_value()  : 托管快照显式设定的值
    //   !has_value() : 托管快照显式清除的键（tombstone），禁止穿透回退旧 OS 环境变量
    std::map<std::string, std::optional<std::string>, std::less<>> entries;
};

struct RuntimeEnvStore {
    std::mutex mu;
    std::shared_ptr<const ManagedEnvSnapshot> snapshot;
};

RuntimeEnvStore& runtime_env_store() noexcept {
    static RuntimeEnvStore store;
    return store;
}

std::optional<std::string> read_os_env(std::string_view key) noexcept {
    if (key.empty() || key.find('\0') != std::string_view::npos) {
        return std::nullopt;
    }
    try {
        const char* raw = nullptr;
        if (key.size() < 128u) {
            std::array<char, 128> buf{};
            std::memcpy(buf.data(), key.data(), key.size());
            buf[key.size()] = '\0';
            raw = std::getenv(buf.data());
        } else {
            const std::string key_copy(key);
            raw = std::getenv(key_copy.c_str());
        }
        if (raw == nullptr) {
            return std::nullopt;
        }
        return std::string(raw);
    } catch (...) {
        return std::nullopt;
    }
}

} // namespace

bool is_managed_runtime_env_key(std::string_view key) noexcept {
    return key.rfind("PETIT_", 0) == 0 || key.rfind("PI_", 0) == 0;
}

std::optional<std::string> get_runtime_env(std::string_view key) noexcept {
    if (key.empty()) {
        return std::nullopt;
    }
    try {
        std::shared_ptr<const ManagedEnvSnapshot> snap;
        {
            auto& store = runtime_env_store();
            std::lock_guard<std::mutex> lock(store.mu);
            snap = store.snapshot;
        }
        if (snap != nullptr) {
            if (const auto it = snap->entries.find(key); it != snap->entries.end()) {
                return it->second;
            }
        }
        return read_os_env(key);
    } catch (...) {
        return std::nullopt;
    }
}

std::string get_runtime_env_or(std::string_view key, std::string_view fallback) {
    if (auto v = get_runtime_env(key); v.has_value()) {
        return std::move(*v);
    }
    return std::string(fallback);
}

void set_managed_runtime_env(const std::map<std::string, std::string>& env_map) {
    auto& store = runtime_env_store();
    std::lock_guard<std::mutex> lock(store.mu);
    auto next = std::make_shared<ManagedEnvSnapshot>();
    // 继承上一轮托管键集合作为 tombstone：若本轮未继续传入，必须显式返回 std::nullopt 而非穿透回旧 OS 环境变量。
    if (store.snapshot != nullptr) {
        for (const auto& [prev_key, _] : store.snapshot->entries) {
            next->entries.emplace(prev_key, std::nullopt);
        }
    }
    for (const auto& [k, v] : env_map) {
        if (!is_managed_runtime_env_key(k)) {
            continue;
        }
        next->entries[k] = v;
    }
    store.snapshot = std::move(next);
}

void patch_managed_runtime_env(
    const std::map<std::string, std::optional<std::string>>& updates) {
    if (updates.empty()) {
        return;
    }
    auto& store = runtime_env_store();
    std::lock_guard<std::mutex> lock(store.mu);
    auto next = std::make_shared<ManagedEnvSnapshot>();
    if (store.snapshot != nullptr) {
        next->entries = store.snapshot->entries;
    }
    bool any_managed = false;
    for (const auto& [k, v] : updates) {
        if (!is_managed_runtime_env_key(k)) {
            continue;
        }
        next->entries[k] = v;
        any_managed = true;
    }
    if (any_managed) {
        store.snapshot = std::move(next);
    }
}

void unset_managed_runtime_env(std::string_view key) {
    if (!is_managed_runtime_env_key(key)) {
        return;
    }
    auto& store = runtime_env_store();
    std::lock_guard<std::mutex> lock(store.mu);
    auto next = std::make_shared<ManagedEnvSnapshot>();
    if (store.snapshot != nullptr) {
        next->entries = store.snapshot->entries;
    }
    next->entries[std::string(key)] = std::nullopt;
    store.snapshot = std::move(next);
}

bool try_get_managed_runtime_env(std::string_view key,
                                 std::optional<std::string>& out_value) noexcept {
    out_value.reset();
    if (key.empty()) {
        return false;
    }
    try {
        std::shared_ptr<const ManagedEnvSnapshot> snap;
        {
            auto& store = runtime_env_store();
            std::lock_guard<std::mutex> lock(store.mu);
            snap = store.snapshot;
        }
        if (snap == nullptr) {
            return false;
        }
        if (const auto it = snap->entries.find(key); it != snap->entries.end()) {
            out_value = it->second;
            return true;
        }
        return false;
    } catch (...) {
        out_value.reset();
        return false;
    }
}

void erase_managed_runtime_env_keys(std::initializer_list<std::string_view> keys) {
    if (keys.size() == 0u) {
        return;
    }
    auto& store = runtime_env_store();
    std::lock_guard<std::mutex> lock(store.mu);
    if (store.snapshot == nullptr) {
        return;
    }
    auto next = std::make_shared<ManagedEnvSnapshot>();
    next->entries = store.snapshot->entries;
    bool erased_any = false;
    for (const std::string_view k : keys) {
        if (!is_managed_runtime_env_key(k)) {
            continue;
        }
        if (const auto it = next->entries.find(k); it != next->entries.end()) {
            next->entries.erase(it);
            erased_any = true;
        }
    }
    if (!erased_any) {
        return;
    }
    if (next->entries.empty()) {
        store.snapshot.reset();
    } else {
        store.snapshot = std::move(next);
    }
}

void clear_managed_runtime_env() noexcept {
    auto& store = runtime_env_store();
    std::lock_guard<std::mutex> lock(store.mu);
    store.snapshot.reset();
}

bool has_managed_runtime_env() noexcept {
    auto& store = runtime_env_store();
    std::lock_guard<std::mutex> lock(store.mu);
    return store.snapshot != nullptr && !store.snapshot->entries.empty();
}

} // namespace petit::common
