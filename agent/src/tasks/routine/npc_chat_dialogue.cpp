#include "npc_chat_dialogue.hpp"
#include "routine_common.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <set>

#include "petit/common/text/ascii_str.hpp"
#include "petit/nav/resident_catalog.hpp"
#include "petit/task_recovery.hpp"

namespace petit::routine {

namespace {

bool is_exact_target_name_ghost(std::string_view text, std::string_view target_name) {
    if (target_name.empty()) return false;
    const std::string compact = detail::compact_ascii_ws(text);
    if (compact.empty()) return false;
    for (const auto& cand : nav::resident_name_candidates(target_name)) {
        if (compact == cand) return true;
    }
    return false;
}

bool is_input_trigger_reply(std::string_view text) {
    const std::string compact = detail::compact_ascii_ws(text);
    if (compact.empty()) return false;
    if (common::ends_with(compact, "……") || common::ends_with(compact, "…") || common::ends_with(compact, "...")) {
        return true;
    }
    static constexpr std::array<std::string_view, 60> kInputTriggers = {
        "自己说", "输入", "写下", "我想输入", "自己写",
        "最近看过", "最近听过", "最近玩过", "最近吃过", "最近喝过", "最近读过",
        "最近追过", "最近去过", "最近逛过", "最近买过", "最近做过", "最近学过",
        "最近爱上", "最近迷上", "最近在看", "最近在听", "最近在玩", "最近在读",
        "最近在追", "最近在学",
        "其他歌曲", "其他音乐", "其他饮料", "其他饮品", "其他食物", "其他美食",
        "其他甜品", "其他水果", "其他电影", "其他书籍", "其他书", "其他动画",
        "其他动漫", "其他番", "其他剧", "其他游戏", "其他运动", "其他爱好",
        "其他颜色", "其他动物", "其他宠物", "其他地方",
        "有听其他", "有看其他", "有玩其他", "有吃其他", "有喝其他",
        "喜欢喝其他", "喜欢吃其他", "喜欢看其他", "喜欢听其他", "喜欢玩其他",
        "最近换了", "换一个", "改一下",
    };
    return common::contains_any(compact, kInputTriggers);
}

bool is_memory_confirm_reply(std::string_view text) {
    static constexpr std::array<std::string_view, 7> kConfirm = {
        "对，我", "对,我", "对啊", "是的", "没错", "还是喜欢", "一直喜欢",
    };
    return common::contains_any(detail::compact_ascii_ws(text), kConfirm);
}

bool is_decline_no_input_reply(std::string_view text) {
    const std::string compact = detail::compact_ascii_ws(text);
    if (compact.empty()) return false;
    const std::string key = normalize_reply_key(compact);
    static constexpr std::array<std::string_view, 11> kExact = {
        "没有", "没", "无", "还没有", "都没有", "都没看", "都没听", "都没玩", "不确定", "随便", "都行",
    };
    if (std::find(kExact.begin(), kExact.end(), key) != kExact.end()) return true;
    static constexpr std::array<std::string_view, 39> kSub = {
        "没看", "没听", "没玩", "没吃", "没喝", "没读", "没追", "没去", "没逛", "没买", "没做", "没学",
        "暂时没有", "没有什么", "没有特别", "没有喜欢", "没什么", "还没",
        "想不起", "记不清", "记不得", "说不上", "不太清楚", "不知道",
        "不怎么", "不太看", "不太听", "不太玩", "不太吃", "不太喝", "不太喜欢",
        "平时不", "不爱看", "不爱听", "不爱吃", "不爱喝", "都不", "保密", "是秘密",
    };
    return common::contains_any(compact, kSub);
}

bool boxes_nearly_same(const Rect& a, const Rect& b) noexcept {
    return std::abs(a.x - b.x) <= 6 && std::abs(a.y - b.y) <= 6 &&
           std::abs(a.w - b.w) <= 8 && std::abs(a.h - b.h) <= 8;
}

} // namespace

NpcChatProfile load_npc_chat_profile(const TaskContext& ctx) {
    NpcChatProfile p{};
    const auto prof = load_routine_profile(ctx);
    const auto sec = prof.root().section("npc_chat");
    p.talk_keywords = sec.read_string_list("talk_keywords", p.talk_keywords, true);
    p.menu_reclick_cooldown_s = sec.read_double("menu_reclick_cooldown_s", p.menu_reclick_cooldown_s, 0.2, 15.0);
    p.max_cancel_streak = sec.read_int("max_cancel_streak", p.max_cancel_streak, 1, 15);
    p.max_empty_choice_streak = sec.read_int("max_empty_choice_streak", p.max_empty_choice_streak, 1, 15);
    p.max_nav_failures = sec.read_int("max_nav_failures", p.max_nav_failures, 1, 10);
    return p;
}

std::string normalize_reply_key(std::string_view text) {
    std::string s = detail::compact_ascii_ws(text);
    static constexpr std::array<std::string_view, 10> kTailPunct = {
        "……", "…", ".", ",", "，", "。", "！", "？", "!", "?",
    };
    bool stripped = true;
    while (stripped && !s.empty()) {
        stripped = false;
        for (std::string_view p : kTailPunct) {
            if (common::ends_with(s, p)) {
                s.resize(s.size() - p.size());
                stripped = true;
                break;
            }
        }
    }
    return s;
}

ChatPillKind classify_npc_choice(std::string_view text, std::string_view target_name) {
    const std::string compact = detail::compact_ascii_ws(text);
    if (compact.empty() || is_exact_target_name_ghost(compact, target_name)) return ChatPillKind::Skip;

    static constexpr std::array<std::string_view, 17> kChat = {
        "找你聊天", "我们聊天吧", "聊天吧", "和你聊聊", "聊一聊", "闲聊", "聊点什么",
        "聊聊吗", "聊聊天", "随便聊聊", "再聊聊", "陪你聊聊", "一起聊聊", "聊会儿",
        "聊两句", "说说话", "唠唠",
    };
    static constexpr std::array<std::string_view, 7> kSub = {
        "找你有点事", "有点事找你", "我有事找你", "有事找你", "找你有事", "有事想找你", "有点事",
    };
    static constexpr std::array<std::string_view, 27> kExit = {
        "现在没事了", "没事了", "没什么事", "晚点再聊", "待会再聊", "一会儿再聊",
        "下次再聊", "下次聊", "下次再说", "还是下次", "下次再来", "下次见",
        "改天再聊", "改天再说", "以后再说", "回头再聊", "有空再聊",
        "我想好再找你", "想好再找你", "想好了再", "先不聊了", "先这样", "不打扰了",
        "再见", "先走了", "回见", "离开",
    };
    static constexpr std::array<std::string_view, 48> kSkip = {
        "这礼物", "送礼", "送礼物", "送份礼物", "赠礼", "赠送", "赠送礼物", "礼物",
        "去星空街市", "星空街市", "传送", "购买", "商店", "商城", "买点什么", "买东西", "卖东西", "出售", "逛街",
        "充值", "兑换", "委托", "帮忙", "拍照", "合影", "邀约", "装扮", "友邻服饰", "换装",
        "搬家", "定居", "邀请入住", "管理", "浇水", "一起散步", "邀你同行",
        "星海旅行", "星海航行", "去星海", "返回星球", "出海", "唤舟",
        "菜价", "开石", "扩建", "改造", "取消寻找", "取消追踪",
    };
    if (common::contains_any(compact, kSkip)) return ChatPillKind::Skip;
    const bool is_cancel_exit = (compact.find("取消") != std::string::npos) &&
                                (compact.find("取消寻找") == std::string::npos) &&
                                (compact.find("取消追踪") == std::string::npos);
    if (common::contains_any(compact, kExit) || is_cancel_exit) return ChatPillKind::Exit;
    if (common::contains_any(compact, kChat)) return ChatPillKind::ChatEntry;
    if (common::contains_any(compact, kSub)) return ChatPillKind::Submenu;
    return ChatPillKind::NormalReply;
}

std::optional<OcrHit> choose_best_normal_reply(const std::vector<OcrHit>& normal_hits,
                                               const std::set<std::string>& avoided_keys) {
    if (normal_hits.empty()) return std::nullopt;
    if (normal_hits.size() == 1) return normal_hits.front();

    std::vector<const OcrHit*> non_avoided;
    non_avoided.reserve(normal_hits.size());
    for (const auto& h : normal_hits) {
        const std::string key = normalize_reply_key(h.text);
        if (!key.empty() && avoided_keys.count(key) > 0) continue;
        non_avoided.push_back(&h);
    }
    if (non_avoided.empty()) {
        for (const auto& h : normal_hits) non_avoided.push_back(&h);
    }

    std::vector<const OcrHit*> safe;
    safe.reserve(non_avoided.size());
    for (const OcrHit* h : non_avoided) {
        if (!is_input_trigger_reply(h->text)) safe.push_back(h);
    }
    if (safe.empty()) safe = non_avoided;
    for (const OcrHit* h : safe) {
        if (is_memory_confirm_reply(h->text)) return *h;
    }
    for (const OcrHit* h : safe) {
        if (is_decline_no_input_reply(h->text)) return *h;
    }
    return *safe.front();
}

std::optional<OcrHit> find_modal_cancel_hit(TaskContext& ctx,
                                            const ImageView& fv,
                                            const Rect& modal_btns_roi,
                                            const Rect& modal_title_roi) {
    const auto btn_hits = detail::ocr_roi(ctx, fv, modal_btns_roi);
    if (ctx.should_stop()) return std::nullopt;

    std::optional<OcrHit> cancel_hit;
    bool has_confirm = false;
    for (const auto& h : btn_hits) {
        const std::string compact = detail::compact_ascii_ws(h.text);
        if (!cancel_hit.has_value() && compact.find("取消") != std::string::npos &&
            compact.find("取消寻找") == std::string::npos && compact.find("取消追踪") == std::string::npos) {
            cancel_hit = h;
        }
        if (compact.find("确认") != std::string::npos || compact.find("确定") != std::string::npos) {
            has_confirm = true;
        }
    }
    if (!cancel_hit.has_value()) return std::nullopt;
    if (has_confirm) return cancel_hit;
    for (const auto& h : detail::ocr_roi(ctx, fv, modal_title_roi)) {
        const std::string compact = detail::compact_ascii_ws(h.text);
        if (compact.find("输入") != std::string::npos || compact.find("请入") != std::string::npos) {
            return cancel_hit;
        }
    }
    return std::nullopt;
}

void sort_hits_reading_order(std::vector<OcrHit>& hits) {
    std::sort(hits.begin(), hits.end(), [](const OcrHit& a, const OcrHit& b) {
        return (a.box.y != b.box.y) ? (a.box.y < b.box.y) : (a.box.x < b.box.x);
    });
}

std::vector<OcrHit> collect_dialogue_choices(TaskContext& ctx,
                                             const ImageView& fv,
                                             const Rect& choice_roi,
                                             const std::vector<Rect>& pills,
                                             std::string_view target_name) {
    std::vector<OcrHit> out;
    if (!ctx.mapper || fv.empty() || ctx.should_stop()) return out;

    const double s = std::max(0.25, ctx.mapper->scale());
    const int pad_x = std::max(2, static_cast<int>(std::lround(6.0 * s)));
    const int pad_y = std::max(2, static_cast<int>(std::lround(4.0 * s)));
    const int dedup_dy = std::max(10, static_cast<int>(std::lround(16.0 * s)));

    auto append_dedup = [&](const OcrHit& cand) {
        const std::string compact = detail::compact_ascii_ws(cand.text);
        if (compact.empty() || is_exact_target_name_ghost(compact, target_name)) return;
        const int cy = cand.box.center().y;
        for (const auto& existing : out) {
            if (std::abs(existing.box.center().y - cy) <= dedup_dy &&
                detail::compact_ascii_ws(existing.text) == compact) {
                return;
            }
        }
        out.push_back(cand);
    };

    if (pills.empty()) {
        auto full_hits = detail::ocr_roi(ctx, fv, choice_roi);
        if (ctx.should_stop()) return {};
        sort_hits_reading_order(full_hits);
        for (const auto& h : full_hits) append_dedup(h);
        return out;
    }

    std::vector<std::string> pill_texts(pills.size());
    bool any_pill_empty = false;
    bool has_entry_or_sub = false;
    for (std::size_t i = 0; i < pills.size(); ++i) {
        if (ctx.should_stop()) return {};
        const Rect& p = pills[i];
        const Rect padded = Rect{p.x - pad_x, p.y - pad_y, p.w + 2 * pad_x, p.h + 2 * pad_y}
                                .clamped(fv.width(), fv.height());
        auto hits = detail::ocr_roi(ctx, fv, padded);
        if (ctx.should_stop()) return {};
        sort_hits_reading_order(hits);
        std::string combined;
        for (const auto& h : hits) combined += common::trim_ascii(h.text);
        const std::string compact = detail::compact_ascii_ws(combined);
        if (compact.empty() || is_exact_target_name_ghost(compact, target_name)) {
            any_pill_empty = true;
            continue;
        }
        pill_texts[i] = std::move(combined);
        const ChatPillKind k = classify_npc_choice(pill_texts[i], target_name);
        if (k == ChatPillKind::ChatEntry || k == ChatPillKind::Submenu) has_entry_or_sub = true;
    }

    std::vector<OcrHit> scattered_safe_hits;
    if (any_pill_empty || !has_entry_or_sub) {
        auto full_hits = detail::ocr_roi(ctx, fv, choice_roi);
        if (ctx.should_stop()) return {};
        sort_hits_reading_order(full_hits);
        std::vector<std::string> fallback_texts(pills.size());
        for (const auto& h : full_hits) {
            const std::string compact = detail::compact_ascii_ws(h.text);
            if (compact.empty() || is_exact_target_name_ghost(compact, target_name)) continue;
            const Point c = h.box.center();
            std::size_t best_idx = pills.size();
            int best_overlap = 0;
            for (std::size_t i = 0; i < pills.size(); ++i) {
                const Rect& p = pills[i];
                const Rect expanded{p.x - pad_x, p.y - pad_y, p.w + 2 * pad_x, p.h + 2 * pad_y};
                if (c.x >= expanded.x && c.x <= expanded.right() && c.y >= expanded.y && c.y <= expanded.bottom()) {
                    best_idx = i;
                    break;
                }
                const int ox = std::max(0, std::min(h.box.right(), expanded.right()) - std::max(h.box.x, expanded.x));
                const int oy = std::max(0, std::min(h.box.bottom(), expanded.bottom()) - std::max(h.box.y, expanded.y));
                if (ox * oy > best_overlap) { best_overlap = ox * oy; best_idx = i; }
            }
            if (best_idx < pills.size()) {
                if (pill_texts[best_idx].empty()) fallback_texts[best_idx] += common::trim_ascii(h.text);
            } else {
                const ChatPillKind k = classify_npc_choice(compact, target_name);
                if (k == ChatPillKind::ChatEntry || k == ChatPillKind::Submenu || k == ChatPillKind::Exit) {
                    scattered_safe_hits.push_back(h);
                }
            }
        }
        for (std::size_t i = 0; i < pills.size(); ++i) {
            if (pill_texts[i].empty() && !fallback_texts[i].empty() &&
                !is_exact_target_name_ghost(fallback_texts[i], target_name)) {
                pill_texts[i] = std::move(fallback_texts[i]);
            }
        }
    }

    for (std::size_t i = 0; i < pills.size(); ++i) {
        if (!pill_texts[i].empty()) append_dedup(OcrHit{pill_texts[i], pills[i], 1.0});
    }
    for (const auto& h : scattered_safe_hits) append_dedup(h);
    return out;
}

bool wait_dialogue_exit(TaskContext& ctx,
                        const Rect& choice_roi,
                        const Rect& modal_btns_roi,
                        const Rect& modal_title_roi,
                        std::string_view target_name,
                        std::optional<Rect> initial_exit_box,
                        double timeout_s,
                        int max_exit_clicks) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) return false;
    const double start_at = ctx.clock->now_s();
    const double base_timeout = std::max(0.0, timeout_s);
    double deadline = start_at + base_timeout;
    const double hard_deadline = start_at + std::max(base_timeout, std::min(10.0, base_timeout * 3.0));
    const int kMaxExitClicks = std::max(1, max_exit_clicks);

    int absent_frames = 0, empty_pill_retries = 0;
    int exit_clicks = initial_exit_box.has_value() ? 1 : 0;
    int same_click_streak = initial_exit_box.has_value() ? 1 : 0;
    int last_click_kind = initial_exit_box.has_value() ? 1 : 0;
    Rect last_click_box = initial_exit_box.value_or(Rect{});
    double last_click_t = initial_exit_box.has_value() ? start_at : -1e9;
    std::uint64_t dlg_frame_seq = 0;
    perception::FramePerception dlg_fp;
    services::DialogueService dlg_svc{};
    services::ServiceContext dlg_sctx = detail::make_service_context(ctx);
    services::GuardPolicy dlg_policy = services::GuardPolicy::standard();
    dlg_policy.release_joystick_before_act = false;

    auto try_bounded_click = [&](int kind, const OcrHit& hit) -> int {
        const double click_now = ctx.clock->now_s();
        if ((click_now - last_click_t) < 0.45) return 0;
        const bool same = (last_click_kind == kind && boxes_nearly_same(last_click_box, hit.box));
        const int next_streak = same ? (same_click_streak + 1) : 1;
        if (exit_clicks >= kMaxExitClicks || next_streak > 3) return -1;
        ++exit_clicks;
        last_click_kind = kind;
        last_click_box = hit.box;
        same_click_streak = next_streak;
        last_click_t = click_now;
        detail::click_hit_or(ctx, hit, hit.box.center());
        ctx.clock->sleep_s(0.45);
        deadline = std::min(hard_deadline, std::max(deadline, ctx.clock->now_s() + 1.5));
        return 1;
    };

    while (!ctx.should_stop()) {
        const double now = ctx.clock->now_s();
        if (now >= deadline || now >= hard_deadline) return false;
        auto cap = ctx.frames->capture();
        if (!cap.ok()) return false;
        const ImageView fv = cap.value.view();

        dlg_fp.reset_for_frame(fv, ++dlg_frame_seq);
        const auto dlg_v = dlg_svc.evaluate(dlg_fp, dlg_sctx, dlg_policy, now);
        const auto& dp = *dlg_fp.cached_dialogue();
        const bool has_bubble = dp.has_cream_bubble;
        if (!has_bubble && dp.has_dark_broadcast) {
            const auto adv = dlg_svc.advance(dlg_sctx, dlg_fp, dlg_policy);
            if (ctx.should_stop() || adv.verdict.is_blocked_forbid()) return false;
            if (adv.acted) {
                absent_frames = 0;
                ctx.clock->sleep_s(0.42);
                continue;
            }
            if (adv.verdict.status == services::DialogueStatus::ReboundBlocked) {
                absent_frames = 0;
                ctx.clock->sleep_s(0.22);
                continue;
            }
        }
        if (ctx.should_stop() || dlg_v.is_blocked_forbid()) return false;

        const auto& pills = dp.choice_pills;
        const bool waiting_dots = has_bubble && pills.empty() && dlg_v.waiting_dots;
        if (waiting_dots) {
            absent_frames = 0;
            empty_pill_retries = 0;
            ctx.clock->sleep_s(0.25);
            continue;
        }
        const auto& dhit = dlg_svc.last_dialogue_hit();
        const auto choice_ocr = (has_bubble || dhit.has_value())
                                    ? collect_dialogue_choices(ctx, fv, choice_roi, pills, target_name)
                                    : std::vector<OcrHit>{};
        if (ctx.should_stop()) return false;

        if (has_bubble || dhit.has_value() || !pills.empty() || !choice_ocr.empty()) {
            absent_frames = 0;
            if (!pills.empty() && choice_ocr.empty()) {
                if (++empty_pill_retries > 3) return false;
                ctx.clock->sleep_s(0.22);
                continue;
            }
            empty_pill_retries = 0;

            std::optional<OcrHit> exit_opt;
            for (const auto& h : choice_ocr) {
                if (classify_npc_choice(h.text, target_name) == ChatPillKind::Exit) { exit_opt = h; break; }
            }
            if (exit_opt.has_value()) {
                const int rc = try_bounded_click(1, *exit_opt);
                if (rc < 0) return false;
                if (rc > 0) continue;
            }
            if (choice_ocr.empty() && pills.empty() && !waiting_dots && (has_bubble || dhit.has_value())) {
                if (kMaxExitClicks <= 1) return false;
                const auto adv = dlg_svc.advance(dlg_sctx, dlg_fp, dlg_policy);
                if (ctx.should_stop() || adv.verdict.is_blocked_forbid()) return false;
                ctx.clock->sleep_s(adv.acted ? 0.42 : 0.22);
                continue;
            }
            ctx.clock->sleep_s(waiting_dots ? 0.25 : 0.22);
            continue;
        }

        empty_pill_retries = 0;
        if (is_text_input_modal_open(fv, *ctx.mapper)) {
            const auto cancel = find_modal_cancel_hit(ctx, fv, modal_btns_roi, modal_title_roi);
            if (ctx.should_stop()) return false;
            if (cancel.has_value()) {
                absent_frames = 0;
                const int rc = try_bounded_click(2, *cancel);
                if (rc < 0) return false;
                if (rc == 0) ctx.clock->sleep_s(0.22);
                continue;
            }
        }
        if ((ctx.hud_probe && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper)) || ++absent_frames >= 4) {
            return true;
        }
        ctx.clock->sleep_s(0.22);
    }
    return false;
}

} // namespace petit::routine
