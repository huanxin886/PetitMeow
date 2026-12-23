#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/image.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "petit/types.hpp"

namespace petit::perception {
class UiLexicon;
} // namespace petit::perception

namespace petit::agent_rt {

// 声明式 Pipeline 自定义识别核心纯评估结果（零 MaaContext 依赖，便于宿主机离线单测）。
struct RecoEvalResult {
    bool hit = false;
    Rect box{};
    std::string detail_json;
};

// PetitSafeClaimButtonReco 核心纯判定：
// 支持 safe_claim / reward_popup / world_hud / phone_open 四种模式及整卡邻域防氪金/退出过滤。
[[nodiscard]] RecoEvalResult eval_safe_claim_button_reco(
    const ImageView& frame_bgr,
    const CoordMapper& mapper,
    IOcrProvider* ocr,
    const ClaimVision* claim_vision,
    std::string_view param_json,
    const Rect* node_roi = nullptr);

// PetitGiftBadgeReco 核心纯判定：
// 支持 footprint_daily / footprint_badge / footprint_arrow / encyclopedia_group / encyclopedia_badge。
[[nodiscard]] RecoEvalResult eval_gift_badge_reco(
    const ImageView& frame_bgr,
    const CoordMapper& mapper,
    const ClaimVision& claim_vision,
    const ResourceResolver* resolver,
    std::string_view param_json);

// PetitMeteorItemReco 核心纯判定：
// 支持 meteor_types = all / flying / drifting，按行主序返回首个命中流星格位中心框。
[[nodiscard]] RecoEvalResult eval_meteor_item_reco(
    const ImageView& frame_bgr,
    const ImageView* flying_tpl,
    const ImageView* drifting_tpl,
    const ResourceResolver* resolver,
    std::string_view param_json);

// 严格校验并归一化星空码（4..32 位 ASCII 字母数字，允许输入含连字符 '-' 与首尾空白；非法返回空串）。
[[nodiscard]] std::string validate_and_normalize_masked_star_code(std::string_view raw);

// 判断 abort_after_guard 命中的 PaymentRiskBlocked 是否仅来自主世界左侧任务追踪栏误命中：
// 仅当 is_main_world_hud 为 true，且排除最左侧任务追踪栏（hit.box.right() <= 340*s，空 box 保守保留）
// 后的居中弹窗核心区及底部提示区不含任何付费/退出风险词时返回 true；其余一律保守返回 false。
[[nodiscard]] bool is_left_tracker_only_payment_false_positive(
    bool is_main_world_hud,
    const std::vector<OcrHit>& modal_hits,
    const std::vector<OcrHit>& prompt_hits,
    const CoordMapper& mapper,
    const perception::UiLexicon* lexicon = nullptr);

// PetitGuardInterruptAction 核心薄委托实现（guard_all / dismiss_reward / open_phone / return_hud / abort_after_guard）。
[[nodiscard]] bool run_guard_interrupt_action(TaskContext& ctx, std::string_view param_json);

// PetitMaskedInputAction 核心薄委托实现（校验星码、脱敏日志、点击输入框并注入文本）。
[[nodiscard]] bool run_masked_input_action(TaskContext& ctx, std::string_view param_json);

} // namespace petit::agent_rt
