#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/tasks.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit::nav {

inline constexpr double kMinHoldChopSeconds = 1.0;
inline constexpr double kMaxHoldChopSeconds = 15.0;
inline constexpr double kDefaultHoldChopSeconds = 3.5;
inline constexpr double kDefaultHoldChopPollIntervalS = 0.25;
// #1113：砍树收刀后掉落物可能延迟出现，首次未见「拾取」胶囊时最多复查一次的等待时长（秒）。
inline constexpr double kWoodcutPickupRetryWaitS = 0.12;
inline constexpr int kWoodcutPickupMaxRetries = 5;
inline constexpr double kWoodcutPickupHoldSeconds = 0.85;
// #1063/#1052：移动停步瞬间可能出现工具图标瞬时未稳定，切换斧头前最多复查次数与间隔（秒）。
inline constexpr int kWoodcutAxeConfirmRechecks = 2;
inline constexpr double kWoodcutAxeConfirmDelayS = 0.15;

// #1113：校验暗色交互胶囊 OCR 文本是否为允许的砍树交互（拾取/摇树）。
bool is_woodcut_interact_pill_allowed(const std::vector<OcrHit>& hits, bool shake) noexcept;

enum class HoldChopStatus {
    CompletedDuration,
    EarlyReleasedTreeFelled,
    EarlyReleasedPickupDrop,
    LowStamina,
    BagFull,
    Stopped,
    TouchFailed,
    FrameFailed,
    AxeNotReady,
    InvalidConfig,
};

struct HoldChopOptions {
    double duration_s = kDefaultHoldChopSeconds;
    double poll_interval_s = kDefaultHoldChopPollIntervalS;
    bool auto_eat = true;
};

struct HoldChopCallbacks {
    std::function<bool()> is_stopped;
    std::function<Image()> capture_frame;
    std::function<bool(const ImageView&)> has_trunk;
    std::function<bool(const ImageView&)> has_pickup_pill;
    std::function<bool(const ImageView&)> is_axe_ready;
    // 可选：检测长按期间树干区域受击反馈；提供时需命中反馈（或树倒/新掉落）才置 hit_confirmed。
    std::function<bool(const ImageView& before, const ImageView& after)> has_hit_feedback;
    // 返回 true 表示当前处于零饥饿或低体力提示状态。
    std::function<bool(const ImageView&)> is_low_stamina;
    // 返回 true 表示补食成功且画面恢复可用（需在内部更新 frame）。
    std::function<bool(Image&)> try_auto_eat;
    // 返回 true 表示检测到背包已满提示。
    std::function<bool(const ImageView&)> is_bag_full;
};

struct HoldChopResult {
    HoldChopStatus status = HoldChopStatus::InvalidConfig;
    double elapsed_s = 0.0;
    int poll_count = 0;
    bool hit_confirmed = false;
    bool released_cleanly = true;
    std::string reason;

    bool ok() const noexcept {
        return status == HoldChopStatus::CompletedDuration ||
               status == HoldChopStatus::EarlyReleasedTreeFelled ||
               status == HoldChopStatus::EarlyReleasedPickupDrop;
    }
};

// 解析与校验长按挥斧时长（支持 1.0~15.0 秒）。
bool is_valid_hold_chop_seconds(double seconds) noexcept;

// 解析并归一化砍树模式："tap"（默认计次点击）或 "hold"（长按连续挥斧）。
bool parse_chop_mode(std::string_view raw, std::string& out_normalized) noexcept;

// 执行白线砍树长按连续挥斧：
// - 通过 RAII 触控守卫保证任意退出路径（树倒/掉落物/低体力/背包满/停机/异常）必定松手，绝不残留按下状态。
HoldChopResult run_woodcut_hold_chop(TaskContext& ctx,
                                     VirtualJoystick& joy,
                                     Image& frame,
                                     const HoldChopOptions& opts,
                                     const HoldChopCallbacks& cb);

// #1063/#1052：校验当前是否已持斧；若移动端实机未持斧，先停步复查两次再长按工具轮盘切换「镐斧」。
bool ensure_woodcut_axe_equipped(TaskContext& ctx,
                                 VirtualJoystick& joy,
                                 Image& frame,
                                 const std::function<bool()>& is_stopped,
                                 const std::function<void(double)>& wait_fn,
                                 const std::function<Image()>& capture_fn);

// #1113：检测当前画面是否存在允许的「拾取」胶囊（自动排除雪球与友邻对话）。
bool has_woodcut_pickup_pill(TaskContext& ctx,
                             const ImageView& frame,
                             const std::function<bool()>& is_stopped);

// #1113：执行砍树后的「拾取」或「摇树」胶囊交互（含首次 0.12s 延迟掉落复查与友邻对话排除）。
bool interact_woodcut_pill(TaskContext& ctx,
                           VirtualJoystick& joy,
                           Image& frame,
                           bool shake,
                           const std::function<bool()>& is_stopped,
                           const std::function<bool(Image&, double, bool)>& capture_settled_fn,
                           bool quiet_if_missing = false,
                           int* out_actions = nullptr);

} // namespace petit::nav
