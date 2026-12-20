#include "petit/tasks_v2.hpp"
#include "task_internal.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "petit/exploration_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/resident_catalog.hpp"
#include "petit/network_recovery.hpp"
#include "petit/task_recovery.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit {

namespace {

bool is_submit_ready_text(std::string_view text) {
    if (text.find("兑换") == std::string_view::npos) return false;
    if (text.find("（") != std::string_view::npos || text.find("）") != std::string_view::npos) {
        return false;
    }
    for (char c : text) {
        if (std::isdigit(static_cast<unsigned char>(c)) || c == 's' || c == 'S' || c == '(' || c == ')') {
            return false;
        }
    }
    return true;
}

// 收起 Android Unity TouchScreenKeyboard 输入条（虚拟屏贴底 y=616..720，「确定」在 (1215, 668)；
// 物理屏弹软键盘时会上移至键盘上方；支持浅色纯白条、深色主题暗条及 submit 不可见时的右侧纵带「确定/完成」兜底）。
bool dismiss_unity_keyboard_bar_on_frame(TaskContext& ctx,
                                         const ImageView& fv,
                                         bool allow_wide_right_scan = false) {
    if (!ctx.touch || !ctx.clock || !ctx.mapper || fv.empty()) return false;

    const Rect bottom_btn_roi = detail::map_720(*ctx.mapper, 1120, 600, 160, 120);
    if (auto hit = detail::find_ocr_roi(ctx, fv, bottom_btn_roi, {"确定", "完成", "Done"});
        hit.has_value() && !hit->box.empty()) {
        (void)ctx.touch->click(hit->box.center().x, hit->box.center().y);
        ctx.clock->sleep_s(0.35);
        return true;
    }

    // 物理屏有软键盘遮挡时，扫描中部全宽纯白横条或深色主题暗灰横条，并在其右侧找「确定/完成」。
    if (fv.channels() >= 3) {
        const double sc = std::max(0.25, ctx.mapper->scale());
        const Rect scan = detail::map_720(*ctx.mapper, 100, 240, 960, 360).clamped(fv.width(), fv.height());
        const int step_y = std::max(4, static_cast<int>(std::lround(12.0 * sc)));
        const int step_x = std::max(8, scan.w / 32);
        const int max_dark_bar_h = std::max(step_y * 4, static_cast<int>(std::lround(140.0 * sc)));

        auto scan_horizontal_bar = [&](auto&& pixel_pred, int max_bar_h) -> std::pair<int, int> {
            int bar_top = -1;
            int bar_bot = -1;
            for (int y = scan.y; y < scan.bottom(); y += step_y) {
                int total = 0;
                int matched = 0;
                for (int x = scan.x; x < scan.right(); x += step_x) {
                    const std::uint8_t* p = fv.ptr(x, y);
                    ++total;
                    if (pixel_pred(p[0], p[1], p[2])) ++matched;
                }
                if (total > 0 && matched * 4 >= total * 3) {
                    if (bar_top < 0) bar_top = y;
                    bar_bot = y + step_y;
                } else if (bar_top >= 0 && (bar_bot - bar_top) >= step_y * 2) {
                    if (max_bar_h <= 0 || (bar_bot - bar_top) <= max_bar_h) {
                        return {bar_top, bar_bot};
                    }
                    bar_top = -1;
                    bar_bot = -1;
                } else {
                    bar_top = -1;
                    bar_bot = -1;
                }
            }
            if (bar_top >= 0 && (bar_bot - bar_top) >= step_y * 2 &&
                (max_bar_h <= 0 || (bar_bot - bar_top) <= max_bar_h)) {
                return {bar_top, bar_bot};
            }
            return {-1, -1};
        };

        auto try_click_bar_right = [&](int bar_top, int bar_bot) -> bool {
            if (bar_top < 0 || (bar_bot - bar_top) < step_y * 2) return false;
            const Rect right_roi = detail::map_720(*ctx.mapper, 1080, 0, 200, 720);
            const Rect bar_btn = Rect{right_roi.x, bar_top - step_y, right_roi.w, (bar_bot - bar_top) + step_y * 2}
                                     .clamped(fv.width(), fv.height());
            if (auto hit = detail::find_ocr_roi(ctx, fv, bar_btn, {"确定", "完成", "Done"});
                hit.has_value() && !hit->box.empty()) {
                (void)ctx.touch->click(hit->box.center().x, hit->box.center().y);
                ctx.clock->sleep_s(0.35);
                return true;
            }
            return false;
        };

        const auto [white_top, white_bot] = scan_horizontal_bar(
            [](std::uint8_t b, std::uint8_t g, std::uint8_t r) {
                return b >= 230 && g >= 230 && r >= 230;
            },
            0);
        if (try_click_bar_right(white_top, white_bot)) {
            return true;
        }

        // 深色主题/第三方深色输入条（中性低饱和暗灰/深炭横条，排除纯黑整屏）。
        const auto [dark_top, dark_bot] = scan_horizontal_bar(
            [](std::uint8_t b, std::uint8_t g, std::uint8_t r) {
                const int mx = std::max({static_cast<int>(b), static_cast<int>(g), static_cast<int>(r)});
                const int mn = std::min({static_cast<int>(b), static_cast<int>(g), static_cast<int>(r)});
                return mx >= 12 && mx <= 95 && (mx - mn) <= 24;
            },
            max_dark_bar_h);
        if (try_click_bar_right(dark_top, dark_bot)) {
            return true;
        }
    }

    // 当调用方确认 submit_roi 不可见（非冷却态）时，放宽扫描右侧纵带查找精确「确定/完成/Done」按键。
    if (allow_wide_right_scan) {
        const Rect mid_right_roi = detail::map_720(*ctx.mapper, 1080, 180, 200, 440);
        for (const auto& h : detail::ocr_roi(ctx, fv, mid_right_roi)) {
            if (h.box.empty()) continue;
            std::string_view sv(h.text);
            while (!sv.empty() && static_cast<unsigned char>(sv.front()) <= 0x20u) sv.remove_prefix(1);
            while (!sv.empty() && static_cast<unsigned char>(sv.back()) <= 0x20u) sv.remove_suffix(1);
            if (sv == "确定" || sv == "完成" || sv == "Done" || sv == "DONE") {
                (void)ctx.touch->click(h.box.center().x, h.box.center().y);
                ctx.clock->sleep_s(0.35);
                return true;
            }
        }
    }
    return false;
}

bool dismiss_unity_keyboard_bar(TaskContext& ctx) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) return false;
    auto cap = ctx.frames->capture();
    if (!cap.ok()) return false;
    return dismiss_unity_keyboard_bar_on_frame(ctx, cap.value.view());
}

enum class ChatPillKind {
    NormalReply,
    ChatEntry,
    Submenu,
    Exit,
    Skip,
};

std::string trim_ascii_ws(std::string_view sv) {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return std::string(sv);
}

std::string compact_ascii_ws(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            out.push_back(c);
        }
    }
    return out;
}

bool ends_with_sv(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

bool starts_with_sv(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

// 归一化回复文案用于去重/避坑记忆（兼容 PaddleOCR 偶发丢失末尾省略号或标点）。
std::string normalize_reply_key(std::string_view text) {
    std::string s = compact_ascii_ws(text);
    static constexpr std::array<std::string_view, 10> kTailPunct = {
        "……", "…", ".", ",", "，", "。", "！", "？", "!", "?",
    };
    bool stripped = true;
    while (stripped && !s.empty()) {
        stripped = false;
        for (std::string_view p : kTailPunct) {
            if (ends_with_sv(s, p)) {
                s.resize(s.size() - p.size());
                stripped = true;
                break;
            }
        }
    }
    return s;
}

bool is_cjk_3b(const unsigned char* p) noexcept {
    const std::uint32_t cp = (static_cast<std::uint32_t>(p[0] & 0x0Fu) << 12) |
                             (static_cast<std::uint32_t>(p[1] & 0x3Fu) << 6) |
                             static_cast<std::uint32_t>(p[2] & 0x3Fu);
    return (p[0] & 0xF0u) == 0xE0u && (p[1] & 0xC0u) == 0x80u && (p[2] & 0xC0u) == 0x80u &&
           cp >= 0x4E00u && cp <= 0x9FFFu;
}

bool split_pure_cjk_chars(std::string_view sv, std::vector<std::string_view>& out) {
    out.clear();
    if (sv.empty() || (sv.size() % 3) != 0) return false;
    const auto* bytes = reinterpret_cast<const unsigned char*>(sv.data());
    for (std::size_t i = 0; i < sv.size(); i += 3) {
        if (!is_cjk_3b(bytes + i)) return false;
        out.push_back(sv.substr(i, 3));
    }
    return !out.empty();
}

// 友邻名匹配：优先走 resident_catalog.hpp 的 4 对双向异体字别名；对 >=3 字纯中文名兼容首尾 2 字 OCR 轻度残缺。
bool matches_resident_name_fuzzy(std::string_view ocr_text, std::string_view target_name) {
    const std::string compact = compact_ascii_ws(ocr_text);
    const std::string target_compact = compact_ascii_ws(target_name);
    if (compact.empty() || target_compact.empty()) return false;
    if (nav::text_matches_resident_name(compact, target_compact)) return true;

    const auto cands = nav::resident_name_candidates(target_compact);
    std::vector<std::string_view> chars;
    for (const auto& cand : cands) {
        if (split_pure_cjk_chars(cand, chars) && chars.size() >= 3) {
            const std::string_view head2(chars[0].data(), 6);
            const std::string_view tail2(chars[chars.size() - 2].data(), 6);
            if (compact.find(head2) != std::string::npos || compact.find(tail2) != std::string::npos) {
                return true;
            }
        }
    }
    return false;
}

bool contains_any_kw(std::string_view compact, const std::initializer_list<std::string_view>& kws) {
    for (std::string_view kw : kws) {
        if (!kw.empty() && compact.find(kw) != std::string_view::npos) return true;
    }
    return false;
}

ChatPillKind classify_npc_choice(std::string_view text, std::string_view target_name) {
    const std::string compact = compact_ascii_ws(text);
    if (compact.empty()) return ChatPillKind::Skip;

    auto has_any = [&](const auto& list) {
        for (std::string_view kw : list) {
            if (!kw.empty() && compact.find(kw) != std::string::npos) return true;
        }
        return false;
    };
    static constexpr std::array<std::string_view, 17> kChat = {
        "找你聊天", "我们聊天吧", "聊天吧", "和你聊聊", "聊一聊", "闲聊", "聊点什么",
        "聊聊吗", "聊聊天", "随便聊聊", "再聊聊", "陪你聊聊", "一起聊聊", "聊会儿",
        "聊两句", "说说话", "唠唠",
    };
    static constexpr std::array<std::string_view, 6> kSub = {
        "找你有点事", "有点事找你", "有事找你", "找你有事", "有事想找你", "有点事",
    };
    static constexpr std::array<std::string_view, 22> kExit = {
        "现在没事了", "没事了", "没什么事", "晚点再聊", "待会再聊", "一会儿再聊",
        "下次再聊", "下次聊", "下次再说", "下次再来", "改天再聊", "回头再聊", "有空再聊",
        "我想好再找你", "想好再找你", "想好了再", "先不聊了", "不打扰了",
        "再见", "先走了", "回见", "离开",
    };
    static constexpr std::array<std::string_view, 46> kSkip = {
        // 核心高风险功能词（送礼/消费/传送/委托/换装/搬家/航行等）
        "送礼", "送礼物", "送份礼物", "赠礼", "赠送", "赠送礼物",
        "去星空街市", "星空街市", "传送", "购买", "商店", "商城", "买点什么", "买东西", "卖东西", "出售", "逛街",
        "充值", "兑换", "委托", "帮忙", "拍照", "合影", "邀约", "装扮", "友邻服饰", "换装",
        "搬家", "定居", "邀请入住", "管理", "浇水", "一起散步", "邀你同行",
        "星海旅行", "星海航行", "去星海", "返回星球", "出海", "唤舟",
        "菜价", "开石", "扩建", "改造",
        // 地图追踪取消按钮严禁混入退出或普通回复
        "取消寻找", "取消追踪",
    };
    // 过滤淡入淡出重叠帧中混入大世界交互胶囊的友邻名（含双向别名）。
    if (!target_name.empty()) {
        for (const auto& cand : nav::resident_name_candidates(target_name)) {
            if (compact == cand) return ChatPillKind::Skip;
        }
    }
    if (has_any(kSkip)) return ChatPillKind::Skip;
    const bool is_cancel_exit = (compact.find("取消") != std::string::npos) &&
                                (compact.find("取消寻找") == std::string::npos) &&
                                (compact.find("取消追踪") == std::string::npos);
    if (has_any(kExit) || is_cancel_exit) return ChatPillKind::Exit;
    if (has_any(kChat)) return ChatPillKind::ChatEntry;
    if (has_any(kSub)) return ChatPillKind::Submenu;
    return ChatPillKind::NormalReply;
}

bool is_input_trigger_reply(std::string_view text) {
    const std::string compact = compact_ascii_ws(text);
    if (compact.empty()) return false;
    if (ends_with_sv(compact, "……") || ends_with_sv(compact, "…") || ends_with_sv(compact, "...")) {
        return true;
    }
    static constexpr std::string_view kInputTriggers[] = {
        "自己说", "输入", "写下", "我想输入", "自己写",
        // 家族 A：首次询问个人偏好（实机已确认书籍/动画/电影等触发「请输入」）。
        "最近看过", "最近听过", "最近玩过", "最近吃过", "最近喝过", "最近读过",
        "最近追过", "最近去过", "最近逛过", "最近买过", "最近做过", "最近学过",
        "最近爱上", "最近迷上", "最近在看", "最近在听", "最近在玩", "最近在读",
        "最近在追", "最近在学",
        // 家族 B：复核已有记忆时的改写入口（如「最近有听其他歌曲」「我喜欢喝其他饮料」）。
        "其他歌曲", "其他音乐", "其他饮料", "其他饮品", "其他食物", "其他美食",
        "其他甜品", "其他水果", "其他电影", "其他书籍", "其他书", "其他动画",
        "其他动漫", "其他番", "其他剧", "其他游戏", "其他运动", "其他爱好",
        "其他颜色", "其他动物", "其他宠物", "其他地方",
        "有听其他", "有看其他", "有玩其他", "有吃其他", "有喝其他",
        "喜欢喝其他", "喜欢吃其他", "喜欢看其他", "喜欢听其他", "喜欢玩其他",
        "最近换了", "换一个", "改一下",
    };
    for (std::string_view kw : kInputTriggers) {
        if (!kw.empty() && compact.find(kw) != std::string::npos) return true;
    }
    return false;
}

// 家族 B 复核已有记忆时的非输入确认答复（如「对，我听了」「对，我喜欢」）。
bool is_memory_confirm_reply(std::string_view text) {
    const std::string compact = compact_ascii_ws(text);
    if (compact.empty()) return false;
    static constexpr std::string_view kConfirm[] = {
        "对，我", "对,我", "对啊", "是的", "没错", "还是喜欢", "一直喜欢",
    };
    for (std::string_view kw : kConfirm) {
        if (!kw.empty() && compact.find(kw) != std::string::npos) return true;
    }
    return false;
}

// 家族 A 首次询问偏好时的安全否定/暂缓答复（如「最近没看书」「暂时没有」）。
bool is_decline_no_input_reply(std::string_view text) {
    const std::string compact = compact_ascii_ws(text);
    if (compact.empty()) return false;
    const std::string key = normalize_reply_key(compact);
    static constexpr std::string_view kExact[] = {
        "没有", "没", "无", "还没有", "都没有", "都没看", "都没听", "都没玩", "不确定", "随便", "都行",
    };
    for (std::string_view ex : kExact) {
        if (key == ex) return true;
    }
    static constexpr std::string_view kSub[] = {
        "没看", "没听", "没玩", "没吃", "没喝", "没读", "没追", "没去", "没逛", "没买", "没做", "没学",
        "暂时没有", "没有什么", "没有特别", "没有喜欢", "没什么", "还没",
        "想不起", "记不清", "记不得", "说不上", "不太清楚", "不知道",
        "不怎么", "不太看", "不太听", "不太玩", "不太吃", "不太喝", "不太喜欢",
        "平时不", "不爱看", "不爱听", "不爱吃", "不爱喝", "都不", "保密", "是秘密",
    };
    for (std::string_view kw : kSub) {
        if (!kw.empty() && compact.find(kw) != std::string::npos) return true;
    }
    return false;
}

// 优先选择不会触发自由输入弹窗的普通回复：
// 1) 单候选直接返回；2) 排除避让表（全排除回退原池）；3) 排除输入触发词（全排除回退第 2 步池）；
// 4) 优先记忆确认 -> 5) 优先安全否定 -> 6) 候选池首项。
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
        if (is_input_trigger_reply(h->text)) continue;
        safe.push_back(h);
    }
    if (safe.empty()) {
        safe = non_avoided;
    }
    for (const OcrHit* h : safe) {
        if (is_memory_confirm_reply(h->text)) return *h;
    }
    for (const OcrHit* h : safe) {
        if (is_decline_no_input_reply(h->text)) return *h;
    }
    return *safe.front();
}

enum class SpeakerCheckResult {
    Match,
    Other,
    Unknown,
};

constexpr std::array<std::string_view, 24> kKnownResidentCatalog = {
    "云果", "绵朵莉", "棉朵莉", "幻雪", "伊佐奇", "多杰朗", "蛮蛮",
    "热贝尔", "热贝儿", "鹤玉", "萨飞里", "萨菲里", "哈佩诺", "缇卡", "媞卡",
    "纳蕾娜", "巴彦", "艾莎莎尼", "莫白", "格连", "墨尔斯", "西薇", "阿莱", "谷多曼",
};

// 校验对话气泡名牌：空或无法辨识保持兼容 (Unknown)，仅明确识出非目标友邻时返回 Other。
SpeakerCheckResult classify_dialogue_speaker(const std::vector<OcrHit>& speaker_hits,
                                             std::string_view target_name) {
    if (target_name.empty() || speaker_hits.empty()) return SpeakerCheckResult::Unknown;

    for (const auto& h : speaker_hits) {
        if (matches_resident_name_fuzzy(h.text, target_name)) {
            return SpeakerCheckResult::Match;
        }
    }

    const auto target_cands = nav::resident_name_candidates(target_name);
    auto is_in_targets = [&](std::string_view known) {
        for (const auto& c : target_cands) {
            if (c == known) return true;
        }
        return false;
    };
    for (const auto& h : speaker_hits) {
        const std::string compact = compact_ascii_ws(h.text);
        for (std::string_view known : kKnownResidentCatalog) {
            if (!is_in_targets(known) && compact.find(known) != std::string::npos) {
                return SpeakerCheckResult::Other;
            }
        }
    }

    static constexpr std::array<std::string_view, 12> kNonSpeakerLabels = {
        "请输入", "取消", "确认", "确定", "跳过", "继续", "对话", "提示", "自动", "历史", "关闭", "返回",
    };
    static constexpr std::array<std::string_view, 11> kSentencePunct = {
        "。", "！", "？", "!", "?", "，", ",", "、", "；", ";", "…",
    };
    static constexpr std::array<std::string_view, 15> kDecor = {
        "[", "]", "【", "】", "(", ")", "（", "）", "·", ":", "：", "-", "—", "「", "」",
    };
    std::vector<std::string_view> cjk_chars;
    for (const auto& h : speaker_hits) {
        const std::string compact = compact_ascii_ws(h.text);
        if (compact.empty()) continue;
        bool has_punct = false;
        for (std::string_view p : kSentencePunct) {
            if (compact.find(p) != std::string::npos) {
                has_punct = true;
                break;
            }
        }
        if (has_punct) continue;

        std::string cleaned = compact;
        bool changed = true;
        while (changed && !cleaned.empty()) {
            changed = false;
            for (std::string_view d : kDecor) {
                if (starts_with_sv(cleaned, d)) {
                    cleaned.erase(0, d.size());
                    changed = true;
                }
                if (ends_with_sv(cleaned, d)) {
                    cleaned.resize(cleaned.size() - d.size());
                    changed = true;
                }
            }
        }
        if (cleaned.empty()) continue;
        bool is_ui_lbl = false;
        for (std::string_view lbl : kNonSpeakerLabels) {
            if (cleaned == lbl) {
                is_ui_lbl = true;
                break;
            }
        }
        if (is_ui_lbl) continue;

        if (split_pure_cjk_chars(cleaned, cjk_chars) && cjk_chars.size() >= 2 && cjk_chars.size() <= 5) {
            return SpeakerCheckResult::Other;
        }
        int ascii_alpha = 0;
        bool all_ident = cleaned.size() >= 3 && cleaned.size() <= 32;
        for (char c : cleaned) {
            const unsigned char uc = static_cast<unsigned char>(c);
            if (std::isalpha(uc)) {
                ++ascii_alpha;
            } else if (!std::isdigit(uc) && c != '_' && c != '-') {
                all_ident = false;
                break;
            }
        }
        if (all_ident && ascii_alpha >= 3) {
            return SpeakerCheckResult::Other;
        }
    }
    return SpeakerCheckResult::Unknown;
}

// 自由输入弹窗取消按钮双核校验：底部命中「取消」（排除「取消寻找/取消追踪」）且同区命中「确认/确定」或标题区命中「输入/请入」。
std::optional<OcrHit> find_modal_cancel_hit(TaskContext& ctx,
                                            const ImageView& fv,
                                            const Rect& modal_btns_roi,
                                            const Rect& modal_title_roi) {
    const auto btn_hits = detail::ocr_roi(ctx, fv, modal_btns_roi);
    if (ctx.should_stop()) return std::nullopt;

    std::optional<OcrHit> cancel_hit;
    bool has_confirm = false;
    for (const auto& h : btn_hits) {
        const std::string compact = compact_ascii_ws(h.text);
        if (!cancel_hit.has_value() &&
            compact.find("取消") != std::string::npos &&
            compact.find("取消寻找") == std::string::npos &&
            compact.find("取消追踪") == std::string::npos) {
            cancel_hit = h;
        }
        if (compact.find("确认") != std::string::npos ||
            compact.find("确定") != std::string::npos) {
            has_confirm = true;
        }
    }
    if (!cancel_hit.has_value()) {
        return std::nullopt;
    }
    if (has_confirm) {
        return cancel_hit;
    }
    for (const auto& h : detail::ocr_roi(ctx, fv, modal_title_roi)) {
        const std::string compact = compact_ascii_ws(h.text);
        if (compact.find("输入") != std::string::npos ||
            compact.find("请入") != std::string::npos) {
            return cancel_hit;
        }
    }
    return std::nullopt;
}

bool boxes_nearly_same(const Rect& a, const Rect& b) noexcept {
    return std::abs(a.x - b.x) <= 6 && std::abs(a.y - b.y) <= 6 &&
           std::abs(a.w - b.w) <= 8 && std::abs(a.h - b.h) <= 8;
}

bool is_exact_target_name_ghost(std::string_view text, std::string_view target_name) {
    if (target_name.empty()) return false;
    const std::string compact = compact_ascii_ws(text);
    if (compact.empty()) return false;
    for (const auto& cand : nav::resident_name_candidates(target_name)) {
        if (compact == cand) return true;
    }
    return false;
}

// 收集对话选项胶囊：先按视觉胶囊逐框 +6×4 扩边局部 OCR（保留金色优先、从上到下顺序），
// 仅在无视觉胶囊、存在胶囊未出字或尚未识出聊天/二级菜单入口时补跑一次整框 OCR 归并；
// 有视觉胶囊时，未落入胶囊盒的散落背景文字仅采信 ChatEntry/Submenu/Exit，严禁误作普通回复点击。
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
        const std::string compact = compact_ascii_ws(cand.text);
        if (compact.empty() || is_exact_target_name_ghost(compact, target_name)) return;
        const int cy = cand.box.center().y;
        for (const auto& existing : out) {
            if (std::abs(existing.box.center().y - cy) <= dedup_dy &&
                compact_ascii_ws(existing.text) == compact) {
                return;
            }
        }
        out.push_back(cand);
    };

    if (pills.empty()) {
        auto full_hits = detail::ocr_roi(ctx, fv, choice_roi);
        if (ctx.should_stop()) return {};
        std::sort(full_hits.begin(), full_hits.end(), [](const OcrHit& a, const OcrHit& b) {
            return (a.box.y != b.box.y) ? (a.box.y < b.box.y) : (a.box.x < b.box.x);
        });
        for (const auto& h : full_hits) {
            append_dedup(h);
        }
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
        std::sort(hits.begin(), hits.end(), [](const OcrHit& a, const OcrHit& b) {
            return (a.box.y != b.box.y) ? (a.box.y < b.box.y) : (a.box.x < b.box.x);
        });
        std::string combined;
        for (const auto& h : hits) {
            combined += trim_ascii_ws(h.text);
        }
        const std::string compact = compact_ascii_ws(combined);
        if (compact.empty() || is_exact_target_name_ghost(compact, target_name)) {
            any_pill_empty = true;
            continue;
        }
        pill_texts[i] = std::move(combined);
        const ChatPillKind k = classify_npc_choice(pill_texts[i], target_name);
        if (k == ChatPillKind::ChatEntry || k == ChatPillKind::Submenu) {
            has_entry_or_sub = true;
        }
    }

    std::vector<OcrHit> scattered_safe_hits;
    if (any_pill_empty || !has_entry_or_sub) {
        auto full_hits = detail::ocr_roi(ctx, fv, choice_roi);
        if (ctx.should_stop()) return {};
        std::sort(full_hits.begin(), full_hits.end(), [](const OcrHit& a, const OcrHit& b) {
            return (a.box.y != b.box.y) ? (a.box.y < b.box.y) : (a.box.x < b.box.x);
        });
        std::vector<std::string> fallback_texts(pills.size());
        for (const auto& h : full_hits) {
            const std::string compact = compact_ascii_ws(h.text);
            if (compact.empty() || is_exact_target_name_ghost(compact, target_name)) continue;

            const Point c = h.box.center();
            std::size_t best_idx = pills.size();
            int best_overlap = 0;
            for (std::size_t i = 0; i < pills.size(); ++i) {
                const Rect& p = pills[i];
                const Rect expanded{p.x - pad_x, p.y - pad_y, p.w + 2 * pad_x, p.h + 2 * pad_y};
                if (c.x >= expanded.x && c.x <= expanded.right() &&
                    c.y >= expanded.y && c.y <= expanded.bottom()) {
                    best_idx = i;
                    break;
                }
                const int ox = std::max(0, std::min(h.box.right(), expanded.right()) - std::max(h.box.x, expanded.x));
                const int oy = std::max(0, std::min(h.box.bottom(), expanded.bottom()) - std::max(h.box.y, expanded.y));
                const int area = ox * oy;
                if (area > best_overlap) {
                    best_overlap = area;
                    best_idx = i;
                }
            }
            if (best_idx < pills.size()) {
                if (pill_texts[best_idx].empty()) {
                    fallback_texts[best_idx] += trim_ascii_ws(h.text);
                }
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
        if (!pill_texts[i].empty()) {
            append_dedup(OcrHit{pill_texts[i], pills[i], 1.0});
        }
    }
    for (const auto& h : scattered_safe_hits) {
        append_dedup(h);
    }
    return out;
}

// 退出阶段硬超时（上限 10s）+ 连续点击同一按钮上限 3 次 + 总退出点击上限可配置（默认 4 次，错人退出限 1 次）。
bool wait_dialogue_exit(TaskContext& ctx,
                        const Rect& choice_roi,
                        const Rect& modal_btns_roi,
                        const Rect& modal_title_roi,
                        const Point& cont_pt,
                        std::string_view target_name,
                        std::optional<Rect> initial_exit_box = std::nullopt,
                        double timeout_s = 3.5,
                        int max_exit_clicks = 4) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) return false;
    const double start_at = ctx.clock->now_s();
    const double base_timeout = std::max(0.0, timeout_s);
    double deadline = start_at + base_timeout;
    const double hard_deadline = start_at + std::max(base_timeout, std::min(10.0, base_timeout * 3.0));

    const int kMaxExitClicks = std::max(1, max_exit_clicks);
    constexpr int kMaxConsecutiveSameClicks = 3;
    constexpr int kMaxEmptyPillRetries = 3;
    constexpr int kExitConfirmFrames = 4;

    int absent_frames = 0;
    int exit_clicks = initial_exit_box.has_value() ? 1 : 0;
    int same_click_streak = initial_exit_box.has_value() ? 1 : 0;
    int last_click_kind = initial_exit_box.has_value() ? 1 : 0; // 1=exit, 2=cancel
    Rect last_click_box = initial_exit_box.value_or(Rect{});
    double last_click_t = initial_exit_box.has_value() ? start_at : -1e9;
    int empty_pill_retries = 0;
    int broadcast_clicks = 0;
    const DialogueDetector fallback_dlg_det;

    while (!ctx.should_stop()) {
        const double now = ctx.clock->now_s();
        if (now >= deadline || now >= hard_deadline) return false;

        auto cap = ctx.frames->capture();
        if (!cap.ok()) return false;
        const ImageView fv = cap.value.view();

        const bool has_bubble = DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper);
        bool has_broadcast = false;
        bool broadcast_ocr = false;
        if (!has_bubble && DialogueDetector::has_dark_broadcast_box(fv, *ctx.mapper)) {
            broadcast_ocr = has_broadcast_ocr_keyword(ctx, fv);
            const bool idle_hud = (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper));
            if (broadcast_ocr || (!idle_hud && broadcast_clicks < 3)) {
                has_broadcast = true;
            }
        }
        if (ctx.should_stop()) return false;

        if (has_broadcast && !has_bubble) {
            absent_frames = 0;
            if (!broadcast_ocr) {
                ++broadcast_clicks;
            }
            (void)ctx.touch->click(cont_pt.x, cont_pt.y);
            ctx.clock->sleep_s(0.42);
            continue;
        }

        const auto pills = has_bubble ? DialogueDetector::find_choice_pills(fv, *ctx.mapper) : std::vector<Rect>{};
        const DialogueDetector& dlg_det = ctx.dialogue ? *ctx.dialogue : fallback_dlg_det;
        const bool waiting_dots = has_bubble && pills.empty() && dlg_det.has_waiting_dots(fv, *ctx.mapper);
        if (has_bubble && waiting_dots && pills.empty()) {
            absent_frames = 0;
            empty_pill_retries = 0;
            ctx.clock->sleep_s(0.25);
            continue;
        }
        const auto dhit = (has_bubble && ctx.dialogue) ? ctx.dialogue->detect(fv, *ctx.mapper) : std::nullopt;
        const auto choice_ocr = (has_bubble || dhit.has_value())
                                    ? collect_dialogue_choices(ctx, fv, choice_roi, pills, target_name)
                                    : std::vector<OcrHit>{};
        if (ctx.should_stop()) return false;

        const bool in_dialogue = has_bubble || dhit.has_value() || !pills.empty() || !choice_ocr.empty();
        if (in_dialogue) {
            absent_frames = 0;
            if (!pills.empty() && choice_ocr.empty()) {
                if (++empty_pill_retries > kMaxEmptyPillRetries) return false;
                ctx.clock->sleep_s(0.22);
                continue;
            }
            empty_pill_retries = 0;

            std::optional<OcrHit> exit_opt;
            for (const auto& h : choice_ocr) {
                if (classify_npc_choice(h.text, target_name) == ChatPillKind::Exit) {
                    exit_opt = h;
                    break;
                }
            }
            const double click_now = ctx.clock->now_s();
            if (exit_opt.has_value() && (click_now - last_click_t) >= 0.45) {
                const bool same = (last_click_kind == 1 && boxes_nearly_same(last_click_box, exit_opt->box));
                const int next_streak = same ? (same_click_streak + 1) : 1;
                if (exit_clicks >= kMaxExitClicks || next_streak > kMaxConsecutiveSameClicks) {
                    return false;
                }
                ++exit_clicks;
                last_click_kind = 1;
                last_click_box = exit_opt->box;
                same_click_streak = next_streak;
                last_click_t = click_now;
                detail::click_hit_or(ctx, exit_opt, exit_opt->box.center());
                ctx.clock->sleep_s(0.45);
                deadline = std::min(hard_deadline, std::max(deadline, ctx.clock->now_s() + 1.5));
                continue;
            }
            if (choice_ocr.empty() && pills.empty() && !waiting_dots && (has_bubble || dhit.has_value())) {
                if (kMaxExitClicks <= 1) {
                    return false;
                }
                (void)ctx.touch->click(cont_pt.x, cont_pt.y);
                ctx.clock->sleep_s(0.42);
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
                const double click_now = ctx.clock->now_s();
                if ((click_now - last_click_t) >= 0.45) {
                    const bool same = (last_click_kind == 2 && boxes_nearly_same(last_click_box, cancel->box));
                    const int next_streak = same ? (same_click_streak + 1) : 1;
                    if (exit_clicks >= kMaxExitClicks || next_streak > kMaxConsecutiveSameClicks) {
                        return false;
                    }
                    ++exit_clicks;
                    last_click_kind = 2;
                    last_click_box = cancel->box;
                    same_click_streak = next_streak;
                    last_click_t = click_now;
                    detail::click_hit_or(ctx, cancel, cancel->box.center());
                    ctx.clock->sleep_s(0.45);
                    deadline = std::min(hard_deadline, std::max(deadline, ctx.clock->now_s() + 1.5));
                } else {
                    ctx.clock->sleep_s(0.22);
                }
                continue;
            }
        }

        if (ctx.hud_probe && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper)) {
            return true;
        }
        if (++absent_frames >= kExitConfirmFrames) {
            return true;
        }
        ctx.clock->sleep_s(0.22);
    }
    return false;
}

bool parse_int_from_json_value(const JsonValue* v, int& out) {
    if (v == nullptr) return false;
    if (v->is_number()) {
        out = v->as_int(out);
        return true;
    }
    if (v->is_string()) {
        const std::string trimmed = trim_ascii_ws(v->as_string());
        if (trimmed.empty()) return false;
        int parsed = 0;
        const auto [ptr, ec] = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), parsed);
        if (ec == std::errc{} && ptr == trimmed.data() + trimmed.size()) {
            out = parsed;
            return true;
        }
    }
    return false;
}

} // namespace

// ---- PetitRedeemCodes ----

namespace detail {

// 仅基于可识别文本归类兑换码内联红字结果；无法识别时保持 Unknown 归入可重试队列，绝不强判 TerminalFailed。
RedeemStatus classify_redeem_inline_error_status(std::string_view err_text) {
    return ClaimVision::classify_redeem_result(err_text);
}

} // namespace detail

RedeemCodesConfig RedeemCodesConfig::from_json(std::string_view json_text) {
    RedeemCodesConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;
    if (const auto* v = obj.find("use_builtin"); v && v->is_bool()) {
        cfg.use_builtin = v->as_bool();
    }
    if (const auto* v = obj.find("custom_codes"); v && v->is_string()) {
        cfg.custom_codes = v->as_string();
    }
    if (const auto* v = obj.find("online_codes"); v && v->is_string()) {
        cfg.online_codes = v->as_string();
    }
    if (const auto* v = obj.find("skip_codes"); v && v->is_string()) {
        cfg.skip_codes = v->as_string();
    }
    return cfg;
}

std::string hash_account_uid_for_storage(std::string_view raw_text) {
    std::string best_digits;
    std::string cur;
    for (char c : raw_text) {
        if (c >= '0' && c <= '9') {
            cur.push_back(c);
        } else {
            if (cur.size() >= 6 && cur.size() <= 18 && cur.size() > best_digits.size()) {
                best_digits = cur;
            }
            cur.clear();
        }
    }
    if (cur.size() >= 6 && cur.size() <= 18 && cur.size() > best_digits.size()) {
        best_digits = cur;
    }
    if (best_digits.empty()) return {};
    const std::string digest = sha256_hex_lower("petit-uid-v1:" + best_digits);
    best_digits.assign(best_digits.size(), '0');
    if (digest.size() < 16) return {};
    return "acct_" + digest.substr(0, 16);
}

std::string mask_redeem_code_for_log(std::string_view code) {
    while (!code.empty() && std::isspace(static_cast<unsigned char>(code.front()))) code.remove_prefix(1);
    while (!code.empty() && std::isspace(static_cast<unsigned char>(code.back()))) code.remove_suffix(1);
    if (code.empty()) return {};
    if (code.size() <= 4) return "***";
    std::string out;
    out.reserve(7);
    out.append(code.substr(0, 2));
    out.append("***");
    out.append(code.substr(code.size() - 2));
    return out;
}

namespace {

std::string normalize_redeem_key_upper(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
    std::string key(sv);
    for (char& c : key) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return key;
}

// 从右下角 HUD 水印提取 UID 并立即单向哈希；绝不在内存中保留或向日志输出原始数字 UID。
std::optional<std::string> detect_hashed_account_key(TaskContext& ctx, const ImageView& fv) {
    if (!ctx.ocr || !ctx.mapper || fv.empty()) return std::nullopt;
    const Rect uid_roi = detail::map_720(*ctx.mapper, 1020, 680, 260, 40);
    for (const auto& h : detail::ocr_roi(ctx, fv, uid_roi)) {
        const std::string hashed = hash_account_uid_for_storage(h.text);
        if (!hashed.empty()) return hashed;
    }
    return std::nullopt;
}

bool is_already_redeemed_detail(std::string_view text) {
    static constexpr std::array<std::string_view, 7> kAlreadyKws = {
        "兑换成功", "已被使用", "已使用", "已兑换", "已领取", "重复兑换", "重复",
    };
    for (std::string_view kw : kAlreadyKws) {
        if (text.find(kw) != std::string_view::npos) return true;
    }
    return false;
}

} // namespace

std::vector<std::string> load_builtin_redeem_codes(const ResourceResolver* resolver) {
    std::vector<std::string> out;
    if (!resolver) return out;
    const auto path = resolver->resolve_data("redeem_codes.json");
    if (!path.has_value()) return out;

    std::ifstream ifs(*path, std::ios::binary);
    if (!ifs.is_open()) return out;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    auto parsed = parse_json(oss.str());
    if (!parsed.ok()) return out;

    const JsonValue* arr = nullptr;
    if (parsed.value.is_array()) {
        arr = &parsed.value;
    } else if (parsed.value.is_object()) {
        arr = parsed.value.find("codes");
    }
    if (!arr || !arr->is_array()) return out;
    for (const auto& item : arr->as_array()) {
        if (item.is_string() && !item.as_string().empty()) {
            out.push_back(item.as_string());
        } else if (item.is_object()) {
            if (const auto* cv = item.find("code"); cv && cv->is_string() && !cv->as_string().empty()) {
                out.push_back(cv->as_string());
            }
        }
    }
    return out;
}

std::vector<std::string> merge_redeem_codes(const RedeemCodesConfig& cfg, const ResourceResolver* resolver) {
    std::set<std::string> skip_set;
    for (const auto& s : split_keyword_list(cfg.skip_codes)) {
        const std::string key = normalize_redeem_key_upper(s);
        if (!key.empty()) skip_set.insert(key);
    }
    std::vector<std::string> merged;
    std::set<std::string> seen;
    auto push_code = [&](std::string code) {
        // 清理首尾空白并按大写去重，保留原始大小写提交给服务端，跳过当前账号已终态码。
        while (!code.empty() && std::isspace(static_cast<unsigned char>(code.front()))) code.erase(code.begin());
        while (!code.empty() && std::isspace(static_cast<unsigned char>(code.back()))) code.pop_back();
        if (code.empty()) return;
        const std::string key = normalize_redeem_key_upper(code);
        if (key.empty() || skip_set.count(key) > 0) return;
        if (seen.insert(key).second) {
            merged.push_back(std::move(code));
        }
    };
    if (cfg.use_builtin) {
        auto online_list = split_keyword_list(cfg.online_codes);
        if (!online_list.empty()) {
            for (auto& c : online_list) push_code(std::move(c));
        } else {
            for (auto& c : load_builtin_redeem_codes(resolver)) push_code(std::move(c));
        }
    }
    for (auto& c : split_keyword_list(cfg.custom_codes)) push_code(std::move(c));
    return merged;
}

RedeemCodesResult run_redeem_codes(TaskContext& ctx, const RedeemCodesConfig& cfg) {
    RedeemCodesResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }
    if (!ctx.text_input) {
        res.ok = false;
        res.message = "未挂载文本输入接口 (IInputTextProvider)";
        return res;
    }

    const auto online_list = split_keyword_list(cfg.online_codes);
    const bool using_online = cfg.use_builtin && !online_list.empty();
    const std::size_t catalog_cnt =
        cfg.use_builtin ? (using_online ? online_list.size() : load_builtin_redeem_codes(ctx.resolver).size()) : 0;
    const std::size_t custom_cnt = split_keyword_list(cfg.custom_codes).size();

    RedeemCodesConfig all_cfg = cfg;
    all_cfg.skip_codes.clear();
    const auto all_candidates = merge_redeem_codes(all_cfg, ctx.resolver);
    const auto codes = merge_redeem_codes(cfg, ctx.resolver);
    const int skipped_cnt = std::max(0, static_cast<int>(all_candidates.size()) - static_cast<int>(codes.size()));
    res.skipped_already_done = skipped_cnt;

    if (codes.empty()) {
        res.ok = true;
        if (skipped_cnt > 0) {
            res.message = "共 " + std::to_string(skipped_cnt) + " 个兑换码均已记录兑换过，无需重复兑换";
        } else {
            res.message = "无待兑换码（请开启内置码或填写自定义兑换码）";
        }
        return res;
    }
    const int total_codes = static_cast<int>(codes.size());
    const std::string source_label = using_online ? "在线同步 " : "内置 ";
    const std::string skip_note = skipped_cnt > 0 ? ("，已跳过 " + std::to_string(skipped_cnt) + " 个已记录码") : "";
    detail::emit_info(ctx, "开始批量兑换礼包码：待兑换共 " + std::to_string(total_codes) +
                               " 个（" + source_label + std::to_string(catalog_cnt) +
                               " 个，自定义 " + std::to_string(custom_cnt) + " 个，已去重" + skip_note + "）");

    const double s = std::max(0.25, ctx.mapper->scale());
    const Rect modal_title_roi = detail::map_720(*ctx.mapper, 440, 140, 400, 105);       // 手机标题 y=162..185，PC y=200..230
    const Rect settings_hdr_roi = detail::map_720(*ctx.mapper, 40, 15, 220, 85);         // 「设置」+「控制/账号」
    const Rect settings_left_rail_roi = detail::map_720(*ctx.mapper, 20, 95, 100, 420);  // 手机左侧竖排胶囊导航栏
    const Rect settings_top_pill_roi = detail::map_720(*ctx.mapper, 485, 10, 315, 75);   // PC 顶部横排胶囊导航栏
    const Rect go_roi = detail::map_720(*ctx.mapper, 900, 165, 300, 145);                // 手机第 2 行「前往兑换」(941,226,227,53)
    const Rect submit_roi = detail::map_720(*ctx.mapper, 490, 405, 300, 95);             // 「兑换」/「兑换(3s)」
    const Rect result_dlg_roi = detail::map_720(*ctx.mapper, 340, 140, 600, 380);        // 位于底部 Unity 输入条 (y=616) 之上
    const Rect result_txt_roi = detail::map_720(*ctx.mapper, 380, 210, 520, 200);
    const Rect confirm_roi = detail::map_720(*ctx.mapper, 490, 405, 300, 105);
    const Rect inline_err_roi = detail::map_720(*ctx.mapper, 420, 225, 440, 68);         // 珊瑚红内联气泡 (543,239,194,48)

    auto is_modal_open = [&](const ImageView& fv) {
        return detail::find_ocr_roi(ctx, fv, modal_title_roi, {"请输入兑换码", "输入兑换码"}).has_value();
    };
    auto is_in_settings = [&](const ImageView& fv) {
        return detail::find_ocr_roi(ctx, fv, settings_hdr_roi, {"设置", "账号", "控制", "画面", "声音", "语言"}).has_value();
    };
    auto is_in_account = [&](const ImageView& fv) {
        return detail::find_ocr_roi(ctx, fv, settings_hdr_roi, {"账号"}).has_value() ||
               detail::find_ocr_roi(ctx, fv, go_roi, {"前往兑换"}).has_value();
    };

    bool opened_from_phone = false;
    bool opened_from_settings = false;
    NetworkReconnectGuard net_guard{};
    bool network_fatal_triggered = false;
    auto check_redeem_net = [&](const ImageView& fv, bool require_visual_hint) -> int {
        const auto nr = require_visual_hint
                            ? net_guard.check_throttled(ctx, fv, nullptr, 2.0, true, 8.0)
                            : net_guard.check_and_recover(ctx, fv, nullptr, false);
        if (nr.outcome == NetworkRecoveryOutcome::Ok) return 0;
        if (nr.recovered()) return 1;
        res.ok = false;
        res.error_code = nr.error_code;
        if (nr.is_fatal()) {
            network_fatal_triggered = true;
            res.interrupt_reason = "network_fatal";
        }
        res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
        return -1;
    };

    // 导航至兑换码弹窗：手机 -> 设置 -> 账号 -> 前往兑换。
    auto cap = ctx.frames->capture();
    if (!cap.ok()) { res.ok = false; res.message = "截屏失败: " + cap.error; return res; }
    if (check_redeem_net(cap.value.view(), /*require_visual_hint=*/true) < 0) {
        return res;
    }
    std::optional<std::string> detected_account = detect_hashed_account_key(ctx, cap.value.view());
    if (detected_account.has_value()) {
        res.account_hash = *detected_account;
        detail::emit_redeem_account_metric(ctx, res.account_hash);
    }

    if (!is_modal_open(cap.value.view())) {
        if (!is_in_settings(cap.value.view())) {
            detail::emit_info(ctx, "正在打开手机菜单并进入「设置」……");
            if (!detail::open_phone_menu(ctx)) {
                res.ok = false;
                res.message = ctx.should_stop() ? "已手动停止（打开手机菜单中断）" : "无法打开手机菜单进入设置";
                return res;
            }
            opened_from_phone = true;

            // #367 手机面板空白加载期保护：等待设置齿轮模板或完整手机内容渲染（最长 5.0s），
            // 期间若手机意外收起回主世界则重开一次；超时仍为空白帧时严禁盲点兜底坐标。
            std::optional<Point> gear_pt;
            const bool has_gear_tpl = (ctx.vision != nullptr && ctx.vision->claim.has_phone_settings_template());
            const double load_deadline = ctx.clock->now_s() + 5.0;
            while (!ctx.should_stop() && ctx.clock->now_s() < load_deadline) {
                auto pc = ctx.frames->capture();
                if (!pc.ok()) {
                    res.ok = false;
                    res.message = "截屏失败: " + pc.error;
                    return res;
                }
                const ImageView pfv = pc.value.view();
                if (has_gear_tpl) {
                    if (auto found = ctx.vision->claim.find_phone_settings(pfv, *ctx.mapper, 0.74); found) {
                        gear_pt = *found;
                        break;
                    }
                } else if (detail::is_phone_menu_open(ctx, pfv)) {
                    break;
                }
                if (detail::is_main_world_hud(ctx, pfv)) {
                    if (!detail::open_phone_menu(ctx)) break;
                }
                ctx.clock->sleep_s(0.25);
            }
            if (ctx.should_stop()) {
                res.ok = false;
                res.message = "已手动停止（等待手机界面加载中断）";
                return res;
            }
            Point set_pt = detail::map_pt_720(*ctx.mapper, 200, 653);
            if (gear_pt.has_value()) {
                set_pt = *gear_pt;
            } else {
                auto check_pc = ctx.frames->capture();
                if (!check_pc.ok() || !detail::is_phone_menu_open(ctx, check_pc.value.view())) {
                    detail::emit_warn(ctx, "手机界面未渲染出内容（空白加载帧），已安全返回。");
                    res.ok = false;
                    res.message = "手机界面未渲染出内容（空白加载帧），已安全返回。";
                    return res;
                }
            }
            (void)ctx.touch->click(set_pt.x, set_pt.y);
            for (int poll = 0; poll < 5; ++poll) {
                if (ctx.should_stop()) { res.ok = false; res.message = "已手动停止（进入设置中断）"; return res; }
                ctx.clock->sleep_s(0.30);
                auto sc_wait = ctx.frames->capture();
                if (sc_wait.ok() && is_in_settings(sc_wait.value.view())) break;
            }
        }
        opened_from_settings = true;
        auto sc = ctx.frames->capture();
        if (!sc.ok()) { res.ok = false; res.message = "截屏失败: " + sc.error; return res; }
        if (!is_in_account(sc.value.view())) {
            detail::emit_info(ctx, "已进入设置，正在切换到「账号」页……");
            Point acct_pt = detail::map_pt_720(*ctx.mapper, 70, 436);
            bool matched_tpl = false;
            if (ctx.vision) {
                if (auto found = ctx.vision->claim.find_settings_account(sc.value.view(), settings_left_rail_roi, s, 0.72); found) {
                    acct_pt = *found;
                    matched_tpl = true;
                } else if (auto found_pc = ctx.vision->claim.find_settings_account(sc.value.view(), settings_top_pill_roi, s, 0.72); found_pc) {
                    acct_pt = *found_pc;
                    matched_tpl = true;
                }
            }
            (void)ctx.touch->click(acct_pt.x, acct_pt.y);
            bool acct_ok = false;
            for (int poll = 0; poll < 4; ++poll) {
                if (ctx.should_stop()) { res.ok = false; res.message = "已手动停止（切换账号页中断）"; return res; }
                ctx.clock->sleep_s(0.30);
                auto ac = ctx.frames->capture();
                if (ac.ok() && is_in_account(ac.value.view())) {
                    acct_ok = true;
                    break;
                }
            }
            if (!acct_ok && !matched_tpl) {
                // 兼容 PC 顶部横排设置栏回退。
                const Point pc_acct = detail::map_pt_720(*ctx.mapper, 751, 44);
                (void)ctx.touch->click(pc_acct.x, pc_acct.y);
                ctx.clock->sleep_s(0.6);
            }
        }

        auto gc = ctx.frames->capture();
        if (!gc.ok()) { res.ok = false; res.message = "截屏失败: " + gc.error; return res; }
        if (!detected_account.has_value()) {
            detected_account = detect_hashed_account_key(ctx, gc.value.view());
            if (detected_account.has_value()) {
                res.account_hash = *detected_account;
                detail::emit_redeem_account_metric(ctx, res.account_hash);
            }
        }
        detail::emit_info(ctx, "正在点击「前往兑换」打开输入弹窗……");
        auto go = detail::find_ocr_roi(ctx, gc.value.view(), go_roi, {"前往兑换"});
        detail::click_hit_or(ctx, go, detail::map_pt_720(*ctx.mapper, 1054, 253));

        bool modal_ok = false;
        for (int poll = 0; poll < 5; ++poll) {
            if (ctx.should_stop()) { res.ok = false; res.message = "已手动停止（打开兑换弹窗中断）"; return res; }
            ctx.clock->sleep_s(0.30);
            cap = ctx.frames->capture();
            if (cap.ok() && is_modal_open(cap.value.view())) {
                modal_ok = true;
                break;
            }
        }
        if (!modal_ok) {
            res.ok = false;
            res.message = "未能打开兑换码输入弹窗";
            return res;
        }
        detail::emit_info(ctx, "已打开兑换码输入弹窗，开始逐个兑换");
    }

    const Point clear_pt = detail::map_pt_720(*ctx.mapper, 750, 313);
    const Point input_pt = detail::map_pt_720(*ctx.mapper, 580, 313);
    const Point confirm_fb = detail::map_pt_720(*ctx.mapper, 640, 458);

    // 兑换成功点击结果确认后，部分版本会关闭兑换码弹窗退回「用户设置/账号」页；
    // 每轮提交前确保弹窗处于打开状态，若已退回账号页则自动重新点击「前往兑换」。
    auto ensure_modal_open_for_next = [&](bool& reopened_out) -> bool {
        reopened_out = false;
        auto mc = ctx.frames->capture();
        if (!mc.ok() || mc.value.empty()) {
            return false;
        }
        const ImageView mfv = mc.value.view();
        if (check_redeem_net(mfv, /*require_visual_hint=*/true) < 0) {
            return false;
        }
        if (is_modal_open(mfv)) {
            return true;
        }
        // 若仍在设置页但不在账号页，先切回账号页。
        Image cur_img = std::move(mc.value);
        if (!is_in_account(cur_img.view()) && is_in_settings(cur_img.view())) {
            Point acct_pt = detail::map_pt_720(*ctx.mapper, 70, 436);
            if (ctx.vision) {
                if (auto found = ctx.vision->claim.find_settings_account(cur_img.view(), settings_left_rail_roi, s, 0.72); found) {
                    acct_pt = *found;
                } else if (auto found_pc = ctx.vision->claim.find_settings_account(cur_img.view(), settings_top_pill_roi, s, 0.72); found_pc) {
                    acct_pt = *found_pc;
                }
            }
            (void)ctx.touch->click(acct_pt.x, acct_pt.y);
            for (int poll = 0; poll < 4 && !ctx.should_stop(); ++poll) {
                ctx.clock->sleep_s(0.30);
                auto ac = ctx.frames->capture();
                if (!ac.ok() || ac.value.empty()) return false;
                cur_img = std::move(ac.value);
                if (is_modal_open(cur_img.view())) {
                    reopened_out = true;
                    return true;
                }
                if (is_in_account(cur_img.view())) break;
            }
        }
        if (ctx.should_stop()) return false;
        if (!is_in_account(cur_img.view())) {
            return false;
        }
        detail::emit_info(ctx, "兑换弹窗已关闭，正在重新点击「前往兑换」打开输入弹窗……");
        auto go_btn = detail::find_ocr_roi(ctx, cur_img.view(), go_roi, {"前往兑换"});
        detail::click_hit_or(ctx, go_btn, detail::map_pt_720(*ctx.mapper, 1054, 253));
        for (int poll = 0; poll < 5 && !ctx.should_stop(); ++poll) {
            ctx.clock->sleep_s(0.30);
            auto rc = ctx.frames->capture();
            if (!rc.ok() || rc.value.empty()) return false;
            if (is_modal_open(rc.value.view())) {
                reopened_out = true;
                return true;
            }
        }
        return false;
    };

    bool stopped_by_user = false;
    bool capture_failed_in_loop = false;
    double last_submit_at = -1e9;
    constexpr double kRedeemSubmitCooldownS = 5.2;

    for (std::size_t idx = 0; idx < codes.size(); ++idx) {
        if (ctx.should_stop()) { stopped_by_user = true; break; }
        const std::string& code = codes[idx];
        const std::string masked_code = mask_redeem_code_for_log(code);
        const std::string tag = "[" + std::to_string(idx + 1) + "/" + std::to_string(total_codes) + "] ";

        bool modal_reopened = false;
        if (idx > 0) {
            if (!ensure_modal_open_for_next(modal_reopened)) {
                if (network_fatal_triggered || !res.ok) break;
                if (ctx.should_stop()) { stopped_by_user = true; break; }
                ++res.total_attempted;
                ++res.retryable_errors;
                res.retryable_codes.push_back(code);
                const int rem = std::max(0, total_codes - res.total_attempted);
                detail::emit_warn(ctx, tag + masked_code + " → 兑换弹窗已关闭且未能重新打开（已跳过提交，待重试）｜成功 " +
                                           std::to_string(res.succeeded) +
                                           " / 已兑换或失效 " + std::to_string(res.already_or_invalid) +
                                           " / 失败待重试 " + std::to_string(res.retryable_errors) +
                                           " / 待兑换 " + std::to_string(rem));
                continue;
            }
            if (!modal_reopened) {
                (void)ctx.touch->click(clear_pt.x, clear_pt.y);
                ctx.clock->sleep_s(0.25);
                // 等待上一条的内联红字气泡消退，避免误判当前码。
                for (int w = 0; w < 3 && !ctx.should_stop(); ++w) {
                    auto cc = ctx.frames->capture();
                    if (!cc.ok() || !ClaimVision::has_redeem_inline_error_red(cc.value.view(), inline_err_roi, s)) {
                        break;
                    }
                    ctx.clock->sleep_s(0.25);
                }
                if (ctx.should_stop()) { stopped_by_user = true; break; }
            }
        }
        (void)ctx.touch->click(input_pt.x, input_pt.y);
        ctx.clock->sleep_s(0.40);
        if (ctx.should_stop()) { stopped_by_user = true; break; }
        if (!ctx.text_input->input_text(code)) {
            ++res.total_attempted;
            ++res.retryable_errors;
            res.retryable_codes.push_back(code);
            const int rem = std::max(0, total_codes - res.total_attempted);
            detail::emit_warn(ctx, tag + masked_code + " → 输入失败（待重试）｜成功 " + std::to_string(res.succeeded) +
                                       " / 已兑换或失效 " + std::to_string(res.already_or_invalid) +
                                       " / 失败待重试 " + std::to_string(res.retryable_errors) +
                                       " / 待兑换 " + std::to_string(rem));
            continue;
        }
        ctx.clock->sleep_s(0.30);
        (void)dismiss_unity_keyboard_bar(ctx);
        if (ctx.should_stop()) { stopped_by_user = true; break; }

        // 等待兑换码弹窗仍在场、跨条 5s 冷却期届满且提交按钮无倒计时数字（最长 10.5s）。
        std::optional<OcrHit> submit_hit;
        bool submit_capture_failed = false;
        bool modal_seen_while_waiting = false;
        bool logged_cd = false;
        bool tried_blank_dismiss = false;
        int submit_absent_polls = 0;
        const double wait_start = ctx.clock->now_s();
        const double wait_deadline = wait_start + 10.5;
        while (ctx.clock->now_s() <= wait_deadline && !ctx.should_stop()) {
            auto sc = ctx.frames->capture();
            if (!sc.ok() || sc.value.empty()) {
                submit_capture_failed = true;
                break;
            }
            const ImageView sfv = sc.value.view();
            if (check_redeem_net(sfv, /*require_visual_hint=*/true) < 0) {
                break;
            }
            if (is_modal_open(sfv)) {
                modal_seen_while_waiting = true;
                const double now_poll = ctx.clock->now_s();
                const bool in_submit_cooldown =
                    (last_submit_at > -1e8) && ((now_poll - last_submit_at) < kRedeemSubmitCooldownS);
                bool any_submit_text = false;
                for (const auto& h : detail::ocr_roi(ctx, sfv, submit_roi)) {
                    if (h.text.find("兑换") != std::string::npos) {
                        any_submit_text = true;
                    }
                    if (!h.box.empty() && is_submit_ready_text(h.text)) {
                        if (!in_submit_cooldown) {
                            submit_hit = h;
                            break;
                        }
                        if (!logged_cd) {
                            logged_cd = true;
                            const double rem_cd = std::max(0.1, kRedeemSubmitCooldownS - (now_poll - last_submit_at));
                            detail::emit_info(ctx, tag + masked_code + " 等待 5s 兑换冷却（剩余约 " +
                                                       std::to_string(static_cast<int>(std::ceil(rem_cd))) + "s）");
                        }
                    } else if (!logged_cd && h.text.find("兑换") != std::string::npos) {
                        logged_cd = true;
                        detail::emit_info(ctx, tag + masked_code + " 等待冷却：" + h.text);
                    }
                }
                if (submit_hit.has_value()) break;
                if (!any_submit_text) {
                    // submit_roi 不可见（非倒计时冷却）：优先用深色输入条/右侧纵带「确定/完成」收起软键盘，
                    // 仍被遮挡时最多点击 1 次弹窗上方安全空白处重试（绝不误点返回退出设置弹窗）。
                    ++submit_absent_polls;
                    if (dismiss_unity_keyboard_bar_on_frame(ctx, sfv, /*allow_wide_right_scan=*/true)) {
                        continue;
                    }
                    if (!tried_blank_dismiss && submit_absent_polls >= 2 && (ctx.clock->now_s() - wait_start) >= 0.70) {
                        tried_blank_dismiss = true;
                        const Point safe_blank = detail::map_pt_720(*ctx.mapper, 640, 115);
                        detail::emit_info(ctx, tag + masked_code + " 提交按钮疑似被软键盘遮挡，点击弹窗上方安全空白处收起软键盘");
                        (void)ctx.touch->click(safe_blank.x, safe_blank.y);
                        ctx.clock->sleep_s(0.35);
                        continue;
                    }
                } else {
                    submit_absent_polls = 0;
                }
            }
            ctx.clock->sleep_s(0.35);
        }
        if (network_fatal_triggered || !res.ok) break;
        if (ctx.should_stop()) { stopped_by_user = true; break; }
        // 等待超时、截屏失败、弹窗丢失或按钮定位框为空时安全跳过，严禁盲点固定坐标。
        if (submit_capture_failed || !submit_hit.has_value() || submit_hit->box.empty()) {
            ++res.total_attempted;
            ++res.retryable_errors;
            res.retryable_codes.push_back(code);
            const int rem = std::max(0, total_codes - res.total_attempted);
            const std::string skip_reason =
                submit_capture_failed
                    ? "等待提交截屏失败（已跳过提交，待重试）"
                    : (!modal_seen_while_waiting
                           ? "兑换弹窗未就绪或已关闭（已跳过提交，待重试）"
                           : "提交按钮冷却未结束或未识别（已跳过提交，待重试）");
            detail::emit_warn(ctx, tag + masked_code + " → " + skip_reason + "｜成功 " + std::to_string(res.succeeded) +
                                       " / 已兑换或失效 " + std::to_string(res.already_or_invalid) +
                                       " / 失败待重试 " + std::to_string(res.retryable_errors) +
                                       " / 待兑换 " + std::to_string(rem));
            if (submit_capture_failed) {
                capture_failed_in_loop = true;
                break;
            }
            continue;
        }
        const Point submit_pt = submit_hit->box.center();
        if (!ctx.touch->click(submit_pt.x, submit_pt.y)) {
            ++res.total_attempted;
            ++res.retryable_errors;
            res.retryable_codes.push_back(code);
            const int rem = std::max(0, total_codes - res.total_attempted);
            detail::emit_warn(ctx, tag + masked_code + " → 提交按钮点击失败（待重试）｜成功 " + std::to_string(res.succeeded) +
                                       " / 已兑换或失效 " + std::to_string(res.already_or_invalid) +
                                       " / 失败待重试 " + std::to_string(res.retryable_errors) +
                                       " / 待兑换 " + std::to_string(rem));
            continue;
        }
        last_submit_at = ctx.clock->now_s();

        // 轮询结果（最长 4.5s）：① 弹窗提示；② 内联红字提示。
        RedeemStatus status = RedeemStatus::Unknown;
        std::string detail_text;
        bool result_capture_failed = false;
        bool saw_unclassified_inline_red = false;
        const double res_deadline = ctx.clock->now_s() + 4.5;
        while (ctx.clock->now_s() <= res_deadline && !ctx.should_stop()) {
            ctx.clock->sleep_s(0.35);
            auto rc = ctx.frames->capture();
            if (!rc.ok() || rc.value.empty()) {
                result_capture_failed = true;
                break;
            }
            const ImageView fv = rc.value.view();
            if (check_redeem_net(fv, /*require_visual_hint=*/true) < 0) {
                break;
            }

            const auto dlg_hits = detail::ocr_roi(ctx, fv, result_dlg_roi);
            if (detail::find_ocr_any(dlg_hits, {"兑换提示", "确认", "确定", "兑换成功"}).has_value()) {
                // 提交兑换码后的首次结果轮询可能落入 2.0s 节流窗内；点击确认前必须非节流复核顶号/断线弹窗。
                if (const int net_rc = check_redeem_net(fv, /*require_visual_hint=*/false); net_rc != 0) {
                    break;
                }
                std::string combined;
                for (const auto& h : detail::ocr_roi(ctx, fv, result_txt_roi)) {
                    combined += h.text;
                    combined.push_back(' ');
                }
                detail_text = combined;
                status = ClaimVision::classify_redeem_result(combined);
                const auto ok_btn = detail::find_ocr_roi(ctx, fv, confirm_roi, {"确认", "确定"});
                detail::click_hit_or(ctx, ok_btn, confirm_fb);
                ctx.clock->sleep_s(0.35);
                break;
            }
            if (ClaimVision::has_redeem_inline_error_red(fv, inline_err_roi, s)) {
                std::string err_txt;
                for (const auto& h : detail::ocr_roi(ctx, fv, inline_err_roi)) {
                    err_txt += h.text;
                }
                detail_text = err_txt;
                status = detail::classify_redeem_inline_error_status(err_txt);
                saw_unclassified_inline_red = (status == RedeemStatus::Unknown);
                break;
            }
        }
        if (network_fatal_triggered || !res.ok) break;
        if (ctx.should_stop() && status == RedeemStatus::Unknown) {
            stopped_by_user = true;
            break;
        }

        ++res.total_attempted;
        const int rem = std::max(0, total_codes - res.total_attempted);
        auto tally = [&]() {
            return "｜成功 " + std::to_string(res.succeeded) +
                   " / 已兑换或失效 " + std::to_string(res.already_or_invalid) +
                   " / 失败待重试 " + std::to_string(res.retryable_errors) +
                   " / 待兑换 " + std::to_string(rem);
        };
        if (status == RedeemStatus::Success) {
            ++res.succeeded;
            res.succeeded_codes.push_back(code);
            detail::emit_redeem_outcome_metric(ctx, res.account_hash, code, "redeemed");
            detail::emit_ok(ctx, tag + masked_code + " → 兑换成功" + tally());
        } else if (status == RedeemStatus::TerminalFailed) {
            ++res.already_or_invalid;
            res.terminal_codes.push_back(code);
            detail::emit_redeem_outcome_metric(
                ctx,
                res.account_hash,
                code,
                is_already_redeemed_detail(detail_text) ? "redeemed" : "invalid");
            detail::emit_warn(ctx, tag + masked_code + " → " + (detail_text.empty() ? "已兑换或失效" : detail_text) + tally());
        } else {
            ++res.retryable_errors;
            res.retryable_codes.push_back(code);
            const std::string unk_note =
                result_capture_failed
                    ? "（结果轮询截屏失败）"
                    : (saw_unclassified_inline_red
                           ? (detail_text.empty() ? "（检测到红字提示但未能识别，归入待重试）"
                                                  : ("（红字未分类：" + detail_text + "，归入待重试）"))
                           : (detail_text.empty() ? "（未识别到结果提示）" : ("（" + detail_text + "）")));
            detail::emit_warn(ctx, tag + masked_code + " → 失败/待重试" + unk_note + tally());
            if (result_capture_failed) {
                capture_failed_in_loop = true;
                break;
            }
        }
    }

    // 清理关闭兑换码弹窗（手机 (900, 177)，未关闭时兼容 PC (859, 212)）。
    if (!stopped_by_user && !capture_failed_in_loop) {
        if (auto ec = ctx.frames->capture(); ec.ok() && is_modal_open(ec.value.view())) {
            const Point close_modal = detail::map_pt_720(*ctx.mapper, 900, 177);
            (void)ctx.touch->click(close_modal.x, close_modal.y);
            ctx.clock->sleep_s(0.45);
            if (auto ec2 = ctx.frames->capture(); ec2.ok() && is_modal_open(ec2.value.view())) {
                const Point close_modal_pc = detail::map_pt_720(*ctx.mapper, 859, 212);
                (void)ctx.touch->click(close_modal_pc.x, close_modal_pc.y);
                ctx.clock->sleep_s(0.45);
            }
        }
        if (opened_from_settings && !ctx.should_stop()) {
            (void)detail::close_subapp_and_phone_to_world(
                ctx,
                is_in_settings,
                /*close_phone_if_open=*/opened_from_phone,
                /*close_x_threshold=*/0.74);
        } else if (opened_from_phone && !ctx.should_stop()) {
            (void)detail::close_phone_menu(ctx);
        }
    }

    if (network_fatal_triggered) {
        return res;
    }
    const int remaining = std::max(0, total_codes - res.total_attempted);
    std::string head = "批量兑换完成";
    if (stopped_by_user || ctx.should_stop()) {
        res.ok = false;
        head = "批量兑换已停止";
    } else if (capture_failed_in_loop) {
        res.ok = false;
        head = "批量兑换因截屏失败中断";
    }
    res.message = head + "：总计 " + std::to_string(total_codes) +
                  "，已尝试 " + std::to_string(res.total_attempted) +
                  "，成功 " + std::to_string(res.succeeded) +
                  "，已兑换或失效 " + std::to_string(res.already_or_invalid) +
                  "，失败待重试 " + std::to_string(res.retryable_errors) +
                  "，剩余待兑换 " + std::to_string(remaining);
    // 汇总消息中的兑换码同样脱敏，避免日志/回调泄露明文礼包码。
    auto mask_code_list = [](const std::vector<std::string>& raw_list) {
        std::vector<std::string> masked;
        masked.reserve(raw_list.size());
        for (const auto& c : raw_list) {
            masked.push_back(mask_redeem_code_for_log(c));
        }
        return masked;
    };
    if (!res.succeeded_codes.empty()) {
        res.message += "｜成功码: " + detail::join_codes_preview(mask_code_list(res.succeeded_codes));
    }
    if (!res.retryable_codes.empty()) {
        res.message += "｜待重试: " + detail::join_codes_preview(mask_code_list(res.retryable_codes));
    }
    return res;
}

// ---- PetitNpcChat ----

NpcChatConfig NpcChatConfig::from_json(std::string_view json_text) {
    NpcChatConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;

    if (const auto* v = obj.find("target_preset"); v && v->is_string()) {
        cfg.target_preset = trim_ascii_ws(v->as_string());
    }
    std::string explicit_target;
    if (const auto* v = obj.find("target_name"); v && v->is_string()) {
        explicit_target = trim_ascii_ws(v->as_string());
    }
    cfg.target_name = !explicit_target.empty() ? explicit_target : cfg.target_preset;

    int parsed_rounds = cfg.rounds;
    if (parse_int_from_json_value(obj.find("rounds"), parsed_rounds)) {
        cfg.rounds = (parsed_rounds <= 0) ? 0 : std::min(parsed_rounds, 150);
    }
    if (const auto* v = obj.find("prefer_gold_choice"); v && v->is_bool()) {
        cfg.prefer_gold_choice = v->as_bool();
    }
    if (const auto* v = obj.find("nav_mode"); v && v->is_string()) {
        const std::string mode = trim_ascii_ws(v->as_string());
        if (!mode.empty()) cfg.nav_mode = mode;
    }
    if (const auto* v = obj.find("nav_timeout_s"); v && v->is_number()) {
        cfg.nav_timeout_s = std::clamp(v->as_double(65.0), 15.0, 600.0);
    }
    if (const auto* v = obj.find("round_timeout_s"); v && v->is_number()) {
        cfg.round_timeout_s = std::clamp(v->as_double(90.0), 15.0, 600.0);
    }
    if (const auto* v = obj.find("use_cached_map"); v && v->is_bool()) {
        cfg.use_cached_map = v->as_bool();
    }
    if (const auto* v = obj.find("island_id"); v && v->is_string()) {
        cfg.island_id = v->as_string();
    }
    if (const auto* v = obj.find("reacquire_wait_s"); v && v->is_number()) {
        cfg.reacquire_wait_s = std::clamp(v->as_double(2.5), 0.0, 15.0);
    }
    return cfg;
}

NpcChatResult run_npc_chat(TaskContext& ctx, const NpcChatConfig& cfg) {
    NpcChatResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }

    const std::string custom_trimmed = trim_ascii_ws(cfg.target_name);
    const std::string preset_trimmed = trim_ascii_ws(cfg.target_preset);
    const std::string effective_target = !custom_trimmed.empty() ? custom_trimmed : preset_trimmed;
    const bool effective_nearby_only = (cfg.nav_mode == "nearby_only") || effective_target.empty();
    const double reacquire_wait_s = std::clamp(cfg.reacquire_wait_s, 0.0, 15.0);

    // 严格隐私：目标名仅映射为进程内不透明 FNV-1a 键，绝不写入日志、METRIC 或 minimap_state.json。
    const std::uint64_t target_key =
        effective_target.empty() ? 0ULL : nav::hash_target_key_fnv1a(effective_target);
    detail::emit_info(ctx, "开始友邻聊天：目标=" +
                               std::string(effective_target.empty() ? "任意附近友邻" : "已指定目标") +
                               "，计划轮数=" + (cfg.rounds > 0 ? std::to_string(cfg.rounds) : std::string("无限（手动停止）")) +
                               "，寻路模式=" +
                               (effective_target.empty() && cfg.nav_mode == "auto"
                                    ? std::string("nearby_only(空目标自动降级)")
                                    : cfg.nav_mode));

    nav::NavSession nav;
    std::optional<VirtualJoystick> joy;
    {
        nav::NavSessionOptions opt{};
        opt.use_cached_map = cfg.use_cached_map;
        opt.island_id = cfg.island_id;
        if (nav.try_attach(ctx, "npc_chat", opt)) {
            joy.emplace(*ctx.touch, *ctx.mapper, *ctx.clock);
        }
    }
    struct NpcNavExitGuard {
        nav::NavSession& nav_ref;
        std::optional<VirtualJoystick>& joy_ref;
        ~NpcNavExitGuard() noexcept {
            if (joy_ref.has_value()) joy_ref->release_all();
            if (nav_ref.active()) {
                try {
                    nav_ref.publish_state("idle", std::nullopt, {}, true);
                } catch (...) {
                }
            }
        }
    } nav_exit_guard{nav, joy};

    auto current_tile = [&]() -> nav::TileCoord {
        const nav::Pose2D p = nav.pose();
        const int max_x = std::max(0, nav.grid().width() - 1);
        const int max_y = std::max(0, nav.grid().height() - 1);
        return nav::TileCoord{
            std::clamp(static_cast<int>(std::floor(p.x)), 0, max_x),
            std::clamp(static_cast<int>(std::floor(p.y)), 0, max_y),
        };
    };
    auto record_npc_anchor = [&]() {
        if (!nav.active()) return;
        const nav::TileCoord tile = current_tile();
        if (target_key != 0ULL) {
            nav::remember_session_anchor(nav.island_id(), target_key, tile);
        }
        nav.notify_event_completed();
        nav.publish_state("npc_chat", tile, {}, false);
    };
    auto detect_talk_prompt = [&](const ImageView& frame_view) -> std::optional<OcrHit> {
        const auto near_hits = detail::ocr_roi(ctx, frame_view, ctx.mapper->roi("pickup_prompt"));
        if (ctx.should_stop()) return std::nullopt;
        if (!effective_target.empty()) {
            // 指定目标友邻时必须命中目标名或其别名，严禁凭泛用词「交谈/对话/聊天」盲搭话。
            for (const auto& h : near_hits) {
                const ChatPillKind ck = classify_npc_choice(h.text, "");
                if (ck == ChatPillKind::ChatEntry || ck == ChatPillKind::Submenu || ck == ChatPillKind::Exit) {
                    continue;
                }
                if (matches_resident_name_fuzzy(h.text, effective_target)) {
                    return h;
                }
            }
        } else {
            if (auto generic_hit = detail::find_ocr_any(near_hits, {"交谈", "对话", "聊天"}); generic_hit.has_value()) {
                return generic_hit;
            }
        }

        // 阴影背景导致 pickup_prompt 整体 OCR 漏检时，扫描深色交互胶囊逐框局部 OCR 兜底。
        const auto dark_pills = PickupDetector::detect_dark_interact_pills(frame_view, *ctx.mapper);
        const double s = std::max(0.25, ctx.mapper->scale());
        const int pad_x = std::max(2, static_cast<int>(std::lround(6.0 * s)));
        const int pad_y = std::max(2, static_cast<int>(std::lround(4.0 * s)));
        for (const Rect& pill : dark_pills) {
            if (ctx.should_stop()) return std::nullopt;
            const Rect padded = Rect{pill.x - pad_x, pill.y - pad_y, pill.w + 2 * pad_x, pill.h + 2 * pad_y}
                                    .clamped(frame_view.width(), frame_view.height());
            auto pill_hits = detail::ocr_roi(ctx, frame_view, padded);
            if (ctx.should_stop()) return std::nullopt;
            if (pill_hits.empty()) continue;
            std::sort(pill_hits.begin(), pill_hits.end(), [](const OcrHit& a, const OcrHit& b) {
                return (a.box.y != b.box.y) ? (a.box.y < b.box.y) : (a.box.x < b.box.x);
            });
            std::string combined;
            for (const auto& h : pill_hits) {
                combined += trim_ascii_ws(h.text);
            }
            const std::string compact = compact_ascii_ws(combined);
            if (compact.empty()) continue;
            const ChatPillKind ck = classify_npc_choice(compact, "");
            if (ck == ChatPillKind::ChatEntry || ck == ChatPillKind::Submenu || ck == ChatPillKind::Exit) {
                continue;
            }
            if (!effective_target.empty()) {
                if (matches_resident_name_fuzzy(compact, effective_target)) {
                    return OcrHit{combined, pill, 1.0};
                }
            } else if (contains_any_kw(compact, {"交谈", "对话", "聊天"})) {
                return OcrHit{combined, pill, 1.0};
            }
        }
        return std::nullopt;
    };

    const Rect speaker_roi = detail::dialogue_speaker_roi(*ctx.mapper);
    const Rect choice_roi = ctx.mapper->roi("dialogue_choice");
    const Rect modal_btns_roi = ctx.mapper->map_roi({Anchor::Center, -260.0, 90.0, 520.0, 85.0});
    const Rect modal_title_roi = ctx.mapper->map_roi({Anchor::Center, -110.0, -215.0, 220.0, 95.0});
    const Point cont_pt = ctx.mapper->bottom_anchored_point("dialogue_continue");
    const Point interact_fb = ctx.mapper->bottom_anchored_point("interact_button");
    const DialogueDetector fallback_dlg_det;
    constexpr double kMenuReclickCooldownS = 1.6;
    constexpr double kPostInteractWaitS = 3.2;
    constexpr double kPostInteractTransitionWaitS = 6.5;
    constexpr double kInteractRetryCooldownS = 1.2;
    constexpr int kMaxInteractClicks = 3;

    int nav_failures = 0;
    int empty_choice_streak = 0;
    int no_chat_entry_streak = 0;
    int cancel_unresponsive_streak = 0;
    int wrong_speaker_exits = 0;
    int no_dialogue_frames = 0;
    bool in_chat_round = false;
    bool progressed_after_choice = false;
    bool submenu_clicked = false;
    bool submenu_entered = false;
    bool skip_next_reacquire_wait = false;
    bool just_arrived_from_nav = false;
    std::string last_reply_text;
    double last_reply_t = -1e9;
    double last_chat_click_t = -1e9;
    double last_sub_click_t = -1e9;
    double last_unmatched_warn_t = -1e9;
    std::set<std::string> avoided_replies;
    std::set<std::pair<int, int>> tried_building_tiles;
    bool pre_approached_session_anchor = false;
    double round_started = ctx.clock->now_s();
    double round_deadline = round_started + cfg.round_timeout_s;
    double hard_round_deadline = round_started + 2.0 * cfg.round_timeout_s;

    auto reset_round_deadlines = [&](double t_now) {
        round_started = t_now;
        round_deadline = t_now + cfg.round_timeout_s;
        hard_round_deadline = t_now + 2.0 * cfg.round_timeout_s;
    };

    auto frame_has_dialogue_or_modal = [&](const ImageView& check_fv) -> bool {
        if (check_fv.empty()) return false;
        if (is_text_input_modal_open(check_fv, *ctx.mapper)) return true;
        if (DialogueDetector::has_cream_bubble_body(check_fv, *ctx.mapper)) return true;
        return (ctx.dialogue && ctx.dialogue->detect(check_fv, *ctx.mapper).has_value());
    };

    // 点击交互胶囊并等待进入对话：默认 3.2s，若点击前为主世界 HUD 且点击后 HUD 消失转场则延展至 6.5s；
    // 未转场且仍见交互提示时，按 1.2s 冷却最多重试点击 3 次。
    auto interact_and_wait_dialogue = [&](const ImageView& pre_fv, const OcrHit& initial_hit) -> bool {
        const bool pre_click_hud = detail::is_main_world_hud(ctx, pre_fv);
        if (ctx.should_stop()) return false;
        pre_approached_session_anchor = false;
        tried_building_tiles.clear();
        wrong_speaker_exits = 0;
        just_arrived_from_nav = false;
        skip_next_reacquire_wait = false;
        record_npc_anchor();

        detail::click_hit_or(ctx, initial_hit, interact_fb);
        int clicks_sent = 1;
        double last_click_at = ctx.clock->now_s();
        double wait_deadline = last_click_at + kPostInteractWaitS;
        double ext_deadline = last_click_at + kPostInteractTransitionWaitS;
        bool hud_vanished = false;

        while (!ctx.should_stop()) {
            ctx.clock->sleep_s(0.25);
            if (ctx.should_stop()) return false;
            auto wcap = ctx.frames->capture();
            if (!wcap.ok()) return false;
            const ImageView wfv = wcap.value.view();
            if (frame_has_dialogue_or_modal(wfv)) {
                return true;
            }
            const double wnow = ctx.clock->now_s();
            if (pre_click_hud && !hud_vanished && !detail::is_main_world_hud(ctx, wfv)) {
                hud_vanished = true;
                wait_deadline = std::max(wait_deadline, ext_deadline);
            }
            if (wnow >= wait_deadline) {
                break;
            }
            if (!hud_vanished && clicks_sent < kMaxInteractClicks &&
                (wnow - last_click_at) >= kInteractRetryCooldownS) {
                if (const auto retry_hit = detect_talk_prompt(wfv); retry_hit.has_value()) {
                    detail::click_hit_or(ctx, retry_hit, interact_fb);
                    ++clicks_sent;
                    last_click_at = ctx.clock->now_s();
                    wait_deadline = last_click_at + kPostInteractWaitS;
                    ext_deadline = last_click_at + kPostInteractTransitionWaitS;
                }
            }
        }
        return false;
    };

    NetworkReconnectGuard net_guard{};
    bool network_fatal_triggered = false;
    auto check_npc_net = [&](const ImageView& fv, bool require_visual_hint) -> int {
        const auto nr = require_visual_hint
                            ? net_guard.check_throttled(
                                  ctx, fv, joy.has_value() ? &(*joy) : nullptr, 2.0, true, 8.0)
                            : net_guard.check_and_recover(ctx, fv, joy.has_value() ? &(*joy) : nullptr, false);
        if (nr.outcome == NetworkRecoveryOutcome::Ok) return 0;
        if (nr.recovered()) return 1;
        res.ok = false;
        res.error_code = nr.error_code;
        if (nr.is_fatal()) {
            network_fatal_triggered = true;
            res.interrupt_reason = "network_fatal";
        }
        res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
        return -1;
    };

    while (!ctx.should_stop()) {
        if (cfg.rounds > 0 && res.rounds_completed >= cfg.rounds) {
            break;
        }
        const double now_tick = ctx.clock->now_s();
        if (now_tick >= round_deadline || now_tick >= hard_round_deadline) {
            res.ok = false;
            res.message = "单轮 NPC 对话超时，已安全停止";
            break;
        }

        auto cap = ctx.frames->capture();
        if (!cap.ok()) { res.ok = false; res.message = cap.error; break; }
        const ImageView fv = cap.value.view();
        const double now = ctx.clock->now_s();
        if (const int net_rc = check_npc_net(fv, /*require_visual_hint=*/true); net_rc < 0) {
            break;
        } else if (net_rc > 0) {
            reset_round_deadlines(ctx.clock->now_s());
            continue;
        }

        // 1. 拦截自由文本输入弹窗：双核校验后点「取消」并把 12s 内刚点的回复加入避让表；不重置单轮超时且连点 3 次未关即止。
        if (is_text_input_modal_open(fv, *ctx.mapper)) {
            const auto cancel = find_modal_cancel_hit(ctx, fv, modal_btns_roi, modal_title_roi);
            if (ctx.should_stop()) break;
            if (cancel.has_value()) {
                no_dialogue_frames = 0;
                if (in_chat_round) progressed_after_choice = true;
                if (!last_reply_text.empty() && (now - last_reply_t) <= 12.0) {
                    const std::string rkey = normalize_reply_key(last_reply_text);
                    if (!rkey.empty()) avoided_replies.insert(rkey);
                }
                if (cancel_unresponsive_streak >= 3) {
                    res.ok = false;
                    res.message = "连续 3 次点击自由输入弹窗「取消」未关闭，已安全停止";
                    detail::emit_warn(ctx, res.message);
                    break;
                }
                ++cancel_unresponsive_streak;
                detail::click_hit_or(ctx, cancel, cancel->box.center());
                ++res.text_modals_cancelled;
                // 严格隐私：不回显 OCR 原始选项文本；不重置 round_started / round_deadline 防无响应续命。
                if (!last_reply_text.empty() && (now - last_reply_t) <= 12.0) {
                    detail::emit_warn(ctx, "拦截自由输入弹窗并取消，已加入避让选项");
                } else {
                    detail::emit_warn(ctx, "拦截自由输入弹窗并点击取消");
                }
                ctx.clock->sleep_s(0.45);
                continue;
            }
            if (!DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper) &&
                dismiss_unity_keyboard_bar_on_frame(ctx, fv)) {
                detail::emit_warn(ctx, "检测到系统输入条遮挡，已尝试收起软键盘");
                continue;
            }
        }
        cancel_unresponsive_streak = 0;

        // 2. 说话人名牌实时校验 + 三圆点等待波浪先于选项 OCR 门控 + 胶囊收集与严格决策。
        const bool has_bubble = DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper);
        const auto pills = has_bubble ? DialogueDetector::find_choice_pills(fv, *ctx.mapper) : std::vector<Rect>{};
        const DialogueDetector& dlg_det = ctx.dialogue ? *ctx.dialogue : fallback_dlg_det;

        if (has_bubble && !effective_target.empty()) {
            const auto speaker_ocr = detail::ocr_roi(ctx, fv, speaker_roi);
            if (ctx.should_stop()) break;
            const SpeakerCheckResult spk = classify_dialogue_speaker(speaker_ocr, effective_target);
            if (spk == SpeakerCheckResult::Match) {
                wrong_speaker_exits = 0;
            } else if (spk == SpeakerCheckResult::Other) {
                // 误入非目标友邻对话：绝不累加 rounds_completed，绝不盲点 cont_pt；至多安全退出 1 次，失败即中止。
                in_chat_round = false;
                progressed_after_choice = false;
                submenu_clicked = false;
                submenu_entered = false;
                const auto wrong_choices = collect_dialogue_choices(ctx, fv, choice_roi, pills, effective_target);
                if (ctx.should_stop()) break;
                std::optional<OcrHit> exit_pill;
                for (const auto& h : wrong_choices) {
                    if (classify_npc_choice(h.text, effective_target) == ChatPillKind::Exit) {
                        exit_pill = h;
                        break;
                    }
                }
                if (wrong_speaker_exits < 1 && exit_pill.has_value()) {
                    ++wrong_speaker_exits;
                    detail::emit_warn(ctx, "检测到非目标友邻对话，尝试安全退出一次");
                    detail::click_hit_or(ctx, exit_pill, exit_pill->box.center());
                    ctx.clock->sleep_s(0.45);
                    if (wait_dialogue_exit(ctx, choice_roi, modal_btns_roi, modal_title_roi, cont_pt,
                                           effective_target, exit_pill->box, /*timeout_s=*/3.5,
                                           /*max_exit_clicks=*/1)) {
                        continue;
                    }
                }
                res.ok = false;
                res.message = (wrong_speaker_exits >= 1)
                                  ? "当前仍处于非目标友邻对话中且未能安全退出，已中止"
                                  : "当前处于非目标友邻对话中且无安全退出选项，已中止";
                detail::emit_err(ctx, res.message);
                break;
            }
        }

        // 3. 三圆点等待波浪门控必须先于选项 OCR 执行：严禁发 dialogue_continue 或跑 dialogue_choice OCR。
        const bool waiting_dots = has_bubble && pills.empty() && dlg_det.has_waiting_dots(fv, *ctx.mapper);
        if (has_bubble && waiting_dots && pills.empty()) {
            no_dialogue_frames = 0;
            empty_choice_streak = 0;
            if (in_chat_round) progressed_after_choice = true;
            ctx.clock->sleep_s(0.25);
            continue;
        }

        const auto dhit = (has_bubble && ctx.dialogue) ? ctx.dialogue->detect(fv, *ctx.mapper) : std::nullopt;
        const bool in_dialogue_visual = has_bubble || dhit.has_value();
        const auto choice_ocr = in_dialogue_visual
                                    ? collect_dialogue_choices(ctx, fv, choice_roi, pills, effective_target)
                                    : std::vector<OcrHit>{};
        if (ctx.should_stop()) break;

        // 4. 胶囊收集与严格分类决策（空胶囊保护先于无选项对白推进，绝不盲点 dialogue_continue）。
        if (in_dialogue_visual && (!pills.empty() || !choice_ocr.empty() ||
                                   (dhit.has_value() && dhit->kind == DialogueKind::Choice))) {
            no_dialogue_frames = 0;
            if (choice_ocr.empty()) {
                ++empty_choice_streak;
                if (empty_choice_streak >= 3) {
                    res.ok = false;
                    res.message = "连续 3 次选项胶囊 OCR 为空，已安全停止";
                    detail::emit_warn(ctx, res.message);
                    break;
                }
                ctx.clock->sleep_s(0.35);
                continue;
            }
            empty_choice_streak = 0;

            std::optional<OcrHit> chat_opt, sub_opt, exit_opt;
            std::vector<OcrHit> normal_hits;
            bool has_skip = false;
            for (const auto& h : choice_ocr) {
                const ChatPillKind k = classify_npc_choice(h.text, effective_target);
                if (k == ChatPillKind::ChatEntry && !chat_opt) chat_opt = h;
                else if (k == ChatPillKind::Submenu && !sub_opt) sub_opt = h;
                else if (k == ChatPillKind::Exit && !exit_opt) exit_opt = h;
                else if (k == ChatPillKind::NormalReply) normal_hits.push_back(h);
                else if (k == ChatPillKind::Skip) has_skip = true;
            }

            // 二级入口随机轮换文案兜底：已入子菜单 + 非聊天轮中 + 无一级入口 + 含退出项时，将含「聊/谈/说」普通项提升为 ChatEntry。
            if ((submenu_clicked || submenu_entered) && !in_chat_round &&
                !chat_opt.has_value() && !sub_opt.has_value() &&
                exit_opt.has_value() && !normal_hits.empty()) {
                for (auto it = normal_hits.begin(); it != normal_hits.end(); ++it) {
                    const std::string compact = compact_ascii_ws(it->text);
                    if (contains_any_kw(compact, {"聊", "谈", "说"})) {
                        chat_opt = *it;
                        normal_hits.erase(it);
                        break;
                    }
                }
            }

            const std::optional<OcrHit> normal_opt = choose_best_normal_reply(normal_hits, avoided_replies);

            auto complete_current_round = [&](std::string_view suffix) -> bool {
                if (ctx.should_stop()) return false;
                ++res.rounds_completed;
                in_chat_round = false;
                progressed_after_choice = false;
                submenu_clicked = false;
                submenu_entered = false;
                reset_round_deadlines(now);
                pre_approached_session_anchor = false;
                tried_building_tiles.clear();
                record_npc_anchor();
                detail::emit_ok(ctx, "已完成第 " + std::to_string(res.rounds_completed) +
                                         (cfg.rounds > 0 ? ("/" + std::to_string(cfg.rounds)) : "") +
                                         " 轮聊天" + std::string(suffix));
                return true;
            };

            if (in_chat_round && !progressed_after_choice) {
                // 刚点完聊天入口、菜单尚未收起：若已刷出回复则直接回复；仍见聊天入口仅在 >=1.6s 冷却后重点击（绝不计轮）。
                if (normal_opt) {
                    detail::click_hit_or(ctx, normal_opt, normal_opt->box.center());
                    last_reply_text = normal_opt->text;
                    last_reply_t = now;
                    progressed_after_choice = true;
                    submenu_clicked = false;
                    submenu_entered = false;
                    no_chat_entry_streak = 0;
                    ctx.clock->sleep_s(0.48);
                } else if (chat_opt) {
                    if ((now - last_chat_click_t) >= kMenuReclickCooldownS) {
                        detail::click_hit_or(ctx, chat_opt, chat_opt->box.center());
                        last_chat_click_t = now;
                        round_deadline = std::min(hard_round_deadline, now + cfg.round_timeout_s);
                        ctx.clock->sleep_s(0.48);
                    } else {
                        ctx.clock->sleep_s(0.25);
                    }
                } else if (sub_opt || exit_opt || has_skip) {
                    ctx.clock->sleep_s(0.25);
                } else {
                    if ((now - last_unmatched_warn_t) >= 3.0) {
                        last_unmatched_warn_t = now;
                        detail::emit_warn(ctx, "未匹配到安全对话选项，跳过盲点并等待画面刷新");
                    }
                    ctx.clock->sleep_s(0.35);
                }
                continue;
            }

            if (in_chat_round && progressed_after_choice) {
                if (chat_opt || sub_opt) {
                    if (!complete_current_round("")) break;
                    if (cfg.rounds > 0 && res.rounds_completed >= cfg.rounds) {
                        if (exit_opt) {
                            detail::click_hit_or(ctx, exit_opt, exit_opt->box.center());
                            ctx.clock->sleep_s(0.45);
                            (void)wait_dialogue_exit(ctx, choice_roi, modal_btns_roi, modal_title_roi, cont_pt,
                                                     effective_target, exit_opt->box);
                        }
                        break;
                    }
                    if (chat_opt) {
                        detail::click_hit_or(ctx, chat_opt, chat_opt->box.center());
                        in_chat_round = true;
                        progressed_after_choice = false;
                        submenu_clicked = false;
                        submenu_entered = false;
                        last_chat_click_t = now;
                        no_chat_entry_streak = 0;
                        round_deadline = std::min(hard_round_deadline, now + cfg.round_timeout_s);
                    } else if (sub_opt) {
                        detail::click_hit_or(ctx, sub_opt, sub_opt->box.center());
                        submenu_clicked = true;
                        submenu_entered = true;
                        last_sub_click_t = now;
                        no_chat_entry_streak = 0;
                        round_deadline = std::min(hard_round_deadline, now + cfg.round_timeout_s);
                    }
                    ctx.clock->sleep_s(0.48);
                    continue;
                }
                if (normal_opt && !exit_opt) {
                    detail::click_hit_or(ctx, normal_opt, normal_opt->box.center());
                    last_reply_text = normal_opt->text;
                    last_reply_t = now;
                    progressed_after_choice = true;
                    ctx.clock->sleep_s(0.48);
                    continue;
                }
                if (exit_opt && (has_skip || !normal_opt)) {
                    if (!complete_current_round("")) break;
                    detail::click_hit_or(ctx, exit_opt, exit_opt->box.center());
                    ctx.clock->sleep_s(0.45);
                    (void)wait_dialogue_exit(ctx, choice_roi, modal_btns_roi, modal_title_roi, cont_pt,
                                             effective_target, exit_opt->box);
                    if (cfg.rounds > 0 && res.rounds_completed >= cfg.rounds) {
                        break;
                    }
                    ctx.clock->sleep_s(0.48);
                    continue;
                }
                if (normal_opt) {
                    detail::click_hit_or(ctx, normal_opt, normal_opt->box.center());
                    last_reply_text = normal_opt->text;
                    last_reply_t = now;
                    progressed_after_choice = true;
                    ctx.clock->sleep_s(0.48);
                    continue;
                }
                // 严禁盲点 Skip 或未知金色胶囊。
                if ((now - last_unmatched_warn_t) >= 3.0) {
                    last_unmatched_warn_t = now;
                    detail::emit_warn(ctx, "当前对话轮未匹配到安全选项，拒绝盲点并等待刷新");
                }
                ctx.clock->sleep_s(0.35);
                continue;
            }

            // in_chat_round == false
            if (chat_opt) {
                detail::click_hit_or(ctx, chat_opt, chat_opt->box.center());
                in_chat_round = true;
                progressed_after_choice = false;
                submenu_clicked = false;
                submenu_entered = false;
                last_chat_click_t = now;
                no_chat_entry_streak = 0;
                round_deadline = std::min(hard_round_deadline, now + cfg.round_timeout_s);
            } else if (sub_opt) {
                if (submenu_clicked && (now - last_sub_click_t) < kMenuReclickCooldownS) {
                    ctx.clock->sleep_s(0.25);
                    continue;
                }
                detail::click_hit_or(ctx, sub_opt, sub_opt->box.center());
                submenu_clicked = true;
                submenu_entered = true;
                last_sub_click_t = now;
                no_chat_entry_streak = 0;
                round_deadline = std::min(hard_round_deadline, now + cfg.round_timeout_s);
            } else if (exit_opt) {
                ++no_chat_entry_streak;
                submenu_clicked = false;
                submenu_entered = false;
                detail::click_hit_or(ctx, exit_opt, exit_opt->box.center());
                ctx.clock->sleep_s(0.45);
                (void)wait_dialogue_exit(ctx, choice_roi, modal_btns_roi, modal_title_roi, cont_pt,
                                         effective_target, exit_opt->box);
                if (no_chat_entry_streak >= 2) {
                    res.message = "连续 2 轮菜单无聊天入口，结束";
                    break;
                }
            } else if (normal_opt) {
                detail::click_hit_or(ctx, normal_opt, normal_opt->box.center());
                last_reply_text = normal_opt->text;
                last_reply_t = now;
                submenu_clicked = false;
            } else if (has_skip) {
                // 严禁盲点任何功能屏蔽项（送礼/商店/传送/换装等）或未知金色胶囊。
                ++no_chat_entry_streak;
                if ((now - last_unmatched_warn_t) >= 3.0) {
                    last_unmatched_warn_t = now;
                    detail::emit_warn(ctx, "仅检测到高风险功能屏蔽项且无聊天入口，拒绝盲点");
                }
                if (no_chat_entry_streak >= 2) {
                    res.message = "连续 2 轮菜单无聊天入口（仅见功能屏蔽项），已安全停止";
                    break;
                }
            } else {
                // 安全红线：无任何匹配安全项时严禁盲点首项或金色按钮，仅限频告警等待。
                if ((now - last_unmatched_warn_t) >= 3.0) {
                    last_unmatched_warn_t = now;
                    detail::emit_warn(ctx, "未匹配到安全对话选项，跳过盲点并等待画面刷新");
                }
            }
            ctx.clock->sleep_s(0.48);
            continue;
        }

        // 5. 无选项对白推进（仅无胶囊、无选项、非三圆点且存在对话气泡时推进）。
        if (in_dialogue_visual && pills.empty() && choice_ocr.empty() && !waiting_dots) {
            no_dialogue_frames = 0;
            empty_choice_streak = 0;
            (void)ctx.touch->click(cont_pt.x, cont_pt.y);
            if (in_chat_round) progressed_after_choice = true;
            submenu_clicked = false;
            ctx.clock->sleep_s(0.42);
            continue;
        }

        // 6. 情形 α：若聊天轮次结束并直接退回大世界（idle HUD 直判或连续 4 帧无气泡/选项/弹窗），结算本轮。
        if (in_chat_round && progressed_after_choice) {
            const bool idle_back = (ctx.hud_probe && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper));
            if (idle_back || ++no_dialogue_frames >= 4) {
                if (ctx.should_stop()) break;
                ++res.rounds_completed;
                in_chat_round = false;
                progressed_after_choice = false;
                submenu_clicked = false;
                submenu_entered = false;
                no_dialogue_frames = 0;
                reset_round_deadlines(now);
                pre_approached_session_anchor = false;
                tried_building_tiles.clear();
                record_npc_anchor();
                detail::emit_ok(ctx, "已完成第 " + std::to_string(res.rounds_completed) +
                                         (cfg.rounds > 0 ? ("/" + std::to_string(cfg.rounds)) : "") + " 轮聊天（已回到主界面）");
                if (cfg.rounds > 0 && res.rounds_completed >= cfg.rounds) {
                    break;
                }
            }
        } else {
            no_dialogue_frames = 0;
        }

        // 7. 尝试点击面前交互胶囊进入对话（含 3.2s / HUD 消失转场延展 6.5s 等待窗）。
        const std::optional<OcrHit> talk_hit = detect_talk_prompt(fv);
        if (ctx.should_stop()) break;
        if (talk_hit.has_value()) {
            if (in_chat_round && progressed_after_choice) {
                ++res.rounds_completed;
                in_chat_round = false;
                progressed_after_choice = false;
                submenu_clicked = false;
                submenu_entered = false;
                no_dialogue_frames = 0;
                reset_round_deadlines(now);
                record_npc_anchor();
                detail::emit_ok(ctx, "已完成第 " + std::to_string(res.rounds_completed) +
                                         (cfg.rounds > 0 ? ("/" + std::to_string(cfg.rounds)) : "") + " 轮聊天");
                if (cfg.rounds > 0 && res.rounds_completed >= cfg.rounds) {
                    break;
                }
            }
            const bool entered = interact_and_wait_dialogue(fv, *talk_hit);
            if (ctx.should_stop()) break;
            if (entered) {
                nav_failures = 0;
            }
            continue;
        }

        // 8. 就近重获等待窗（reacquire_wait_s=2.5s）：防止一轮退场或刚到达后转场淡入尚未出现交互胶囊就误切开图寻路。
        bool reacquired = false;
        const bool should_wait_reacquire = !skip_next_reacquire_wait && reacquire_wait_s > 0.0;
        skip_next_reacquire_wait = false;
        if (should_wait_reacquire) {
            const double reacquire_deadline = ctx.clock->now_s() + reacquire_wait_s;
            while (!ctx.should_stop() && ctx.clock->now_s() < reacquire_deadline) {
                ctx.clock->sleep_s(0.25);
                if (ctx.should_stop()) break;
                auto rcap = ctx.frames->capture();
                if (!rcap.ok()) break;
                const ImageView rfv = rcap.value.view();
                if (const int net_rc = check_npc_net(rfv, /*require_visual_hint=*/true); net_rc < 0) {
                    break;
                } else if (net_rc > 0) {
                    reset_round_deadlines(ctx.clock->now_s());
                    continue;
                }
                if (frame_has_dialogue_or_modal(rfv)) {
                    reacquired = true;
                    break;
                }
                if (const auto rtalk = detect_talk_prompt(rfv); rtalk.has_value()) {
                    (void)interact_and_wait_dialogue(rfv, *rtalk);
                    reacquired = true;
                    break;
                }
            }
            if (network_fatal_triggered || !res.ok || ctx.should_stop()) break;
            if (reacquired) {
                nav_failures = 0;
                just_arrived_from_nav = false;
                continue;
            }
        }

        if (just_arrived_from_nav) {
            just_arrived_from_nav = false;
            skip_next_reacquire_wait = true;
            ++nav_failures;
            detail::emit_warn(ctx, "寻路到达后未能点开目标友邻对话（连续失败 " +
                                       std::to_string(nav_failures) + "/2）");
            if (nav_failures >= 2) {
                res.ok = false;
                res.message = "连续 2 次寻路到达后未发现可交互目标友邻，已安全停止";
                break;
            }
        }

        // 9. 附近未发现 NPC：nearby_only 或空目标自动降级原地时安全结束；否则补检 1 帧 -> 有界 A* 预接近 -> 地图信标追踪寻路。
        if (effective_nearby_only) {
            if (res.rounds_completed > 0) {
                res.message = "已完成 " + std::to_string(res.rounds_completed) + " 轮（附近已无可交互友邻）";
            } else if (effective_target.empty() && cfg.nav_mode == "auto") {
                res.message = "未指定目标友邻已降级原地模式，附近未找到可交互友邻（请先靠近友邻）";
            } else {
                res.message = "nearby_only 模式下附近未找到目标友邻";
            }
            break;
        }

        // PreNavRecheck：开图寻路前补检 1 帧，防止慢淡入误切开图。
        if (!skip_next_reacquire_wait) {
            if (auto ccap = ctx.frames->capture(); ccap.ok()) {
                const ImageView cfv = ccap.value.view();
                if (frame_has_dialogue_or_modal(cfv)) {
                    continue;
                }
                if (const auto ctalk = detect_talk_prompt(cfv); ctalk.has_value()) {
                    (void)interact_and_wait_dialogue(cfv, *ctalk);
                    continue;
                }
                cap.value = std::move(ccap.value);
            }
            if (ctx.should_stop()) break;
        }
        const ImageView nav_fv = cap.value.view();

        if (nav.active() && joy.has_value()) {
            nav.poll_overrides();
            const nav::Pose2D pose = nav.pose();
            std::optional<nav::TileCoord> anchor =
                (target_key != 0ULL) ? nav::lookup_session_anchor(nav.island_id(), target_key) : std::nullopt;
            bool using_building_hint = false;
            if (anchor.has_value()) {
                if (pre_approached_session_anchor) {
                    anchor.reset();
                }
            } else {
                const auto bldg = nav.find_nearest_building_approach_tile(current_tile());
                if (bldg.has_value() &&
                    tried_building_tiles.count({bldg->gx, bldg->gy}) == 0 &&
                    std::hypot(bldg->center_x() - pose.x, bldg->center_y() - pose.y) > 2.5) {
                    anchor = bldg;
                    using_building_hint = true;
                }
            }

            if (anchor.has_value() &&
                std::hypot(anchor->center_x() - pose.x, anchor->center_y() - pose.y) > 2.0) {
                if (using_building_hint) {
                    tried_building_tiles.insert({anchor->gx, anchor->gy});
                } else {
                    pre_approached_session_anchor = true;
                }
                std::vector<nav::TileCoord> path = nav.plan_path_to(*anchor);
                if (path.empty() && nav.maybe_reprobe(ctx, nav.is_stalled(), /*target_missing=*/true)) {
                    path = nav.plan_path_to(*anchor);
                }
                if (!path.empty() && !ctx.should_stop()) {
                    constexpr int kMaxPreApproachSteps = 6;
                    constexpr int kChunkSteps = 2;
                    Image step_prev = std::move(cap.value);
                    Image step_cur;
                    std::optional<OcrHit> pre_talk;
                    for (int taken = 0;
                         taken < kMaxPreApproachSteps && !ctx.should_stop();
                         taken += kChunkSteps) {
                        const int budget = std::min(kChunkSteps, kMaxPreApproachSteps - taken);
                        const bool reached = nav.step_along_path(
                            ctx, *joy, step_prev, step_cur, path, budget, "npc_approach");
                        if (!step_cur.empty()) {
                            pre_talk = detect_talk_prompt(step_cur.view());
                            if (ctx.should_stop()) break;
                            step_prev = std::move(step_cur);
                            step_cur = {};
                            if (pre_talk.has_value()) break;
                        }
                        if (reached || nav.is_stalled()) break;
                    }
                    reset_round_deadlines(ctx.clock->now_s());
                    if (ctx.should_stop()) {
                        break;
                    }
                    if (pre_talk.has_value()) {
                        (void)interact_and_wait_dialogue(step_prev.view(), *pre_talk);
                        continue;
                    }
                    (void)nav.maybe_reprobe(ctx, nav.is_stalled(), /*target_missing=*/false);
                    cap.value = std::move(step_prev);
                }
            }
            if (ctx.should_stop()) break;
        }

        const ImageView track_fv = cap.value.empty() ? nav_fv : cap.value.view();
        AutoNavigateConfig ncfg{};
        ncfg.target_type = "npc";
        ncfg.target_name = effective_target;
        ncfg.timeout_s = cfg.nav_timeout_s;
        ncfg.use_cached_map = cfg.use_cached_map;
        ncfg.island_id = cfg.island_id;
        ncfg.auto_open_map_track = true;
        ++res.nav_attempts;
        detail::emit_info(ctx, "附近未找到目标友邻，启动第 " + std::to_string(res.nav_attempts) + " 次信标寻路……");

        const bool has_beacon = (ctx.vision && ctx.vision->beacon.has_template() &&
                                 ctx.vision->beacon.detect(track_fv, *ctx.mapper).has_value());
        const bool already_tracking = detail::is_already_tracking_on_hud(ctx, track_fv, effective_target);
        if (!has_beacon && !already_tracking && !effective_target.empty() && !ctx.should_stop()) {
            const bool tracked = start_mobile_map_tracking(ctx, effective_target);
            reset_round_deadlines(ctx.clock->now_s());
            if (ctx.should_stop()) break;
            if (!tracked) {
                // 追踪失败先补检 1 帧是否已刚好进入对话或出现交互提示；否则直接短路，禁止空跑 65s 寻路。
                if (auto fcap = ctx.frames->capture(); fcap.ok()) {
                    const ImageView ffv = fcap.value.view();
                    if (frame_has_dialogue_or_modal(ffv)) {
                        continue;
                    }
                    if (const auto ftalk = detect_talk_prompt(ffv); ftalk.has_value()) {
                        (void)interact_and_wait_dialogue(ffv, *ftalk);
                        continue;
                    }
                }
                ++nav_failures;
                skip_next_reacquire_wait = true;
                detail::emit_warn(ctx, "地图追踪未能定位目标友邻，已短路跳过空跑寻路（连续失败 " +
                                           std::to_string(nav_failures) + "/2）");
                if (nav_failures >= 2) {
                    res.ok = false;
                    res.message = "连续 2 次地图追踪定位失败（友邻可能在室内、不在本星或超出首屏 9 槽），已安全停止";
                    break;
                }
                ctx.clock->sleep_s(0.4);
                continue;
            }
            ncfg.auto_open_map_track = false;
        }

        const auto nres = nav.active() ? run_auto_navigate_with_nav(ctx, ncfg, &nav)
                                       : run_auto_navigate(ctx, ncfg);
        reset_round_deadlines(ctx.clock->now_s()); // 寻路耗时不挤占单轮对话超时
        if (nres.interrupt_reason == "network_fatal") {
            network_fatal_triggered = true;
            res.ok = false;
            res.error_code = nres.error_code;
            res.interrupt_reason = nres.interrupt_reason;
            res.message = nres.message;
            break;
        }
        if (!nres.arrived) {
            if (!ctx.should_stop()) {
                if (auto fcap = ctx.frames->capture(); fcap.ok() && frame_has_dialogue_or_modal(fcap.value.view())) {
                    continue;
                }
            }
            ++nav_failures;
            const bool msg_has_target = !effective_target.empty() &&
                                        nres.message.find(effective_target) != std::string::npos;
            detail::emit_warn(ctx, "信标寻路未到达（连续失败 " + std::to_string(nav_failures) + "/2）" +
                                       (msg_has_target ? std::string{} : ("：" + nres.message)));
            if (nav_failures >= 2) {
                res.ok = false;
                res.message = "连续 2 次信标寻路未到达友邻附近（友邻可能在室内、不在本星或超出首屏 9 槽），已安全停止";
                break;
            }
        } else {
            nav_failures = 0;
            pre_approached_session_anchor = false;
            tried_building_tiles.clear();
            just_arrived_from_nav = true;
        }
        ctx.clock->sleep_s(0.5);
    }

    if (network_fatal_triggered) {
        return res;
    }
    if (ctx.should_stop()) {
        res.ok = (cfg.rounds == 0 && res.rounds_completed > 0);
        res.message = "已手动停止，完成 " + std::to_string(res.rounds_completed) + " 轮";
    } else if (res.message.empty()) {
        res.message = "完成 " + std::to_string(res.rounds_completed) + " 轮";
    }
    return res;
}

} // namespace petit
