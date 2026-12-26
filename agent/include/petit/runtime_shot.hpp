#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "petit/json_lite.hpp"
#include "petit/tasks.hpp"

namespace petit {

/// 运行期脱敏截图采集的 12 类规范事件（与 Kotlin 侧 PetitShot / RuntimeShotCategory 严格对齐）。
enum class RuntimeShotKind {
    Stuck,        // 任务卡住 / 障碍受阻（stuck / boulder / stall）
    Fishing,      // 钓鱼 / 咬钩（fishing / bite）
    Fish,         // 鱼影（fish / fish_shadow）
    Cast,         // 抛竿（cast）
    Turnaround,   // 掉头（turnaround）
    PierBypass,   // 过桥 / 绕码头（pier_bypass）
    WhiteLine,    // 白线巡路（white_line）
    InlandSeg,    // 内陆分割（inland_seg）
    CoastalSeg,   // 海岸分割（coastal_seg）
    Beachcombing, // 赶海识别（beachcombing）
    Woodcut,      // 砍树识别（woodcut）
    Backpack,     // 背包与花朵建筑栏物品识别（backpack / backpack_item / flower_dock）
};

/// 将枚举转换为规范线协议事件名（12 类白名单之一）。
const char* runtime_shot_kind_name(RuntimeShotKind kind) noexcept;

/// 将原始或历史别名事件名规范化为 12 类枚举；未知事件返回 std::nullopt。
std::optional<RuntimeShotKind> parse_runtime_shot_kind(std::string_view raw_event);

/// 构造脱敏结构化采图标签：`model:<model_id>|reason:<hard|uniform|route_lost>`（安全 ASCII，<= 64 字符）。
std::string format_structured_shot_tag(std::string_view model_id, std::string_view reason);

/// C++ 侧轻量节流器：按 (kind, tag) 去重限频，防止高频循环向 stdout 刷屏。
class RuntimeShotThrottle {
public:
    static constexpr double kDefaultWindowS = 5.0;
    static constexpr std::size_t kDefaultMaxEntries = 256;

    /// max_entries == 0 时回退至 kDefaultMaxEntries，保证运行期节流表始终有界。
    explicit RuntimeShotThrottle(double window_s = kDefaultWindowS,
                                 std::size_t max_entries = kDefaultMaxEntries) noexcept;

    /// 判断 (kind, tag) 在当前时刻 now_s 是否放行；放行时记录本次时间戳。
    bool allow(RuntimeShotKind kind, std::string_view tag, double now_s);

    /// 按原始事件名 + tag 判断是否放行；已知 12 类事件与别名自动归一至对应 RuntimeShotKind 桶。
    bool allow(std::string_view event, std::string_view tag, double now_s);

    /// 清空全部节流记录（用于新一轮任务启动或测试复位）。
    void reset();

    double window_s() const noexcept { return window_s_; }
    std::size_t max_entries() const noexcept { return max_entries_; }
    std::size_t size() const noexcept { return last_emit_s_.size(); }

private:
    bool allow_key(const std::string& key, double now_s);

    double window_s_;
    std::size_t max_entries_;
    std::unordered_map<std::string, double> last_emit_s_;
};

/// 构造单行 `@@PETIT:SHOT@@ <json>` 协议字符串（剥离换行与控制字符，保证单行严格 JSON）。
std::string format_runtime_shot_line(RuntimeShotKind kind,
                                     std::string_view stage,
                                     std::string_view tag = {},
                                     const JsonValue* meta = nullptr);

/// 统一发射入口：经可选节流器限频后写入 `ctx.emit_log("@@PETIT:SHOT@@ ...")`；发射成功返回 true。
bool emit_runtime_shot(TaskContext& ctx,
                       RuntimeShotKind kind,
                       std::string_view stage,
                       std::string_view tag = {},
                       const JsonValue* meta = nullptr,
                       RuntimeShotThrottle* throttle = nullptr);

/// 1) 任务卡住（兼容 eat_blocked / reel_no_progress / boulder_3d 等既有场景）。
bool emit_stuck_shot(TaskContext& ctx,
                     std::string_view stage,
                     std::string_view tag = {},
                     const JsonValue* meta = nullptr,
                     RuntimeShotThrottle* throttle = nullptr);

/// 2) 钓鱼 / 咬钩（兼容 ring / icon 等既有 bite 场景）。
bool emit_fishing_shot(TaskContext& ctx,
                       std::string_view stage,
                       std::string_view tag = {},
                       const JsonValue* meta = nullptr,
                       RuntimeShotThrottle* throttle = nullptr);

/// 3) 鱼影（兼容 shadow_seen / approach 等既有 fish 场景）。
bool emit_fish_shot(TaskContext& ctx,
                    std::string_view stage,
                    std::string_view tag = {},
                    const JsonValue* meta = nullptr,
                    RuntimeShotThrottle* throttle = nullptr);

/// 4) 抛竿（兼容 rejected / released 等既有 cast 场景）。
bool emit_cast_shot(TaskContext& ctx,
                    std::string_view stage,
                    std::string_view tag = {},
                    const JsonValue* meta = nullptr,
                    RuntimeShotThrottle* throttle = nullptr);

/// 5) 掉头（供 task_patrol.cpp 掉头入口挂接：记录海侧方向与是否强制 180° 折返）。
bool emit_turnaround_shot(TaskContext& ctx,
                          std::string_view stage,
                          std::string_view ocean_side = {},
                          bool force_inland_180 = false,
                          RuntimeShotThrottle* throttle = nullptr);

/// 6) 过桥 / 绕码头（供 task_patrol.cpp 绕码头入口挂接：记录海侧方向与脚底近码头像素）。
bool emit_pier_bypass_shot(TaskContext& ctx,
                           std::string_view stage,
                           std::string_view ocean_side = {},
                           int initial_near_feet_px = 0,
                           RuntimeShotThrottle* throttle = nullptr);

/// 7) 白线巡路（供 white_line_navigator.cpp 丢线等语义事件挂接，默认携带结构化 tag）。
bool emit_white_line_shot(TaskContext& ctx,
                          std::string_view stage,
                          std::string_view tag = {},
                          const JsonValue* meta = nullptr,
                          RuntimeShotThrottle* throttle = nullptr);

} // namespace petit
