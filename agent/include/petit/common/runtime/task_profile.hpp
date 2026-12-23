#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/json_lite.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/types.hpp"

namespace petit::common {

// 720p 基准整数矩形与点（供各任务域在运行期经 CoordMapper 映射至当前屏幕坐标系）。
struct Rect720 {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

struct Point720 {
    double x = 0.0;
    double y = 0.0;
};

// 只读 JSON 节点访问视图：支持有界数值、720p 坐标/区域与自由覆写词表；
// 所有字段均允许热更 JSON 与 overrides 自由覆写修改，仅在字段缺失或类型非法时回退内置默认值。
class TaskProfileView {
public:
    TaskProfileView() = default;
    explicit TaskProfileView(const JsonValue* node) noexcept : node_(node) {}

    [[nodiscard]] bool valid() const noexcept { return node_ != nullptr && node_->is_object(); }
    [[nodiscard]] const JsonValue* raw() const noexcept { return node_; }

    [[nodiscard]] TaskProfileView section(std::string_view key) const noexcept;

    [[nodiscard]] int read_int(std::string_view key, int fallback, int min_v, int max_v) const noexcept;
    [[nodiscard]] double read_double(std::string_view key, double fallback, double min_v, double max_v) const noexcept;
    [[nodiscard]] bool read_bool(std::string_view key, bool fallback) const noexcept;
    [[nodiscard]] std::string read_string(std::string_view key,
                                          std::string_view fallback,
                                          bool allow_empty = false) const;

    // 读取 4 元数组 [x, y, w, h]（w > 0 且 h > 0 才生效，否则回退内置默认值）。
    [[nodiscard]] Rect720 read_rect720(std::string_view key, int fx, int fy, int fw, int fh) const noexcept;
    // 读取 2 元数组 [x, y]（有限数值才生效）。
    [[nodiscard]] Point720 read_point720(std::string_view key, double fx, double fy) const noexcept;

    // 经 CoordMapper 从 1280x720 基准映射为当前屏幕坐标。
    [[nodiscard]] Rect read_mapped_rect720(const CoordMapper& mapper,
                                           std::string_view key,
                                           int fx, int fy, int fw, int fh) const noexcept;
    [[nodiscard]] Point read_mapped_point720(const CoordMapper& mapper,
                                             std::string_view key,
                                             double fx, double fy) const noexcept;

    // 读取可自由覆写的字符串词表：
    // - 键存在且为字符串数组时自由替换 fallback（allow_empty=true 时允许显式空数组 [] 清空）；
    // - 键缺失或非数组时安全回退 fallback。
    [[nodiscard]] std::vector<std::string> read_string_list(
        std::string_view key,
        const std::vector<std::string>& fallback,
        bool allow_empty = false) const;

private:
    const JsonValue* node_ = nullptr;
};

// L0 统一任务配置外置加载器：
// - 按 ResourceResolver::data_layer_paths 顺序（fallback -> bundled -> hotfix -> overrides）逐层递归深度合并；
// - 任一层文件缺失、损坏或非对象 JSON 均记录 WARN 并跳过，保证 100% fail-safe 回退内置常量；
// - 仅依赖 L0 petit_json_lite / ResourceResolver / CoordMapper，严守四层单向依赖。
class TaskProfile {
public:
    TaskProfile() = default;

    // 加载并合并 data/<rel_path> 全部已存在层级；resolver 为空或无文件时返回空对象（所有读取安全回退默认值）。
    [[nodiscard]] static TaskProfile load(const ResourceResolver* resolver, std::string_view rel_path);

    // 计算当前解析器下 data/<rel_path> 全部层级（路径 + 文件大小 + 修改时间戳）的确定性指纹，
    // 供 L2/L3 缓存感知同路径热更覆写并彻底规避裸指针地址复用（ABA）导致的陈旧缓存。
    [[nodiscard]] static std::string layer_fingerprint(const ResourceResolver* resolver, std::string_view rel_path);

    // 直接从内存 JSON 串构造（供单测及离线夹具使用）。
    [[nodiscard]] static TaskProfile from_json_layers(const std::vector<std::string>& json_layers);

    [[nodiscard]] TaskProfileView root() const noexcept {
        return root_.is_object() ? TaskProfileView(&root_) : TaskProfileView(nullptr);
    }
    [[nodiscard]] std::size_t loaded_layer_count() const noexcept { return loaded_layers_; }
    [[nodiscard]] bool has_data() const noexcept { return loaded_layers_ > 0u && root_.is_object(); }

private:
    JsonValue root_ = JsonValue::object();
    std::size_t loaded_layers_ = 0u;
};

} // namespace petit::common
