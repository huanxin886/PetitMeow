#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/error.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/image.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/services/guard_policy.hpp"
#include "petit/types.hpp"

namespace petit::services {

// 对话评估状态枚举。
enum class DialogueStatus : std::uint8_t {
    None = 0,               // 当前帧无有效对话（或命中工作台/沙滩误报排除区）
    WaitingDots,            // 奶油气泡处于三点波浪等待演出态
    ReboundBlocked,         // 命中关窗 150ms 防回弹或同句防连点保护窗
    ChoiceSettling,         // 选项胶囊正在滑入动画中，等待下帧位置稳定
    PausedOnChoice,         // 命中选项胶囊且策略要求暂停等待玩家
    SensitiveChoiceBlocked, // 选项文本命中 ui_lexicon 敏感/功能黑名单
    ForbidBlocked,          // 命中付费/充值/退出禁词，硬阻断 0 点击
    DarkBroadcastTripped,   // 纯视觉暗色播报框已达 3 次熔断或无变化上限
    ReadyToAdvance,         // 允许安全点击推进（仍需遵守 GuardPolicy 动作许可）
};

constexpr std::string_view dialogue_status_to_string(DialogueStatus status) noexcept {
    switch (status) {
    case DialogueStatus::None: return "none";
    case DialogueStatus::WaitingDots: return "waiting_dots";
    case DialogueStatus::ReboundBlocked: return "rebound_blocked";
    case DialogueStatus::ChoiceSettling: return "choice_settling";
    case DialogueStatus::PausedOnChoice: return "paused_on_choice";
    case DialogueStatus::SensitiveChoiceBlocked: return "sensitive_choice_blocked";
    case DialogueStatus::ForbidBlocked: return "forbid_blocked";
    case DialogueStatus::DarkBroadcastTripped: return "dark_broadcast_tripped";
    case DialogueStatus::ReadyToAdvance: return "ready_to_advance";
    }
    return "none";
}

// 推进来源分类，用于区分模板命中、纯奶油兜底与暗色播报框。
enum class DialogueAdvanceSource : std::uint8_t {
    None = 0,
    TemplateHit,
    ChoicePill,
    CreamFallback,
    BroadcastOcr,
    DarkBroadcastVisual,
};

// 对话只读判定结果（纯值类型）。
struct DialogueVerdict {
    DialogueStatus status = DialogueStatus::None;
    DialogueAdvanceSource source = DialogueAdvanceSource::None;
    DialogueKind kind = DialogueKind::Typing;
    Point click_pt{};
    ErrorCode error_code = ErrorCode::None;
    bool bubble_active = false;
    bool excluded_by_policy = false;
    bool waiting_dots = false;
    int dark_broadcast_clicks = 0;
    std::string matched_keyword;
    std::string detail;

    [[nodiscard]] bool has_dialogue() const noexcept {
        return status != DialogueStatus::None;
    }

    [[nodiscard]] bool should_advance() const noexcept {
        return status == DialogueStatus::ReadyToAdvance;
    }

    [[nodiscard]] bool is_blocked_forbid() const noexcept {
        return status == DialogueStatus::ForbidBlocked;
    }
};

// 对话受控推进执行结果。
struct DialogueAdvanceResult {
    bool acted = false;
    bool deferred_by_policy = false;
    DialogueVerdict verdict{};
    ErrorCode error_code = ErrorCode::None;
    std::string message;
};

// 可选检测钩子（默认走 DialogueDetector 静态/实例方法，供离线单测精确统计单帧调用次数）。
struct DialogueDetectHooks {
    std::function<std::optional<DialogueHit>(const ImageView&, const CoordMapper&)> detect;
    std::function<bool(const ImageView&, const CoordMapper&)> has_cream_bubble;
    std::function<bool(const ImageView&, const CoordMapper&)> has_dark_broadcast;
    std::function<std::vector<Rect>(const ImageView&, const CoordMapper&)> find_choice_pills;
    std::function<bool(const ImageView&, const CoordMapper&)> has_waiting_dots;
    std::function<BubbleInkSignature(const ImageView&, const CoordMapper&)> compute_ink_signature;
};

// L2 统一对话服务：
// - 单帧仅算 1 次并写入 FramePerception::DialoguePerception 槽位，杜绝同帧重复视觉检测与重复 OCR；
// - 内置跨帧 DialogueReboundGuard、暗色播报框 3 次熔断、工作台/沙滩奶油排除区与敏感选项黑名单。
class DialogueService {
public:
    static constexpr int kMaxDarkBroadcastClicks = 3;
    static constexpr int kMaxCreamFallbackClicks = 3;
    static constexpr double kDarkBroadcastMinDiff = 2.0;
    static constexpr double kMinFallbackTapGapS = 0.35;

    explicit DialogueService(DialogueDetectHooks hooks = {});

    void set_hooks(DialogueDetectHooks hooks) { hooks_ = std::move(hooks); }

    // 仅计算/读取当前帧的 DialoguePerception（严格写入 FramePerception 槽位，同帧仅算 1 次）。
    [[nodiscard]] const perception::DialoguePerception& perceive(
        perception::FramePerception& fp,
        const ServiceContext& ctx);

    // 纯判定（零触控）：消费 FramePerception 缓存与 GuardPolicy 排除区/黑名单，返回对话判定结果。
    [[nodiscard]] DialogueVerdict evaluate(
        perception::FramePerception& fp,
        const ServiceContext& ctx,
        const GuardPolicy& policy,
        double now_s);

    // 受控推进：遵守 policy.can_act_dialogue() 与 policy.prepare_touch_safely()，仅在安全许可下执行点击。
    [[nodiscard]] DialogueAdvanceResult advance(
        ServiceContext& ctx,
        perception::FramePerception& fp,
        const GuardPolicy& policy);

    [[nodiscard]] const DialogueReboundGuard& rebound_guard() const noexcept { return rebound_guard_; }
    [[nodiscard]] const std::optional<DialogueHit>& last_dialogue_hit() const noexcept { return frame_cache_.hit; }
    [[nodiscard]] bool last_waiting_dots() const noexcept { return frame_cache_.has_waiting_dots; }
    [[nodiscard]] int dark_broadcast_clicks() const noexcept { return dark_broadcast_clicks_; }
    [[nodiscard]] bool dark_broadcast_tripped() const noexcept { return dark_broadcast_tripped_; }
    [[nodiscard]] int cream_fallback_clicks() const noexcept { return cream_fallback_clicks_; }

    void reset() noexcept;

private:
    struct FrameKey {
        std::uint64_t resets = 0;
        std::uint64_t frame_id = 0;
        const std::uint8_t* data_ptr = nullptr;
        int width = 0;
        int height = 0;

        bool operator==(const FrameKey&) const noexcept = default;
    };

    struct FrameDetailCache {
        bool valid = false;
        FrameKey key{};
        std::optional<DialogueHit> hit;
        bool has_waiting_dots = false;
        BubbleInkSignature ink_sig{};
        bool dark_gray_computed = false;
        Image dark_broadcast_gray{};
    };

    [[nodiscard]] static FrameKey make_frame_key(const perception::FramePerception& fp) noexcept;
    [[nodiscard]] static Rect broadcast_ocr_roi(const CoordMapper& mapper);
    [[nodiscard]] static Image extract_broadcast_core_gray(const ImageView& frame, const CoordMapper& mapper);
    [[nodiscard]] static double mean_absdiff_gray(const ImageView& a, const ImageView& b) noexcept;

    void ensure_frame_perceived(perception::FramePerception& fp, const ServiceContext& ctx);

    DialogueDetectHooks hooks_{};
    DialogueReboundGuard rebound_guard_{};
    FrameDetailCache frame_cache_{};

    std::vector<Rect> prev_choice_boxes_;
    int choice_empty_ocr_streak_ = 0;
    int dark_broadcast_clicks_ = 0;
    bool dark_broadcast_tripped_ = false;
    Image last_dark_broadcast_gray_{};
    int cream_miss_streak_ = 0;
    int cream_fallback_clicks_ = 0;
    BubbleInkSignature last_cream_fallback_sig_{};
    double last_advance_s_ = -1e9;
    bool last_state_frame_valid_ = false;
    FrameKey last_state_frame_key_{};
};

} // namespace petit::services
