#include "../task_internal.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/input/input_guards.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/resident_catalog.hpp"
#include "petit/tasks_v2.hpp"

namespace petit {

namespace {

bool is_cjk_3b(const unsigned char* p) noexcept {
    const std::uint32_t cp = (static_cast<std::uint32_t>(p[0] & 0x0Fu) << 12) |
                             (static_cast<std::uint32_t>(p[1] & 0x3Fu) << 6) |
                             (static_cast<std::uint32_t>(p[2] & 0x3Fu));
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

// 检查移动端 M 图底部友邻头像槽是否包含头像而非纯色底条。
bool slot_has_portrait(const ImageView& frame_bgr,
                       const CoordMapper& mapper,
                       double cx_720,
                       double cy_720) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const Rect bg_roi = detail::map_720(mapper, 1070.0, 650.0, 160.0, 40.0)
                            .clamped(frame_bgr.width(), frame_bgr.height());
    const Rect patch = detail::map_720(mapper, cx_720 - 22.0, cy_720 - 22.0, 44.0, 44.0)
                           .clamped(frame_bgr.width(), frame_bgr.height());
    if (bg_roi.empty() || patch.empty()) return false;

    double bg_b = 0.0, bg_g = 0.0, bg_r = 0.0;
    int bg_cnt = 0;
    for (int y = bg_roi.y; y < bg_roi.bottom(); y += 2) {
        for (int x = bg_roi.x; x < bg_roi.right(); x += 2) {
            const std::uint8_t* p = frame_bgr.ptr(x, y);
            bg_b += p[0];
            bg_g += p[1];
            bg_r += p[2];
            ++bg_cnt;
        }
    }
    if (bg_cnt <= 0) return false;
    bg_b /= bg_cnt;
    bg_g /= bg_cnt;
    bg_r /= bg_cnt;

    int total = 0;
    int diff_px = 0;
    double luma_sum = 0.0;
    double luma_sq = 0.0;
    for (int y = patch.y; y < patch.bottom(); y += 2) {
        for (int x = patch.x; x < patch.right(); x += 2) {
            const std::uint8_t* p = frame_bgr.ptr(x, y);
            const double db = static_cast<double>(p[0]) - bg_b;
            const double dg = static_cast<double>(p[1]) - bg_g;
            const double dr = static_cast<double>(p[2]) - bg_r;
            if (db * db + dg * dg + dr * dr > 900.0) ++diff_px;
            const double luma = 0.114 * p[0] + 0.587 * p[1] + 0.299 * p[2];
            luma_sum += luma;
            luma_sq += luma * luma;
            ++total;
        }
    }
    if (total <= 0) return false;
    const double diff_ratio = static_cast<double>(diff_px) / static_cast<double>(total);
    const double mean = luma_sum / static_cast<double>(total);
    const double var = std::max(0.0, luma_sq / static_cast<double>(total) - mean * mean);
    return diff_ratio >= 0.25 || std::sqrt(var) >= 14.0;
}

} // namespace

namespace detail {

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

DialogueSpeakerMatch classify_dialogue_speaker(const std::vector<OcrHit>& speaker_hits,
                                               std::string_view target_name) {
    if (target_name.empty() || speaker_hits.empty()) return DialogueSpeakerMatch::Unknown;
    for (const auto& h : speaker_hits) {
        if (matches_resident_name_fuzzy(h.text, target_name)) return DialogueSpeakerMatch::Match;
    }

    static constexpr std::array<std::string_view, 24> kKnownResidents = {
        "云果", "绵朵莉", "棉朵莉", "幻雪", "伊佐奇", "多杰朗", "蛮蛮",
        "热贝尔", "热贝儿", "鹤玉", "萨飞里", "萨菲里", "哈佩诺", "缇卡", "媞卡",
        "纳蕾娜", "巴彦", "艾莎莎尼", "莫白", "格连", "墨尔斯", "西薇", "阿莱", "谷多曼",
    };
    const auto target_cands = nav::resident_name_candidates(target_name);
    auto in_targets = [&](std::string_view known) {
        return std::find(target_cands.begin(), target_cands.end(), known) != target_cands.end();
    };
    for (const auto& h : speaker_hits) {
        const std::string compact = compact_ascii_ws(h.text);
        for (std::string_view known : kKnownResidents) {
            if (!in_targets(known) && compact.find(known) != std::string::npos) {
                return DialogueSpeakerMatch::Other;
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
    std::vector<std::string_view> chars;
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
                if (common::starts_with(cleaned, d)) {
                    cleaned.erase(0, d.size());
                    changed = true;
                }
                if (common::ends_with(cleaned, d)) {
                    cleaned.resize(cleaned.size() - d.size());
                    changed = true;
                }
            }
        }
        if (cleaned.empty()) continue;
        bool is_ui = false;
        for (std::string_view lbl : kNonSpeakerLabels) {
            if (cleaned == lbl) {
                is_ui = true;
                break;
            }
        }
        if (is_ui) continue;
        if (split_pure_cjk_chars(cleaned, chars) && chars.size() >= 2 && chars.size() <= 5) {
            return DialogueSpeakerMatch::Other;
        }
        int alpha = 0;
        bool all_ident = cleaned.size() >= 3 && cleaned.size() <= 32;
        for (char c : cleaned) {
            const unsigned char uc = static_cast<unsigned char>(c);
            if (std::isalpha(uc)) {
                ++alpha;
            } else if (!std::isdigit(uc) && c != '_' && c != '-') {
                all_ident = false;
                break;
            }
        }
        if (all_ident && alpha >= 3) return DialogueSpeakerMatch::Other;
    }
    return DialogueSpeakerMatch::Unknown;
}

bool is_already_tracking_on_hud(TaskContext& ctx, const ImageView& fv, std::string_view target_name) {
    if (!ctx.mapper || fv.empty() || target_name.empty()) return false;
    const Rect banner_roi = detail::map_720(*ctx.mapper, 15.0, 130.0, 280.0, 130.0);
    const auto hits = detail::ocr_roi(ctx, fv, banner_roi);
    if (ctx.should_stop() || hits.empty()) return false;
    bool has_tracking_prefix = false;
    std::string combined;
    for (const auto& h : hits) {
        if (h.text.find("正在寻找") != std::string::npos) has_tracking_prefix = true;
        combined += common::trim_ascii(h.text);
    }
    return has_tracking_prefix && matches_resident_name_fuzzy(combined, target_name);
}

} // namespace detail

bool start_mobile_map_tracking(TaskContext& ctx, std::string_view target_name) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || ctx.should_stop()) return false;
    const std::string trimmed = common::trim_ascii(target_name);
    if (trimmed.empty()) return false;

    const Rect tabs_roi = detail::map_720(*ctx.mapper, 50.0, 465.0, 440.0, 95.0);
    auto init_cap = ctx.frames->capture();
    if (!init_cap.ok()) return false;
    const ImageView init_fv = init_cap.value.view();
    // 已打开对话气泡时拒绝开 M 图（先排除大地图底部奶白页签条被误判为对话气泡）。
    if (DialogueDetector::has_cream_bubble_body(init_fv, *ctx.mapper)) {
        const bool looks_like_map = detail::find_ocr_roi(ctx, init_fv, tabs_roi, {"友邻", "设施", "房屋"}).has_value();
        if (ctx.should_stop() || !looks_like_map) return false;
    }
    if (detail::is_already_tracking_on_hud(ctx, init_fv, trimmed)) return true;
    if (ctx.should_stop()) return false;

    if (!nav::open_mobile_map(ctx)) {
        detail::emit_warn(ctx, "未能打开移动端大地图，跳过自动追踪");
        return false;
    }

    // RAII 关闭地图浮层守卫：始终点击右上角关闭钮，严禁发送 Android keyevent 4。
    auto map_guard = common::make_scope_guard(
        [&ctx]() { (void)nav::close_mobile_map(ctx); },
        [&ctx](std::string_view err) {
            detail::emit_warn(ctx, std::string("关闭移动端大地图守卫异常: ") + std::string(err));
        });

    if (ctx.should_stop()) return false;

    // 1. 点击底部「友邻」页签（优先 OCR，兜底移动端已校准坐标 (152, 497)）。
    const Point resident_tab_fb = detail::map_pt_720(*ctx.mapper, 152.0, 497.0);
    std::optional<OcrHit> tab_hit;
    if (auto tc = ctx.frames->capture(); tc.ok()) {
        tab_hit = detail::find_ocr_roi(ctx, tc.value.view(), tabs_roi, {"友邻"});
        if (ctx.should_stop()) return false;
    }
    detail::click_hit_or(ctx, tab_hit, resident_tab_fb);
    nav::sleep_interruptible(ctx, 0.45);
    if (ctx.should_stop()) return false;

    // 2. 扫描移动端底部 9 个友邻头像槽（y≈602，x=148..1044 步进 112px）。
    auto strip_cap = ctx.frames->capture();
    if (!strip_cap.ok()) return false;
    const ImageView strip_fv = strip_cap.value.view();

    constexpr double kMobilePortraitY = 602.0;
    constexpr std::array<double, 9> kMobilePortraitXs = {
        148.0, 260.0, 372.0, 484.0, 596.0, 708.0, 820.0, 932.0, 1044.0,
    };
    const Rect selected_name_roi = detail::map_720(*ctx.mapper, 960.0, 260.0, 310.0, 240.0);
    const Rect track_btn_roi = detail::map_720(*ctx.mapper, 960.0, 475.0, 310.0, 115.0);

    bool selected = false;
    Image matched_frame;
    for (double sx : kMobilePortraitXs) {
        if (ctx.should_stop()) return false;
        if (!slot_has_portrait(strip_fv, *ctx.mapper, sx, kMobilePortraitY)) continue;

        const Point slot_pt = detail::map_pt_720(*ctx.mapper, sx, kMobilePortraitY);
        (void)ctx.touch->click(slot_pt.x, slot_pt.y);
        nav::sleep_interruptible(ctx, 0.45);
        if (ctx.should_stop()) return false;

        auto sel_cap = ctx.frames->capture();
        if (!sel_cap.ok()) continue;
        const auto name_hits = detail::ocr_roi(ctx, sel_cap.value.view(), selected_name_roi);
        if (ctx.should_stop()) return false;

        std::string combined;
        bool matched = false;
        for (const auto& h : name_hits) {
            if (detail::matches_resident_name_fuzzy(h.text, trimmed)) {
                matched = true;
                break;
            }
            combined += common::trim_ascii(h.text);
        }
        if (!matched && detail::matches_resident_name_fuzzy(combined, trimmed)) {
            matched = true;
        }
        if (matched) {
            selected = true;
            matched_frame = std::move(sel_cap.value);
            break;
        }
    }

    if (!selected) {
        // 严格隐私：日志不回显原始 target_name。
        detail::emit_warn(ctx, "未在地图友邻栏中找到指定目标");
        return false;
    }

    // 3. 命中后点击右侧追踪按钮（若已显示「取消寻找/取消追踪」则绝不误点取消）。
    const auto btn_hits = detail::ocr_roi(ctx, matched_frame.view(), track_btn_roi);
    if (ctx.should_stop()) return false;
    if (!detail::find_ocr_any(btn_hits, {"取消寻找", "取消追踪", "取消"}).has_value()) {
        const auto track_hit = detail::find_ocr_any(
            btn_hits, {"寻找友邻", "追踪", "前往", "定位", "寻找"});
        detail::click_hit_or(ctx, track_hit, track_btn_roi.center());
        nav::sleep_interruptible(ctx, 0.65);
    }

    // 若点击追踪后游戏已自动收起地图回到主世界 HUD，解除 RAII 重复关闭点击。
    if (!ctx.should_stop()) {
        if (auto after_cap = ctx.frames->capture(); after_cap.ok()) {
            const ImageView afv = after_cap.value.view();
            const bool hud_back = (ctx.hud_probe && ctx.hud_probe->is_idle_hud(afv, *ctx.mapper)) ||
                                  detail::is_already_tracking_on_hud(ctx, afv, trimmed);
            if (hud_back) map_guard.dismiss();
        }
    }
    return !ctx.should_stop();
}

} // namespace petit
