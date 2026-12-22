#pragma once

#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "petit/tasks_v2.hpp"

namespace petit::routine {

enum class ChatPillKind { NormalReply, ChatEntry, Submenu, Exit, Skip };

struct NpcChatProfile {
    std::vector<std::string> talk_keywords = {"交谈", "对话", "聊天"};
    double menu_reclick_cooldown_s = 1.6;
    int max_cancel_streak = 3;
    int max_empty_choice_streak = 3;
    int max_nav_failures = 2;
};

NpcChatProfile load_npc_chat_profile(const TaskContext& ctx);

std::string normalize_reply_key(std::string_view text);

ChatPillKind classify_npc_choice(std::string_view text, std::string_view target_name);

// 优先选择不会触发自由输入弹窗的普通回复：排除避让表 -> 排除输入触发词 -> 记忆确认 -> 安全否定 -> 首项。
std::optional<OcrHit> choose_best_normal_reply(const std::vector<OcrHit>& normal_hits,
                                               const std::set<std::string>& avoided_keys);

// 自由输入弹窗取消按钮双核校验。
std::optional<OcrHit> find_modal_cancel_hit(TaskContext& ctx,
                                            const ImageView& fv,
                                            const Rect& modal_btns_roi,
                                            const Rect& modal_title_roi);

void sort_hits_reading_order(std::vector<OcrHit>& hits);

// 收集对话选项胶囊：先按视觉胶囊逐框 +6x4 扩边局部 OCR，缺字或未见入口时补跑整框 OCR 归并。
std::vector<OcrHit> collect_dialogue_choices(TaskContext& ctx,
                                             const ImageView& fv,
                                             const Rect& choice_roi,
                                             const std::vector<Rect>& pills,
                                             std::string_view target_name);

// 等待对话退出至大世界 HUD（带硬超时、连续同钮点击上限与自由输入弹窗兜底取消）。
bool wait_dialogue_exit(TaskContext& ctx,
                        const Rect& choice_roi,
                        const Rect& modal_btns_roi,
                        const Rect& modal_title_roi,
                        std::string_view target_name,
                        std::optional<Rect> initial_exit_box = std::nullopt,
                        double timeout_s = 3.5,
                        int max_exit_clicks = 4);

} // namespace petit::routine
