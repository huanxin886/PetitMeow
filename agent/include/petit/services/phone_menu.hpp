#pragma once

#include <functional>
#include <string>

#include "petit/common/runtime/error.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/services/guard_policy.hpp"
#include "petit/services/overlay_guard.hpp"

namespace petit::services {

// 关闭子 App 并安全退回主世界选项。
struct PhoneExitOptions {
    bool close_phone_if_open = true;
    double close_x_threshold = 0.78;
    double wait_timeout_s = 2.0;
    bool assume_post_reward = false;
};

// 手机菜单操作统一返回结果。
struct PhoneMenuResult {
    bool ok = false;
    bool deferred_by_policy = false;
    bool phone_open = false;
    bool in_main_world = false;
    bool closed_subapp = false;
    bool closed_phone = false;
    int clicks = 0;
    ErrorCode error_code = ErrorCode::None;
    std::string message;
};

// L2 手机菜单与主世界 HUD 服务（收编原 task_internal.hpp:275-384, 617-705）：
// - 所有探测均消费 FramePerception（写入 HudPerception 槽位 + 单帧 ROI OCR 缓存）与 UiLexicon；
// - 供日常、烹饪、商店、恢复等 L3 任务直接复用。
class PhoneMenuService {
public:
    using StillInSubappFn = std::function<bool(const ImageView&)>;

    // 单帧只算 1 次 HUD 感知并写入 FramePerception::HudPerception 槽位。
    [[nodiscard]] static const perception::HudPerception& inspect_hud(
        const ServiceContext& ctx,
        perception::FramePerception& fp);

    // 探测手机菜单是否展开（内置左侧常驻备忘录追踪排除与左边缘截断「备忘录」误报防护）。
    [[nodiscard]] static bool is_phone_menu_open(
        const ServiceContext& ctx,
        perception::FramePerception& fp);

    // 探测当前是否处于干净主世界 HUD（手机面板展开时恒返回 false）。
    [[nodiscard]] static bool is_main_world_hud(
        const ServiceContext& ctx,
        perception::FramePerception& fp);

    // 等待手机面板内容渲染就绪（对齐 3.0s 空白动画宽限窗；>=0.75s 仍为主世界 HUD 则提前退出）。
    [[nodiscard]] static bool wait_phone_render(
        ServiceContext& ctx,
        perception::FramePerception& fp,
        double timeout_s = 3.0);

    // 按尝试轮次解析手机按钮阶梯按压时长（ms）：
    // 第 1 次保持 75ms 轻快点击不拖慢正常设备；第 2/3 次阶梯延长至 130/190ms（远低于系统长按 400-500ms 阈值），
    // 缓解非受信任降档虚拟屏（!effTrusted / group=0）与主屏争抢焦点导致的短按 0 响应。
    [[nodiscard]] static constexpr int resolve_open_phone_tap_hold_ms(int attempt) noexcept {
        if (attempt <= 0) {
            return 75;
        }
        if (attempt == 1) {
            return 130;
        }
        return 190;
    }

    // 安全打开手机菜单（最多 3 次尝试，遵守 GuardPolicy 高危禁触与先松摇杆契约）。
    [[nodiscard]] static PhoneMenuResult open_phone_menu(
        ServiceContext& ctx,
        perception::FramePerception& fp,
        const GuardPolicy& policy = GuardPolicy::standard());

    // 安全关闭手机菜单（点击 720p (83,71)，最多 2 轮确认关闭）。
    [[nodiscard]] static PhoneMenuResult close_phone_menu(
        ServiceContext& ctx,
        perception::FramePerception& fp,
        const GuardPolicy& policy = GuardPolicy::standard());

    // 点击右上关闭 X（优先视觉模板命中，回退 CoordMapper::point("close_button")）。
    [[nodiscard]] static bool click_close_x_or_fallback(
        ServiceContext& ctx,
        const ImageView& frame,
        double threshold = 0.78);

    // 关闭手机子 App 并清理退回后展开的手机菜单，防止残留面板阻断后续一条龙任务。
    [[nodiscard]] static PhoneMenuResult close_subapp_and_phone_to_world(
        ServiceContext& ctx,
        perception::FramePerception& fp,
        OverlayGuard& overlay_guard,
        const StillInSubappFn& still_in_subapp,
        const GuardPolicy& policy = GuardPolicy::standard(),
        const PhoneExitOptions& opts = {});
};

} // namespace petit::services
