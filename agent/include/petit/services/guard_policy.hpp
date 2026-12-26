#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/coastal/tongs_catch_detector.hpp"
#include "petit/common/runtime/error.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/food_vision.hpp"
#include "petit/image.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/touch_guard.hpp"
#include "petit/types.hpp"

namespace petit::services {

// L2 轻量 OCR 适配值类型：满足 perception::OcrProviderLike，可零拷贝桥接 IOcrProvider 或单测 Mock。
struct ServiceOcr {
    std::function<std::vector<OcrHit>(const ImageView&, const Rect&)> recognize_fn;

    [[nodiscard]] bool valid() const noexcept { return static_cast<bool>(recognize_fn); }

    [[nodiscard]] std::vector<OcrHit> recognize(const ImageView& frame, const Rect& roi) const {
        if (!recognize_fn || frame.empty() || roi.empty()) {
            return {};
        }
        return recognize_fn(frame, roi);
    }
};

// L2 轻量时钟适配值类型：直接兼容 L0 common::sleep_interruptible 与 hold_click_action。
struct ServiceClock {
    std::function<double()> now_fn;
    std::function<void(double)> sleep_fn;

    [[nodiscard]] bool valid() const noexcept { return static_cast<bool>(now_fn); }

    [[nodiscard]] double now_s() const {
        return now_fn ? now_fn() : 0.0;
    }

    void sleep_s(double seconds) const {
        if (sleep_fn && seconds > 0.0) {
            sleep_fn(seconds);
        }
    }
};

// RAII 帧视图借用守卫：同时持有像素缓冲 Image 与绑定目标 FramePerception 指针，
// 作用域退出或被覆写前若 fp 仍指向本帧，则自动先 detach_frame() 再释放像素缓冲，
// 从所有权层面杜绝栈上局部 Image 析构后在 FramePerception 残留悬空 ImageView（UAF）。
class ScopedPerceptionFrame {
public:
    ScopedPerceptionFrame() = default;
    ScopedPerceptionFrame(Image img, perception::FramePerception* fp, std::uint64_t bound_frame_id) noexcept
        : image_(std::move(img)), fp_(fp), bound_frame_id_(bound_frame_id) {}
    ~ScopedPerceptionFrame() noexcept { reset(); }

    ScopedPerceptionFrame(const ScopedPerceptionFrame&) = delete;
    ScopedPerceptionFrame& operator=(const ScopedPerceptionFrame&) = delete;

    ScopedPerceptionFrame(ScopedPerceptionFrame&& other) noexcept
        : image_(std::move(other.image_)),
          fp_(std::exchange(other.fp_, nullptr)),
          bound_frame_id_(std::exchange(other.bound_frame_id_, 0u)) {}

    ScopedPerceptionFrame& operator=(ScopedPerceptionFrame&& other) noexcept {
        if (this != &other) {
            reset();
            image_ = std::move(other.image_);
            fp_ = std::exchange(other.fp_, nullptr);
            bound_frame_id_ = std::exchange(other.bound_frame_id_, 0u);
        }
        return *this;
    }

    void reset() noexcept {
        if (fp_ != nullptr) {
            // 仅当 fp_ 仍绑定本守卫持有的帧标识与像素地址时解绑，避免覆写新帧时误摘除新视图。
            if (fp_->frame_id() == bound_frame_id_ && fp_->frame().data() == image_.data()) {
                fp_->detach_frame();
            }
            fp_ = nullptr;
            bound_frame_id_ = 0u;
        }
        image_ = Image{};
    }

    [[nodiscard]] const Image& image() const noexcept { return image_; }
    [[nodiscard]] ImageView view() const noexcept { return image_.view(); }
    [[nodiscard]] bool empty() const noexcept { return image_.empty(); }

private:
    Image image_;
    perception::FramePerception* fp_ = nullptr;
    std::uint64_t bound_frame_id_ = 0u;
};

// L2 统一服务执行上下文（值语义，零反向依赖 tasks.hpp / petit_core）：
// - 供 DialogueService / OverlayGuard / PhoneMenuService / ToolService / AutoEatService / GuardArbiter 共用；
// - L3 业务任务仅需按需填充对应指针与回调即可接入，离线单测可直接构造确定性 Mock。
struct ServiceContext {
    std::function<Result<Image>()> capture_frame;
    TouchGuard* touch = nullptr;
    ServiceOcr ocr{};
    ServiceClock clock{};
    const CoordMapper* mapper = nullptr;
    const ResourceResolver* resolver = nullptr;
    const perception::UiLexicon* lexicon = nullptr;
    const DialogueDetector* dialogue = nullptr;
    const FoodVision* food = nullptr;
    const ClaimVision* claim_vision = nullptr;
    const YellowIconCatchDetector* yellow_catch = nullptr;
    const coastal::TongsCatchDetector* tongs_detector = nullptr;
    // 可选本地文件目录（例如自定义校准模板目录，零反向依赖 tasks.hpp）。
    std::string debug_root;

    // 可选只读视觉探针钩子（避免 L2 反向依赖 IHudProbe / VisionBundle / ShopVision）。
    std::function<bool(const ImageView&, const CoordMapper&)> is_idle_hud;
    std::function<bool(const ImageView&, const CoordMapper&)> is_rod_equipped;
    std::function<std::optional<Point>(const ImageView&, const CoordMapper&, double)> find_phone_mail;
    std::function<std::optional<Point>(const ImageView&, const CoordMapper&, double)> find_phone_settings;
    std::function<std::optional<Point>(const ImageView&, const CoordMapper&, double)> find_close_x;
    std::function<bool(const ImageView&, const CoordMapper&)> is_reward_visual_overlay;

    std::function<bool()> is_stopping;
    std::function<void()> request_stop;
    std::function<void(std::string_view)> log;

    // 每次通过 capture_into_perception 抓到新帧时单调递增（跳过 0），驱动 FramePerception 自动失效旧帧缓存。
    std::uint64_t frame_seq = 1;

    [[nodiscard]] const perception::UiLexicon& active_lexicon() const noexcept {
        return (lexicon != nullptr) ? *lexicon : perception::default_ui_lexicon();
    }

    [[nodiscard]] bool should_stop() const {
        return is_stopping && is_stopping();
    }

    void post_stop() const {
        if (request_stop) {
            request_stop();
        }
    }

    void emit_log(std::string_view msg) const {
        if (log && !msg.empty()) {
            log(msg);
        }
    }

    void emit_info(std::string_view msg) const {
        emit_log(msg);
    }

    void emit_warn(std::string_view msg) const {
        if (log && !msg.empty()) {
            log(std::string("[warn] ") + std::string(msg));
        }
    }

    void emit_err(std::string_view msg) const {
        if (log && !msg.empty()) {
            log(std::string("[err] ") + std::string(msg));
        }
    }

    void emit_ok(std::string_view msg) const {
        if (log && !msg.empty()) {
            log(std::string("[ok] ") + std::string(msg));
        }
    }

    void emit_risk(std::string_view category, std::string_view detail) const {
        if (log) {
            common::ProtocolEmitter(log).emit_risk(category, detail);
        }
        post_stop();
    }

    [[nodiscard]] bool probe_idle_hud(const ImageView& frame) const {
        return is_idle_hud && mapper != nullptr && !frame.empty() && is_idle_hud(frame, *mapper);
    }

    // 捕获新帧并自动刷新 FramePerception 帧号；返回拥有像素缓冲的 Image。
    // 重要不变量：调用方必须确保返回的 Image 存活时间不短于 fp 对该帧的访问期；
    // 严禁把栈上局部 Image 绑定到外部调用方传入的 FramePerception& fp 上，内部循环抓帧应优先使用 capture_scoped(local_fp)。
    [[nodiscard]] Result<Image> capture_into_perception(perception::FramePerception& fp) {
        if (!capture_frame) {
            return Result<Image>::failure(
                ErrorCode::EnvRuntimeUnavailable,
                "service_context: capture_frame callback is not bound");
        }
        auto cap = capture_frame();
        if (!cap.ok()) {
            const ErrorCode code =
                (cap.code != ErrorCode::None) ? cap.code : ErrorCode::PerceptionEmptyFrame;
            return Result<Image>::failure(code, cap.error);
        }
        if (cap.value.empty()) {
            return Result<Image>::failure(
                ErrorCode::PerceptionEmptyFrame,
                "service_context: captured frame is empty");
        }
        ++frame_seq;
        if (frame_seq == 0) {
            frame_seq = 1;
        }
        fp.reset_for_frame(cap.value.view(), frame_seq);
        return cap;
    }

    // 捕获新帧并绑定到局部 FramePerception，同时返回 RAII 守卫：
    // 守卫析构或覆写时自动解绑旧帧视图，防止任何错误/早退路径残留悬空 ImageView。
    [[nodiscard]] Result<ScopedPerceptionFrame> capture_scoped(perception::FramePerception& local_fp) {
        auto cap = capture_into_perception(local_fp);
        if (!cap.ok()) {
            return Result<ScopedPerceptionFrame>::failure(cap.code, std::move(cap.error));
        }
        const std::uint64_t bound_id = local_fp.frame_id();
        return Result<ScopedPerceptionFrame>::success(
            ScopedPerceptionFrame(std::move(cap.value), &local_fp, bound_id));
    }
};

// L2 统一策略契约（极简值类型）：
// 由各 L3 任务在安全点声明场景排除区、动作许可与松摇杆钩子，交由 GuardArbiter / L2 服务严格遵守。
struct GuardPolicy {
    // ---- 场景误报排除区 ----
    bool exclude_workbench_cream = false; // 工作台详情/完成页暖奶油面板误报排除
    bool exclude_beach_cream = false;     // 晴天亮沙滩/浅色地面底部奶油底色误报排除
    // 可选工作台 UI 精准判定钩子：当 exclude_workbench_cream=true 时，若提供该钩子则仅在命中工作台界面时抑制纯色奶油兜底；
    // 未提供钩子时直接抑制纯色奶油底色兜底（仍保留 DialogueDetector::detect 模板命中）。
    std::function<bool(const ImageView&, const CoordMapper&)> is_workbench_ui;

    // ---- 动作许可 ----
    bool high_risk_no_touch = false;        // 悬崖/咬钩收线/抛竿蓄力等高危期总开关：禁止任何守卫下发触控
    bool allow_tool_wheel = true;           // 砍树等场景必须设 false，严禁打开工具轮盘
    bool allow_eat = true;                  // 是否允许自动进食
    bool defer_eat_while_casting = false;   // 抛竿蓄力/水下咬钩期延迟进食，不抢触控
    bool release_joystick_before_act = true;// 守卫触发点击/重连/关窗前是否先安全释放摇杆与活跃触点
    bool allow_back_key = true;             // 是否允许 Android 返回键兜底（烹饪展示页等场景设为 false）
    bool allow_dialogue_advance = true;     // 是否允许推进对话气泡/暗色播报框
    bool allow_overlay_dismiss = true;      // 是否允许关闭月卡/通行证免费领/领奖/教学/好友总结等遮挡弹窗
    bool allow_incoming_call_hangup = true; // 是否允许挂断右上角友邻来电
    bool allow_network_reconnect = true;    // 是否允许点击断网重连（false 时仅评估不抢触控）

    // ---- 对话推进细粒度安全边界 ----
    bool pause_on_dialogue_choice = true;        // 遇到选项胶囊时暂停等待玩家
    bool skip_sensitive_dialogue_choices = true; // 启用 ui_lexicon 敏感/功能对话选项黑名单拦截
    bool tap_while_typing = true;                // 逐字打字阶段允许点击加速
    std::string custom_dialogue_blacklist;       // 可选自定义对话黑名单词串（逗号/顿号/空格分隔）

    // ---- 安全释放与统计暂停钩子 ----
    std::function<void()> release_joystick;     // 松摇杆钩子（例如 VirtualJoystick::release_all）
    std::function<void()> on_pause_metrics;     // 可选：长等待（如断网重连）前暂停任务停滞计时
    std::function<void()> on_resume_metrics;    // 可选：长等待结束后恢复任务停滞计时

    [[nodiscard]] bool can_act_overlay() const noexcept {
        return !high_risk_no_touch && allow_overlay_dismiss;
    }

    [[nodiscard]] bool can_act_incoming_call() const noexcept {
        return !high_risk_no_touch && allow_incoming_call_hangup;
    }

    [[nodiscard]] bool can_act_network_reconnect() const noexcept {
        return !high_risk_no_touch && allow_network_reconnect;
    }

    [[nodiscard]] bool can_act_dialogue() const noexcept {
        return !high_risk_no_touch && allow_dialogue_advance;
    }

    [[nodiscard]] bool can_act_eat() const noexcept {
        return !high_risk_no_touch && allow_eat && !defer_eat_while_casting;
    }

    [[nodiscard]] bool can_open_tool_wheel() const noexcept {
        return !high_risk_no_touch && allow_tool_wheel;
    }

    // 在守卫即将接管触控前安全释放摇杆与残留按压触点。
    void prepare_touch_safely(TouchGuard* touch) const {
        if (!release_joystick_before_act) {
            return;
        }
        if (release_joystick) {
            release_joystick();
        }
        if (touch != nullptr && touch->active_count() > 0) {
            touch->release_all();
        }
    }

    // ---- 常用场景极简值类型预设 ----

    [[nodiscard]] static GuardPolicy standard() {
        return GuardPolicy{};
    }

    [[nodiscard]] static GuardPolicy woodcutting() {
        GuardPolicy p{};
        p.allow_tool_wheel = false;
        p.release_joystick_before_act = true;
        return p;
    }

    // 砍树开局切斧一次性授权策略：仅在开局确认/切斧阶段允许展开工具轮盘，
    // 运行期砍树仍须使用 GuardPolicy::woodcutting() 锁死 allow_tool_wheel=false。
    [[nodiscard]] static GuardPolicy woodcutting_startup() {
        GuardPolicy p = woodcutting();
        p.allow_tool_wheel = true;
        return p;
    }
};

// 将 L1 FoodStatus 映射为 FramePerception::FoodPerception 槽位（供 AutoEatService 与 GuardArbiter 共用）。
[[nodiscard]] inline perception::FoodPerception to_food_perception(const FoodStatus& st) noexcept {
    return perception::FoodPerception{
        st.hud_visible,
        st.hunger_zero,
        st.low_stamina_toast,
        st.food_configured,
        st.food_slot_visible,
        st.food_bag_open,
        st.zero_score,
        st.toast_score,
    };
}

} // namespace petit::services
