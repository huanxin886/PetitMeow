#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"

namespace petit {
class VirtualJoystick;
} // namespace petit

namespace petit::detail::recovery {

enum class ModalSafetyVerdict {
    Safe,
    RiskStopped,
    DeferToNetworkGuard,
    UnverifiedNoOcr,
};

[[nodiscard]] std::string compact_ws(std::string_view sv);
[[nodiscard]] bool is_game_exit_button_text(std::string_view raw);

// 对暖白/居中模态框做任何点击前必须先排除顶号/风控/支付/纯退出/断线弹窗，
// 无 OCR 能力时严禁放行 Safe，防止在无法核验文本的情况下误点「退出游戏」或未知按钮。
[[nodiscard]] ModalSafetyVerdict evaluate_modal_safety_before_click(
    TaskContext& ctx,
    const ImageView& fv,
    VirtualJoystick* stick,
    const std::vector<OcrHit>& extra_hits);

[[nodiscard]] bool is_map_track_cancel_text(std::string_view compact);
[[nodiscard]] bool is_explicit_exit_text(std::string_view raw);
[[nodiscard]] bool is_danger_choice_text(std::string_view raw);
[[nodiscard]] bool is_system_toast_text(std::string_view raw);
[[nodiscard]] bool is_choice_noise_text(std::string_view raw);
[[nodiscard]] bool is_input_prompt_choice_text(std::string_view raw);
[[nodiscard]] bool is_world_interact_text(std::string_view raw);
[[nodiscard]] bool rects_overlap(const Rect& a, const Rect& b) noexcept;
[[nodiscard]] bool is_rect_in_excluded_hud_action_or_toast(const Rect& box,
                                                            const CoordMapper& mapper) noexcept;

// 无奶油气泡（纯 [pills ]）专用局部 OCR：仅识别已过滤胶囊的包围盒，严禁整框扫 dialogue_choice 吃到右上 HUD/中轴吐司。
[[nodiscard]] std::vector<OcrHit> collect_pill_only_ocr_hits(TaskContext& ctx,
                                                             const ImageView& fv,
                                                             const std::vector<Rect>& pills);

[[nodiscard]] std::vector<OcrHit> collect_choice_ocr_hits(TaskContext& ctx,
                                                          const ImageView& fv,
                                                          const std::vector<Rect>& pills);

// 在给定候选 OCR 列表与视觉胶囊中选出最安全的退出/推进目标点。
// allow_non_exit_fallback 仅在奶油气泡或对话模板确认命中时为 true；纯 [pills ] 未命中显式退出词时恒返回 nullopt（零盲点）。
[[nodiscard]] std::optional<Point> pick_safe_choice_click_point(
    const std::vector<OcrHit>& hits,
    const std::vector<Rect>& pills,
    bool allow_non_exit_fallback,
    bool* out_used_explicit_exit = nullptr);

} // namespace petit::detail::recovery
