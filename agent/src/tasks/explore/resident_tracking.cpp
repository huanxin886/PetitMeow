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
#include "petit/common/vision/color.hpp"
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
            const double luma = common::luma_rec601(p[0], p[1], p[2]);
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

bool start_mobile_map_tracking(TaskContext& ctx,
                               std::string_view target_name,
                               MapTrackingFailure* out_failure) {
    auto fail_with = [&](MapTrackingFailure reason) noexcept -> bool {
        if (out_failure != nullptr) {
            *out_failure = reason;
        }
        return false;
    };
    if (out_failure != nullptr) {
        *out_failure = MapTrackingFailure::None;
    }
    if (ctx.recheck_stopped()) return fail_with(MapTrackingFailure::Stopped);
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) return fail_with(MapTrackingFailure::MapOpenFailed);
    const std::string trimmed = common::trim_ascii(target_name);
    if (trimmed.empty()) return fail_with(MapTrackingFailure::InvalidTarget);

    const Rect tabs_roi = detail::map_720(*ctx.mapper, 50.0, 465.0, 440.0, 95.0);
    auto init_cap = ctx.frames->capture();
    if (!init_cap.ok()) {
        return fail_with(ctx.recheck_stopped() ? MapTrackingFailure::Stopped : MapTrackingFailure::MapOpenFailed);
    }
    const ImageView init_fv = init_cap.value.view();
    // 已打开对话气泡时拒绝开 M 图（先排除大地图底部奶白页签条被误判为对话气泡）。
    if (DialogueDetector::has_cream_bubble_body(init_fv, *ctx.mapper)) {
        const bool looks_like_map = detail::find_ocr_roi(ctx, init_fv, tabs_roi, {"友邻", "设施", "房屋"}).has_value();
        if (ctx.recheck_stopped()) return fail_with(MapTrackingFailure::Stopped);
        if (!looks_like_map) return fail_with(MapTrackingFailure::DialogueOpen);
    }
    if (detail::is_already_tracking_on_hud(ctx, init_fv, trimmed)) return true;
    if (ctx.recheck_stopped()) return fail_with(MapTrackingFailure::Stopped);

    nav::MapOpenFailure open_failure = nav::MapOpenFailure::None;
    if (!nav::open_mobile_map(ctx, 1.35, nullptr, &open_failure)) {
        if (open_failure == nav::MapOpenFailure::Stopped || ctx.recheck_stopped()) {
            return fail_with(MapTrackingFailure::Stopped);
        }
        detail::emit_warn(ctx, "未能打开移动端大地图，跳过自动追踪");
        const bool indoor_unavailable =
            open_failure == nav::MapOpenFailure::ServiceUnavailableIndoor ||
            open_failure == nav::MapOpenFailure::MapRejectedIndoor;
        return fail_with(indoor_unavailable
                             ? MapTrackingFailure::ServiceUnavailableIndoor
                             : MapTrackingFailure::MapOpenFailed);
    }

    // RAII 关闭地图浮层守卫：始终点击右上角关闭钮，严禁发送 Android keyevent 4。
    auto map_guard = common::make_scope_guard(
        [&ctx]() { (void)nav::close_mobile_map(ctx); },
        [&ctx](std::string_view err) {
            detail::emit_warn(ctx, std::string("关闭移动端大地图守卫异常: ") + std::string(err));
        });

    if (ctx.should_stop()) return false;

    // PR #1044：大地图「友邻」页签校验重试、横向翻页与无 PII 结构化诊断。
    constexpr double kMobilePortraitY = 602.0;
    constexpr std::array<double, 9> kMobilePortraitXs = {
        148.0, 260.0, 372.0, 484.0, 596.0, 708.0, 820.0, 932.0, 1044.0,
    };
    constexpr int kMapTabSwitchMaxAttempts = 3;
    constexpr int kMapTabReswitchMaxRetries = 2;
    constexpr int kMapPortraitMaxPages = 5;
    constexpr double kMapPortraitScrollMinDiff = 2.5;

    const Point resident_tab_fb = detail::map_pt_720(*ctx.mapper, 152.0, 497.0);
    const Rect selected_name_roi = detail::map_720(*ctx.mapper, 960.0, 260.0, 310.0, 240.0);
    const Rect track_btn_roi = detail::map_720(*ctx.mapper, 960.0, 475.0, 310.0, 115.0);
    const Rect portrait_diff_roi = detail::map_720(*ctx.mapper, 30.0, kMobilePortraitY - 28.0, 1020.0, 56.0);

    auto roi_mean_abs_diff = [](const ImageView& a, const ImageView& b, const Rect& roi) -> double {
        if (a.empty() || b.empty() || a.width() != b.width() || a.height() != b.height() ||
            a.channels() < 3 || b.channels() < 3) {
            return 0.0;
        }
        const Rect r = roi.clamped(a.width(), a.height());
        if (r.empty()) return 0.0;
        const int ca = a.channels();
        const int cb = b.channels();
        double sum = 0.0;
        std::int64_t cnt = 0;
        for (int y = r.y; y < r.bottom(); y += 2) {
            const std::uint8_t* ra = a.row(y);
            const std::uint8_t* rb = b.row(y);
            for (int x = r.x; x < r.right(); x += 2) {
                const std::uint8_t* pa = ra + x * ca;
                const std::uint8_t* pb = rb + x * cb;
                sum += std::abs(static_cast<int>(pa[0]) - static_cast<int>(pb[0])) +
                       std::abs(static_cast<int>(pa[1]) - static_cast<int>(pb[1])) +
                       std::abs(static_cast<int>(pa[2]) - static_cast<int>(pb[2]));
                cnt += 3;
            }
        }
        return cnt > 0 ? (sum / static_cast<double>(cnt)) : 0.0;
    };

    auto ends_with_house = [](std::string_view sv) -> bool {
        const std::string t = common::trim_ascii(sv);
        constexpr std::string_view kHouseSuffix = "的家";
        return t.size() >= kHouseSuffix.size() &&
               t.compare(t.size() - kHouseSuffix.size(), kHouseSuffix.size(), kHouseSuffix) == 0;
    };

    auto detect_card_category = [&](const ImageView& fv,
                                    const std::vector<OcrHit>* name_hits) -> std::string {
        const auto btn_hits = detail::ocr_roi(ctx, fv, track_btn_roi);
        if (ctx.should_stop()) return {};
        if (detail::find_ocr_any(btn_hits, {"寻找友邻"}).has_value()) return "友邻";
        if (detail::find_ocr_any(btn_hits, {"寻找设施"}).has_value()) return "设施";
        if (detail::find_ocr_any(btn_hits, {"寻找房屋"}).has_value()) return "房屋";
        if (name_hits != nullptr) {
            for (const auto& h : *name_hits) {
                if (ends_with_house(h.text)) return "房屋";
            }
        }
        return {};
    };

    bool tab_clicked = false;
    bool tab_ocr_found = false;
    bool tab_confirmed = false;
    int tab_reswitches = 0;
    std::string detected_category;
    int pages_scanned = 0;
    int slots_scanned = 0;
    std::string stop_reason;

    auto format_search_diag = [&]() -> std::string {
        std::string out;
        if (!detected_category.empty() && detected_category != "友邻") {
            out += "页签=停留在「" + detected_category + "」";
        } else if (tab_confirmed) {
            out += "页签=已确认";
        } else if (tab_ocr_found) {
            out += "页签=已点击未校验";
        } else if (tab_clicked) {
            out += "页签=兜底坐标点击";
        } else {
            out += "页签=未识别到「友邻」";
        }
        if (tab_reswitches > 0) {
            out += "，重切=" + std::to_string(tab_reswitches) + "次";
        }
        out += "，扫描=" + std::to_string(pages_scanned) + "页/" + std::to_string(slots_scanned) + "槽";
        if (!stop_reason.empty()) {
            out += "，停止=" + stop_reason;
        }
        return out;
    };

    bool selected = false;
    Image matched_frame;

    for (int tab_pass = 0; tab_pass <= kMapTabReswitchMaxRetries; ++tab_pass) {
        if (ctx.should_stop()) {
            stop_reason = "任务已停止";
            break;
        }
        if (tab_pass > 0) {
            detected_category.clear();
        }

        // 1. 切换底部「友邻」页签（支持 OCR 重试、兜底坐标及卡片类别冲突复核）。
        const int max_tab_attempts = (tab_pass == 0) ? kMapTabSwitchMaxAttempts : 2;
        Image strip_frame;
        bool tab_mismatch_abort = false;
        bool tab_bar_changed = false;
        for (int attempt = 1; attempt <= max_tab_attempts; ++attempt) {
            if (ctx.should_stop()) {
                stop_reason = "任务已停止";
                break;
            }
            auto before_cap = ctx.frames->capture();
            if (!before_cap.ok()) return false;
            const auto tab_hit = detail::find_ocr_roi(ctx, before_cap.value.view(), tabs_roi, {"友邻", "Neighbors"});
            if (ctx.should_stop()) return false;
            if (!tab_hit.has_value()) {
                if (attempt < max_tab_attempts) {
                    nav::sleep_interruptible(ctx, 0.30);
                    continue;
                }
                // 末次未识别到 OCR 文案时兜底移动端已校准坐标 (152, 497)。
                detail::click_hit_or(ctx, std::nullopt, resident_tab_fb);
                tab_clicked = true;
            } else {
                detail::click_hit_or(ctx, tab_hit, resident_tab_fb);
                tab_clicked = true;
                tab_ocr_found = true;
            }
            nav::sleep_interruptible(ctx, 0.45);
            if (ctx.should_stop()) return false;

            auto after_cap = ctx.frames->capture();
            if (!after_cap.ok()) return false;
            const double bar_diff = roi_mean_abs_diff(before_cap.value.view(), after_cap.value.view(), portrait_diff_roi);
            if (bar_diff < kMapPortraitScrollMinDiff) {
                const std::string cat = detect_card_category(after_cap.value.view(), nullptr);
                if (ctx.should_stop()) return false;
                if (cat == "友邻") {
                    tab_confirmed = true;
                    detected_category = "友邻";
                } else if (!cat.empty()) {
                    detected_category = cat;
                    if (attempt < max_tab_attempts) {
                        nav::sleep_interruptible(ctx, 0.30);
                        continue;
                    }
                    tab_mismatch_abort = true;
                    stop_reason = "页签未切换";
                }
            } else {
                tab_bar_changed = true;
                detected_category.clear();
            }
            strip_frame = std::move(after_cap.value);
            break;
        }
        if (ctx.should_stop() || tab_mismatch_abort || strip_frame.empty()) {
            break;
        }

        // 2. 扫描底部 9 个友邻头像槽，超过首屏时向左滑动翻页查找（最多 5 页）。
        std::vector<std::string> seen_names;
        auto has_seen_name = [&](const std::string& n) {
            return std::find(seen_names.begin(), seen_names.end(), n) != seen_names.end();
        };
        bool need_tab_reswitch = false;
        int pass_slots_scanned = 0;

        for (int page_idx = 0; page_idx < kMapPortraitMaxPages; ++page_idx) {
            if (ctx.should_stop()) {
                stop_reason = "任务已停止";
                break;
            }
            ++pages_scanned;
            const ImageView strip_fv = strip_frame.view();

            std::vector<double> occupied_xs;
            for (double sx : kMobilePortraitXs) {
                if (slot_has_portrait(strip_fv, *ctx.mapper, sx, kMobilePortraitY)) {
                    occupied_xs.push_back(sx);
                }
            }

            std::vector<std::string> page_names;
            Image last_check;
            for (double sx : occupied_xs) {
                if (ctx.should_stop()) {
                    stop_reason = "任务已停止";
                    break;
                }
                ++slots_scanned;
                ++pass_slots_scanned;
                const Point slot_pt = detail::map_pt_720(*ctx.mapper, sx, kMobilePortraitY);
                (void)ctx.touch->click(slot_pt.x, slot_pt.y);
                nav::sleep_interruptible(ctx, 0.45);
                if (ctx.should_stop()) return false;

                auto sel_cap = ctx.frames->capture();
                if (!sel_cap.ok()) continue;
                const auto name_hits = detail::ocr_roi(ctx, sel_cap.value.view(), selected_name_roi);
                if (ctx.should_stop()) return false;

                // 先整轮检查是否包含「的家」（防止 OCR 将「艾莎莎尼」与「的家」拆框导致误命中房屋卡）。
                bool looks_like_house = false;
                for (const auto& h : name_hits) {
                    const std::string ht = common::trim_ascii(h.text);
                    if (!ht.empty() && ends_with_house(ht)) {
                        looks_like_house = true;
                        break;
                    }
                }
                std::string combined;
                bool matched = false;
                for (const auto& h : name_hits) {
                    const std::string ht = common::trim_ascii(h.text);
                    if (ht.empty()) continue;
                    if (!looks_like_house && detail::matches_resident_name_fuzzy(ht, trimmed)) {
                        matched = true;
                        break;
                    }
                    combined += ht;
                }
                if (!matched && !looks_like_house && !combined.empty() &&
                    detail::matches_resident_name_fuzzy(combined, trimmed)) {
                    matched = true;
                }
                if (!combined.empty()) {
                    page_names.push_back(combined);
                }
                if (matched) {
                    tab_confirmed = true;
                    selected = true;
                    matched_frame = std::move(sel_cap.value);
                    break;
                }
                if (!tab_confirmed) {
                    const std::string card_cat = detect_card_category(sel_cap.value.view(), &name_hits);
                    if (ctx.should_stop()) return false;
                    if (card_cat == "友邻") {
                        tab_confirmed = true;
                        detected_category = "友邻";
                    } else if (!card_cat.empty()) {
                        detected_category = card_cat;
                        need_tab_reswitch = true;
                        break;
                    }
                }
                last_check = std::move(sel_cap.value);
            }

            if (selected || ctx.should_stop() || need_tab_reswitch) {
                break;
            }

            if (page_idx > 0 && !page_names.empty()) {
                bool any_new = false;
                for (const auto& n : page_names) {
                    if (!has_seen_name(n)) {
                        any_new = true;
                        break;
                    }
                }
                if (!any_new) {
                    stop_reason = "翻页无新项";
                    break;
                }
            }
            for (const auto& n : page_names) {
                if (!has_seen_name(n)) seen_names.push_back(n);
            }

            const bool has_tail_portrait = std::any_of(
                occupied_xs.begin(), occupied_xs.end(),
                [&](double sx) { return sx >= kMobilePortraitXs[7] - 1.0; });
            if (!has_tail_portrait) {
                stop_reason = (!tab_ocr_found && occupied_xs.empty()) ? "未识别到页签" : "单页未满";
                break;
            }
            if (page_idx + 1 >= kMapPortraitMaxPages) {
                stop_reason = "达翻页上限";
                break;
            }

            const Point swipe_start = detail::map_pt_720(*ctx.mapper, 880.0, kMobilePortraitY);
            const Point swipe_end = detail::map_pt_720(*ctx.mapper, 180.0, kMobilePortraitY);
            if (!ctx.touch->swipe(swipe_start.x, swipe_start.y, swipe_end.x, swipe_end.y, 360)) {
                stop_reason = "滑动失败";
                break;
            }
            nav::sleep_interruptible(ctx, 0.45);
            if (ctx.should_stop()) return false;

            auto next_cap = ctx.frames->capture();
            if (!next_cap.ok()) break;
            const ImageView before_swipe_fv = last_check.empty() ? strip_frame.view() : last_check.view();
            if (roi_mean_abs_diff(before_swipe_fv, next_cap.value.view(), portrait_diff_roi) <
                kMapPortraitScrollMinDiff) {
                stop_reason = "列表已到底";
                break;
            }
            strip_frame = std::move(next_cap.value);
        }

        if (selected || ctx.should_stop()) {
            break;
        }
        if (need_tab_reswitch && tab_pass < kMapTabReswitchMaxRetries) {
            ++tab_reswitches;
            continue;
        }
        if (tab_pass == 0 && !tab_confirmed && tab_clicked && !tab_bar_changed && pass_slots_scanned == 0 &&
            tab_pass < kMapTabReswitchMaxRetries) {
            ++tab_reswitches;
            continue;
        }
        if (need_tab_reswitch) {
            stop_reason = "页签未切换";
        }
        break;
    }

    if (!selected) {
        if (ctx.recheck_stopped()) {
            return fail_with(MapTrackingFailure::Stopped);
        }
        // 严格隐私：日志不回显原始 target_name 或玩家名，仅输出结构化页签/页数/停止原因。
        detail::emit_warn(ctx, "未在地图友邻栏中找到指定目标（" + format_search_diag() + "）");
        return fail_with(MapTrackingFailure::TargetNotFound);
    }

    // 3. 命中后点击右侧追踪按钮（若已显示「取消寻找/取消追踪」则绝不误点取消）。
    const auto btn_hits = detail::ocr_roi(ctx, matched_frame.view(), track_btn_roi);
    if (ctx.recheck_stopped()) return fail_with(MapTrackingFailure::Stopped);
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
    if (ctx.recheck_stopped()) return fail_with(MapTrackingFailure::Stopped);
    return true;
}

} // namespace petit
