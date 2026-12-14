#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/types.hpp"

namespace petit {

enum class DialogueKind {
    Choice,   // 出现金色任务或炭黑选项胶囊 -> 暂停等待用户或由过饱取消逻辑处理
    Teardrop, // 底部泪滴继续图标就绪 -> 点击推进
    Typing,   // 对话气泡正在逐字显示且无三点等待波浪 -> 可选点击加速
};

struct DialogueHit {
    DialogueKind kind = DialogueKind::Typing;
    std::string label;
    double sq_score = 0.0;
    double cc_score = 0.0;
    Rect box{};
    std::vector<Rect> choice_boxes;
};

struct MaskedTemplate {
    std::string name;
    Image bgr;
    Image alpha;
    double scale_factor = 1.0;
};

// 对话气泡缩放/淡出无关墨迹签名（#333）：
// 防止关窗弹性缩放（约 2–4% 缩放 + 轻度位移）被误判为新台词而重复触发点击。
struct BubbleInkSignature {
    static constexpr int kGridW = 64;
    static constexpr int kGridH = 16;
    static constexpr int kBboxW = 48;
    static constexpr int kBboxH = 16;

    bool valid = false;
    std::array<std::uint8_t, kGridW * kGridH> grid{};
    bool has_bbox_vec = false;
    int bbox_w = 0;
    int bbox_h = 0;
    std::array<float, kBboxW * kBboxH> bbox_vec{};
};

// #333 自动对话关窗 150ms 防回弹防重触发状态机（所有同句防抖均有界，杜绝吞帧/三点后永久死锁）。
class DialogueReboundGuard {
public:
    static constexpr double kCloseReboundGuardS = 0.150; // 关窗后 150ms 硬防回弹抑制窗
    static constexpr double kSameTeardropGuardS = 0.450; // 同句泪滴防连点保护窗
    static constexpr double kSameTypingGuardS = 0.850;   // 同句 Typing 防抖/吞帧有界保护上限
    static constexpr double kWaitingDotsGraceS = 0.250;  // 三点波浪结束后极短切页保护窗
    static constexpr double kClearResetGraceS = 0.350;   // 气泡彻底消失超过 350ms 后清空历史签名

    void on_bubble_visible(double now_s) noexcept;
    void on_bubble_absent(double now_s) noexcept;
    void on_waiting_dots(double now_s, const BubbleInkSignature& sig) noexcept;
    bool should_block_advance(DialogueKind kind, double now_s, const BubbleInkSignature& sig) const noexcept;
    void on_advanced(DialogueKind kind, double now_s, const BubbleInkSignature& sig) noexcept;

    bool in_close_rebound_window(double now_s) const noexcept;
    bool exit_latched() const noexcept { return exit_latched_; }
    void reset() noexcept;

private:
    bool was_active_ = false;
    bool exit_latched_ = false;
    bool has_last_advance_ = false;
    bool has_waiting_dots_ = false;
    DialogueKind last_advance_kind_ = DialogueKind::Typing;
    double last_advance_s_ = -1e9;
    double waiting_dots_s_ = -1e9;
    double closing_since_s_ = -1e9;
    double absent_since_s_ = -1e9;
    BubbleInkSignature last_advance_sig_{};
    BubbleInkSignature waiting_dots_sig_{};
};

// #224/#300 防误点敏感/功能对话选项黑名单工具。
const std::vector<std::string_view>& default_dialogue_choice_blacklist();
std::string normalize_dialogue_choice_text(std::string_view text);
std::vector<std::string> parse_dialogue_choice_keywords(std::string_view raw);
std::vector<std::string> build_dialogue_choice_blacklist(bool skip_npc_menu,
                                                         std::string_view custom_raw = {});
std::optional<std::string> match_dialogue_choice_blacklist(const std::vector<std::string>& texts,
                                                           const std::vector<std::string>& blacklist);
Rect dialogue_choice_menu_roi(const std::vector<Rect>& choice_boxes,
                              const Rect& fallback,
                              int frame_w,
                              int frame_h,
                              int pad = 6);
bool dialogue_choice_boxes_settled(const std::vector<Rect>& prev_boxes,
                                   const std::vector<Rect>& curr_boxes,
                                   int tol = 4);

// 自动对话推进检测器。
class DialogueDetector {
public:
    static constexpr double kMinCreamRatio = 0.62;
    static constexpr double kMinInkRatio = 0.003;
    static constexpr double kQuoteSqThreshold = 0.95;
    static constexpr double kQuoteCcThreshold = 0.88;
    static constexpr double kDotsSqThreshold = 0.91;
    static constexpr double kDotsCcThreshold = 0.75;
    static constexpr double kArrowSqThreshold = 0.91;
    static constexpr double kArrowCcThreshold = 0.72;

    DialogueDetector() = default;

    Result<bool> load_from_resolver(const ResourceResolver& resolver);
    void set_quote_template(const Image& bgra_or_bgr, std::string name = "bubble_quote.png");
    void add_arrow_template(const Image& bgra_or_bgr, std::string name);
    void add_dots_template(const Image& bgra_or_bgr, std::string name = "continue_dots.png");

    bool has_quote_template() const { return !quote_template_.bgr.empty(); }

    static bool has_cream_bubble_body(const ImageView& frame, const CoordMapper& mapper);
    static bool has_dark_broadcast_box(const ImageView& frame, const CoordMapper& mapper);
    static std::vector<Rect> find_choice_pills(const ImageView& frame, const CoordMapper& mapper);
    static BubbleInkSignature compute_bubble_ink_signature(const ImageView& frame,
                                                           const CoordMapper& mapper);
    static bool bubble_ink_changed(const BubbleInkSignature& prev,
                                   const BubbleInkSignature& curr) noexcept;
    bool has_waiting_dots(const ImageView& frame, const CoordMapper& mapper) const;

    // 若未检测到对话气泡或正处于三点波浪 `○ ○ ○` 等待状态，返回 std::nullopt。
    std::optional<DialogueHit> detect(const ImageView& frame, const CoordMapper& mapper) const;

private:
    static MaskedTemplate make_masked_template(const Image& raw, std::string name);
    static std::pair<double, double> match_masked_scaled(const ImageView& crop,
                                                         const MaskedTemplate& tpl,
                                                         double ui_scale,
                                                         double vertical_scale = 1.0);

    MaskedTemplate quote_template_{};
    std::vector<MaskedTemplate> arrow_templates_;
    std::vector<MaskedTemplate> dots_templates_;
};

} // namespace petit
