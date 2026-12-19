#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/error.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/food_vision.hpp"
#include "petit/image.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/services/guard_policy.hpp"
#include "petit/types.hpp"

namespace petit::services {

// 会话级断网重连滑窗配额配置（默认 10 分钟内最多重连 3 次）。
struct NetworkCircuitConfig {
    bool enabled = true;
    int max_retries = 3;
    double window_seconds = 600.0;
    double max_wait_seconds = 90.0;
};

// 线程安全的会话级断网重连滑窗配额器：
// - 默认通过 shared_session_network_quota() 跨任务共享 10 分钟熔断配额；
// - 单测可构造独立实例以隔离验证跨任务共享与滑窗过期行为。
class SessionNetworkQuota {
public:
    explicit SessionNetworkQuota(NetworkCircuitConfig cfg = {});

    void configure(NetworkCircuitConfig cfg);
    [[nodiscard]] NetworkCircuitConfig config() const;

    [[nodiscard]] int retries_in_window(double now_s) const;
    [[nodiscard]] bool is_open(double now_s) const;
    [[nodiscard]] bool can_attempt(double now_s) const;

    // 尝试消耗一次滑窗重连配额；成功返回 true 并写入当前滑窗已用次数，熔断/关闭返回 false。
    [[nodiscard]] bool try_consume(double now_s, int* out_used_in_window = nullptr);

    void reset();

private:
    void prune_locked(double now_s) const;

    mutable std::mutex mutex_;
    NetworkCircuitConfig cfg_{};
    mutable std::vector<double> timestamps_;
};

// 全局会话级共享断网配额实例（供跨任务 OverlayGuard 默认共享）。
[[nodiscard]] SessionNetworkQuota& shared_session_network_quota() noexcept;

// 弹窗与中断类型分类（已按处置优先级归类）。
enum class OverlayKind : std::uint8_t {
    None = 0,
    NetworkFatalRisk,    // 人工登录/异地顶号/验证码/账号限制（0 点击 + 立即停机）
    PaymentRiskBlocked,  // 付费/充值/开通/进阶/解锁/支付/纯退出游戏（0 点击 + GUARD_PAYMENT_RISK_BLOCKED）
    NetworkDisconnect,   // 网络波动/断线重连弹窗（受会话级滑窗配额熔断约束）
    BattlePassFreeClaim, // 通行证/战令安全免费领取弹窗（严格经 pay_forbid 排雷）
    MonthlyCardReward,   // 月卡/季卡每日安全领奖弹窗（拒绝裸月卡推广页）
    RewardPopup,         // 获得物品/安全领奖遮挡弹窗（左侧空白避让 + 「持有」自愈 + 返回键兜底）
    GuideModal,          // 教学单按钮「学会了/知道了/我知道了/明白了」及带教学上下文「好的」
    BlankCloseOverlay,   // 唯一候选「点击空白处关闭」
    FriendSummary,       // 好友互动总结弹窗（右上关闭 X）
    IncomingCall,        // 右上角友邻来电胶囊（红钮挂断）
};

constexpr std::string_view overlay_kind_to_string(OverlayKind kind) noexcept {
    switch (kind) {
    case OverlayKind::None: return "none";
    case OverlayKind::NetworkFatalRisk: return "network_fatal_risk";
    case OverlayKind::PaymentRiskBlocked: return "payment_risk_blocked";
    case OverlayKind::NetworkDisconnect: return "network_disconnect";
    case OverlayKind::BattlePassFreeClaim: return "battle_pass_free_claim";
    case OverlayKind::MonthlyCardReward: return "monthly_card_reward";
    case OverlayKind::RewardPopup: return "reward_popup";
    case OverlayKind::GuideModal: return "guide_modal";
    case OverlayKind::BlankCloseOverlay: return "blank_close_overlay";
    case OverlayKind::FriendSummary: return "friend_summary";
    case OverlayKind::IncomingCall: return "incoming_call";
    }
    return "none";
}

// 弹窗评估选项。
struct OverlayEvalOptions {
    bool check_network_modal = true;
    bool require_network_visual_cue = false; // true 时仅在居中弹窗视觉预检命中后才扫描网络弹窗 OCR
    bool check_blocking_overlays = true;
    bool check_friend_summary = true;
    bool check_incoming_call = true;
};

// 弹窗纯只读评估结论（零触控）。
struct OverlayVerdict {
    OverlayKind kind = OverlayKind::None;
    ErrorCode error_code = ErrorCode::None;
    bool requires_stop = false;
    bool safe_to_act = false;
    bool network_quota_exhausted = false;
    Point action_pt{};
    int retries_in_window = 0;
    std::string risk_category;
    std::string matched_text;
    std::string detail;

    [[nodiscard]] bool detected() const noexcept { return kind != OverlayKind::None; }
    [[nodiscard]] bool is_payment_blocked() const noexcept {
        return kind == OverlayKind::PaymentRiskBlocked ||
               error_code == ErrorCode::GuardPaymentRiskBlocked;
    }
    [[nodiscard]] bool is_network_circuit_open() const noexcept {
        return error_code == ErrorCode::GuardNetworkCircuitOpen;
    }
};

// 弹窗受控处置结果。
struct OverlayHandleResult {
    bool handled = false;
    bool cleared = false;
    bool blocked_unsafe = false;
    bool deferred_by_policy = false;
    bool circuit_open = false;
    bool requires_stop = false;
    int clicks = 0;
    int detail_recoveries = 0;
    int back_fallbacks = 0;
    int retries_in_window = 0;
    OverlayKind kind = OverlayKind::None;
    ErrorCode error_code = ErrorCode::None;
    std::string message;
};

// 可选视觉检测钩子（默认走 L1 真实检测器，供离线单测精确断言同帧仅调用 1 次）。
struct OverlayDetectHooks {
    std::function<std::optional<IncomingCallHit>(const ImageView&, const CoordMapper&)> detect_incoming_call;
    std::function<std::optional<FriendSummaryHit>(const ImageView&, const CoordMapper&)> detect_friend_summary;
    std::function<bool(const ImageView&, const CoordMapper&)> detect_center_modal_cue;
};

// 领奖弹窗辅助只读工具（与原 reward_popup_guard 行为一致，零向上依赖 petit_core）。
[[nodiscard]] Point reward_safe_blank_point(const CoordMapper& mapper);
[[nodiscard]] Rect reward_owned_detail_roi(const CoordMapper& mapper);
[[nodiscard]] bool is_reward_owned_detail_hit(const OcrHit& hit, const Rect& owned_roi);
[[nodiscard]] bool has_reward_owned_detail_hits(const std::vector<OcrHit>& hits, const Rect& owned_roi);

// 居中弹窗纯视觉快速门控（无 OCR 开销，零向上依赖 petit_core）。
[[nodiscard]] bool detect_center_modal_cue_fast(const ImageView& frame_bgr, const CoordMapper& mapper);

// L2 统一弹窗与中断守卫：
// - 消费 FramePerception（同帧 ROI OCR 与视觉预检仅跑 1 次）与 UiLexicon；
// - 统一覆盖月卡、通行证（安全免费领 vs 严禁付费误触）、领奖、教学「知道了」、友邻来电、好友总结与会话级共享断网熔断；
// - 严格拆分纯判定 evaluate_overlay 与受控执行 handle_overlay。
class OverlayGuard {
public:
    static constexpr int kMaxRewardDismissTaps = 4;
    static constexpr int kMaxRewardDetailRecoveries = 2;

    explicit OverlayGuard(SessionNetworkQuota* shared_quota = nullptr,
                          OverlayDetectHooks hooks = {});

    void set_shared_quota(SessionNetworkQuota* quota) noexcept {
        quota_ = (quota != nullptr) ? quota : &shared_session_network_quota();
    }
    void set_hooks(OverlayDetectHooks hooks) { hooks_ = std::move(hooks); }
    [[nodiscard]] SessionNetworkQuota& quota() noexcept { return *quota_; }
    [[nodiscard]] const SessionNetworkQuota& quota() const noexcept { return *quota_; }

    // 纯判定（零触控）：消费 FramePerception 缓存并返回最高优先级命中的弹窗/中断结论。
    [[nodiscard]] OverlayVerdict evaluate_overlay(
        perception::FramePerception& fp,
        const ServiceContext& ctx,
        const GuardPolicy& policy,
        double now_s,
        const OverlayEvalOptions& opts = {});

    // 受控执行：遵守 GuardPolicy 许可与松摇杆契约，处理 evaluate_overlay 给出的结论。
    [[nodiscard]] OverlayHandleResult handle_overlay(
        ServiceContext& ctx,
        perception::FramePerception& fp,
        const OverlayVerdict& verdict,
        const GuardPolicy& policy);

    // 便捷领奖弹窗清理闭环（左侧空白避让 + 误触「持有」最多 2 次自愈 + 返回键兜底 + 付费词零点击阻断）。
    [[nodiscard]] OverlayHandleResult dismiss_reward_popup_loop(
        ServiceContext& ctx,
        perception::FramePerception& fp,
        const GuardPolicy& policy,
        int max_taps = kMaxRewardDismissTaps,
        bool assume_already_clicked = false);

    void reset_frame_cache() noexcept {
        frame_cache_.valid = false;
        visual_state_.valid = false;
    }

private:
    struct FrameKey {
        std::uint64_t resets = 0;
        std::uint64_t frame_id = 0;
        const std::uint8_t* data_ptr = nullptr;
        int width = 0;
        int height = 0;
        bool check_network = false;
        bool require_net_cue = false;
        bool check_blocking = false;
        bool check_friend = false;
        bool check_call = false;

        bool operator==(const FrameKey&) const noexcept = default;
    };

    struct VisualFrameKey {
        std::uint64_t resets = 0;
        std::uint64_t frame_id = 0;
        const std::uint8_t* data_ptr = nullptr;
        int width = 0;
        int height = 0;

        bool operator==(const VisualFrameKey&) const noexcept = default;
    };

    struct VisualCheckState {
        bool valid = false;
        VisualFrameKey key{};
        bool incoming_call_checked = false;
        bool friend_summary_checked = false;
        bool center_modal_cue_checked = false;
        bool center_modal_cue = false;
    };

    struct FrameCache {
        bool valid = false;
        FrameKey key{};
        OverlayVerdict base_verdict{};
    };

    [[nodiscard]] static FrameKey make_frame_key(const perception::FramePerception& fp,
                                                 const OverlayEvalOptions& opts) noexcept;
    [[nodiscard]] static VisualFrameKey make_visual_frame_key(const perception::FramePerception& fp) noexcept;

    [[nodiscard]] OverlayHandleResult handle_network_disconnect(
        ServiceContext& ctx,
        perception::FramePerception& fp,
        const OverlayVerdict& verdict,
        const GuardPolicy& policy);

    SessionNetworkQuota* quota_ = nullptr;
    OverlayDetectHooks hooks_{};
    VisualCheckState visual_state_{};
    FrameCache frame_cache_{};
};

} // namespace petit::services
