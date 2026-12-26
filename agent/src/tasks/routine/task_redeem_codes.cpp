#include "routine_common.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "petit/account_uid_reader.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"
#include "petit/runtime_file_utils.hpp"

namespace petit {

namespace detail {

// 仅基于可识别文本归类兑换码内联红字结果；无法识别时保持 Unknown 归入可重试队列，绝不强判 TerminalFailed。
RedeemStatus classify_redeem_inline_error_status(std::string_view err_text) {
    return ClaimVision::classify_redeem_result(err_text);
}

} // namespace detail

namespace {

bool is_submit_ready_text(std::string_view text) {
    if (text.find("兑换") == std::string_view::npos) return false;
    if (text.find("（") != std::string_view::npos || text.find("）") != std::string_view::npos) return false;
    for (char c : text) {
        if (std::isdigit(static_cast<unsigned char>(c)) || c == 's' || c == 'S' || c == '(' || c == ')') {
            return false;
        }
    }
    return true;
}

std::string normalize_redeem_key_upper(std::string_view sv) {
    std::string key(common::trim_ascii_view(sv));
    for (char& c : key) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return key;
}

std::string join_codes_preview(const std::vector<std::string>& items, std::size_t max_show = 6) {
    if (items.empty()) return {};
    std::string out;
    const std::size_t n = std::min(items.size(), max_show);
    for (std::size_t i = 0; i < n; ++i) {
        if (i > 0) out += ", ";
        out += items[i];
    }
    if (items.size() > max_show) {
        out += " 等共" + std::to_string(items.size()) + "个";
    }
    return out;
}

// 兑换码分账号哈希同步事件（仅携带单向 SHA-256 截断哈希键，严禁包含明文 UID）。
void emit_redeem_account_metric(TaskContext& ctx, std::string_view account_hash) {
    if (!ctx.log || account_hash.empty()) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", "redeem_codes");
    obj.set("phase", "redeem_account");
    obj.set("account_hash", std::string(account_hash));
    detail::emit_metric_json(ctx, obj);
}

void emit_redeem_outcome_metric(TaskContext& ctx,
                                std::string_view account_hash,
                                std::string_view code,
                                std::string_view outcome) {
    if (!ctx.log || code.empty() || outcome.empty()) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", "redeem_codes");
    obj.set("phase", "redeem_outcome");
    obj.set("account_hash", account_hash.empty() ? std::string("default") : std::string(account_hash));
    obj.set("code", std::string(code));
    obj.set("outcome", std::string(outcome));
    detail::emit_metric_json(ctx, obj);
}

// 从右下角 HUD 水印提取带显式标签（UID:/ID:）的严格 9 位 UID 并立即单向哈希；
// 过滤低置信度碎框、按 x 坐标排序拼接以兼容拆框 OCR，拒绝把 6-8 位碎片/普通数字误哈希成幽灵账号桶。
std::optional<std::string> detect_hashed_account_key(TaskContext& ctx, const ImageView& fv) {
    if (!ctx.ocr || !ctx.mapper || fv.empty()) return std::nullopt;
    const Rect uid_roi = detail::map_720(*ctx.mapper, 1020, 680, 260, 40);
    const auto hits = detail::ocr_roi(ctx, fv, uid_roi);
    std::vector<std::pair<int, std::string>> ordered;
    ordered.reserve(hits.size());
    for (const auto& h : hits) {
        if (h.score < AccountUidReader::kMinOcrScore) continue;
        const std::string compacted = common::compact_ascii_ws(h.text);
        if (compacted.empty()) continue;
        ordered.emplace_back(h.box.x, compacted);
    }
    if (ordered.empty()) return std::nullopt;

    std::stable_sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
        return a.first < b.first;
    });
    std::vector<std::string> texts;
    texts.reserve(ordered.size());
    for (const auto& item : ordered) {
        texts.push_back(item.second);
    }

    UidTextMatch parsed = AccountUidReader::parse_uid_from_texts(texts);
    if (parsed.status != AccountUidStatus::Recognized || parsed.uid.empty()) {
        return std::nullopt;
    }
    const std::string hashed = hash_account_uid_for_storage(parsed.uid);
    parsed.uid.assign(parsed.uid.size(), '0');
    if (hashed.empty()) return std::nullopt;
    return hashed;
}

bool is_already_redeemed_detail(std::string_view text) {
    static constexpr std::array<std::string_view, 7> kAlreadyKws = {
        "兑换成功", "已被使用", "已使用", "已兑换", "已领取", "重复兑换", "重复",
    };
    return common::contains_any(text, kAlreadyKws);
}

// 统一在设置页点击「账号」图标（兼容手机左侧竖排与 PC 顶部横排导航栏）。
Point resolve_settings_account_point(TaskContext& ctx,
                                     const ImageView& fv,
                                     const Rect& left_rail_roi,
                                     const Rect& top_pill_roi,
                                     const Point& fallback_pt,
                                     double s,
                                     bool* out_matched_tpl = nullptr) {
    Point pt = fallback_pt;
    if (out_matched_tpl) *out_matched_tpl = false;
    if (ctx.vision) {
        if (auto found = ctx.vision->claim.find_settings_account(fv, left_rail_roi, s, 0.72); found) {
            pt = *found;
            if (out_matched_tpl) *out_matched_tpl = true;
        } else if (auto found_pc = ctx.vision->claim.find_settings_account(fv, top_pill_roi, s, 0.72); found_pc) {
            pt = *found_pc;
            if (out_matched_tpl) *out_matched_tpl = true;
        }
    }
    return pt;
}

} // namespace

RedeemCodesConfig RedeemCodesConfig::from_json(std::string_view json_text) {
    RedeemCodesConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;
    if (const auto* v = obj.find("use_builtin"); v && v->is_bool()) cfg.use_builtin = v->as_bool();
    if (const auto* v = obj.find("custom_codes"); v && v->is_string()) cfg.custom_codes = v->as_string();
    if (const auto* v = obj.find("online_codes"); v && v->is_string()) cfg.online_codes = v->as_string();
    if (const auto* v = obj.find("skip_codes"); v && v->is_string()) cfg.skip_codes = v->as_string();
    return cfg;
}

std::string hash_account_uid_for_storage(std::string_view raw_text) {
    std::string best_digits;
    std::string cur;
    auto commit = [&]() {
        if (cur.size() >= 6 && cur.size() <= 18 && cur.size() > best_digits.size()) {
            best_digits = cur;
        }
        cur.clear();
    };
    for (char c : raw_text) {
        if (c >= '0' && c <= '9') cur.push_back(c);
        else commit();
    }
    commit();
    if (best_digits.empty()) return {};
    const std::string digest = sha256_hex_lower("petit-uid-v1:" + best_digits);
    best_digits.assign(best_digits.size(), '0');
    return (digest.size() < 16) ? std::string{} : ("acct_" + digest.substr(0, 16));
}

std::string mask_redeem_code_for_log(std::string_view code) {
    code = common::trim_ascii_view(code);
    if (code.empty()) return {};
    if (code.size() <= 4) return "***";
    std::string out;
    out.reserve(7);
    out.append(code.substr(0, 2));
    out.append("***");
    out.append(code.substr(code.size() - 2));
    return out;
}

std::vector<std::string> load_builtin_redeem_codes(const ResourceResolver* resolver) {
    constexpr std::size_t kMaxRedeemCodesFileBytes = 1u * 1024u * 1024u;
    std::vector<std::string> out;
    if (!resolver) return out;
    const auto path = resolver->resolve_data("redeem_codes.json");
    if (!path.has_value()) return out;

    std::string text;
    if (!common::read_bounded_file(*path, kMaxRedeemCodesFileBytes, text)) return out;
    auto parsed = parse_json(text);
    if (!parsed.ok()) return out;

    const JsonValue* arr = parsed.value.is_array()
                               ? &parsed.value
                               : (parsed.value.is_object() ? parsed.value.find("codes") : nullptr);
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
    auto push_code = [&](std::string_view raw) {
        std::string code = common::trim_ascii(raw);
        if (code.empty()) return;
        const std::string key = normalize_redeem_key_upper(code);
        if (key.empty() || skip_set.count(key) > 0) return;
        if (seen.insert(key).second) merged.push_back(std::move(code));
    };
    if (cfg.use_builtin) {
        const auto online_list = split_keyword_list(cfg.online_codes);
        if (!online_list.empty()) {
            for (const auto& c : online_list) push_code(c);
        } else {
            for (const auto& c : load_builtin_redeem_codes(resolver)) push_code(c);
        }
    }
    for (const auto& c : split_keyword_list(cfg.custom_codes)) push_code(c);
    return merged;
}

// ---- PetitRedeemCodes ----
RedeemCodesResult run_redeem_codes(TaskContext& ctx, const RedeemCodesConfig& cfg) {
    RedeemCodesResult res{};
    if (ctx.should_stop()) {
        res.ok = false;
        res.message = "批量兑换已停止";
        return res;
    }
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

    const Rect modal_title_roi = detail::map_720(*ctx.mapper, 440, 140, 400, 105);
    const Rect modal_title_wide_roi = detail::map_720(*ctx.mapper, 340, 100, 600, 200);
    auto is_modal_open = [&](const ImageView& fv) {
        return detail::find_ocr_roi(ctx, fv, modal_title_roi,
                                    {"请输入兑换码", "输入兑换码", "請輸入兌換碼", "輸入兌換碼"})
                   .has_value() ||
               detail::find_ocr_roi(ctx, fv, modal_title_wide_roi,
                                    {"请输入兑换码", "输入兑换码", "請輸入兌換碼", "輸入兌換碼"})
                   .has_value();
    };
    auto close_modal_if_open = [&]() {
        if (auto ec = ctx.frames->capture(); ec.ok() && !ec.value.empty() && is_modal_open(ec.value.view())) {
            const Point close_modal = detail::map_pt_720(*ctx.mapper, 900, 177);
            (void)ctx.touch->click(close_modal.x, close_modal.y);
            ctx.clock->sleep_s(0.45);
            if (auto ec2 = ctx.frames->capture(); ec2.ok() && !ec2.value.empty() && is_modal_open(ec2.value.view())) {
                const Point close_modal_pc = detail::map_pt_720(*ctx.mapper, 859, 212);
                (void)ctx.touch->click(close_modal_pc.x, close_modal_pc.y);
                ctx.clock->sleep_s(0.45);
            }
        }
    };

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
        // 声明式入口可能已打开兑换码弹窗：待兑为空时先关弹窗，便于后续 PetitUi_ReturnWorldHud 干净退回主世界。
        close_modal_if_open();
        res.ok = true;
        res.message = (skipped_cnt > 0)
                          ? ("共 " + std::to_string(skipped_cnt) + " 个兑换码均已记录兑换过，无需重复兑换")
                          : "无待兑换码（请开启内置码或填写自定义兑换码）";
        return res;
    }
    const int total_codes = static_cast<int>(codes.size());
    detail::emit_info(ctx, "开始批量兑换礼包码：待兑换共 " + std::to_string(total_codes) +
                               " 个（" + (using_online ? "在线同步 " : "内置 ") + std::to_string(catalog_cnt) +
                               " 个，自定义 " + std::to_string(custom_cnt) + " 个，已去重" +
                               (skipped_cnt > 0 ? ("，已跳过 " + std::to_string(skipped_cnt) + " 个已记录码") : "") +
                               "）");

    routine::sync_claim_vision_from_resolver(ctx.resolver);
    const auto prof = routine::load_routine_profile(ctx);
    const auto sec = prof.root().section("redeem_codes");
    const double s = std::max(0.25, ctx.mapper->scale());
    const Rect settings_hdr_roi = sec.read_mapped_rect720(*ctx.mapper, "settings_hdr_roi", 40, 15, 220, 85);
    const Rect settings_left_rail_roi = detail::map_720(*ctx.mapper, 20, 95, 100, 420);
    const Rect settings_top_pill_roi = detail::map_720(*ctx.mapper, 485, 10, 315, 75);
    const Rect go_roi = sec.read_mapped_rect720(*ctx.mapper, "go_roi", 900, 165, 300, 145);
    const Rect submit_roi = sec.read_mapped_rect720(*ctx.mapper, "submit_roi", 490, 405, 300, 95);
    const Rect result_dlg_roi = detail::map_720(*ctx.mapper, 340, 140, 600, 380);
    const Rect result_txt_roi = sec.read_mapped_rect720(*ctx.mapper, "result_txt_roi", 380, 210, 520, 200);
    const Rect confirm_roi = sec.read_mapped_rect720(*ctx.mapper, "confirm_roi", 490, 405, 300, 105);
    const Rect inline_err_roi = detail::map_720(*ctx.mapper, 420, 225, 440, 68);
    const Point account_fb = sec.read_mapped_point720(*ctx.mapper, "account_fallback_pt", 70.0, 436.0);
    const Point settings_fb = sec.read_mapped_point720(*ctx.mapper, "settings_fallback_pt", 200.0, 653.0);
    const Point go_fb = sec.read_mapped_point720(*ctx.mapper, "go_fallback_pt", 1054.0, 253.0);
    const Point clear_pt = sec.read_mapped_point720(*ctx.mapper, "clear_pt", 750.0, 313.0);
    const Point input_pt = sec.read_mapped_point720(*ctx.mapper, "input_pt", 580.0, 313.0);
    const Point confirm_fb = sec.read_mapped_point720(*ctx.mapper, "confirm_fallback_pt", 640.0, 458.0);
    const double submit_cooldown_s = sec.read_double("submit_cooldown_s", 5.2, 0.5, 30.0);
    const double submit_wait_s = sec.read_double("submit_wait_s", 10.5, 1.0, 60.0);
    const double result_wait_s = sec.read_double("result_wait_s", 4.5, 0.5, 30.0);

    auto is_in_settings = [&](const ImageView& fv) {
        return detail::find_ocr_roi(
                   ctx, fv, settings_hdr_roi,
                   {"设置", "账号", "控制", "画面", "声音", "语言", "設定", "帳號", "畫面", "聲音", "語言"})
            .has_value();
    };
    auto is_in_account = [&](const ImageView& fv) {
        return detail::find_ocr_roi(ctx, fv, settings_hdr_roi, {"账号", "帳號"}).has_value() ||
               detail::find_ocr_roi(ctx, fv, go_roi, {"前往兑换", "前往兌換"}).has_value();
    };

    bool opened_from_phone = false;
    bool opened_from_settings = false;
    NetworkReconnectGuard net_guard{};
    bool network_fatal_triggered = false;
    auto check_redeem_net = [&](const ImageView& fv, bool throttled) -> int {
        return routine::check_network_result(
            ctx, net_guard, fv, res, nullptr, throttled, throttled, &network_fatal_triggered);
    };

    // 导航至兑换码弹窗：手机 -> 设置 -> 账号 -> 前往兑换。
    auto cap = ctx.frames->capture();
    if (!cap.ok()) { res.ok = false; res.message = "截屏失败: " + cap.error; return res; }
    if (check_redeem_net(cap.value.view(), /*throttled=*/true) < 0) return res;

    std::optional<std::string> detected_account = detect_hashed_account_key(ctx, cap.value.view());
    if (detected_account.has_value()) {
        res.account_hash = *detected_account;
        emit_redeem_account_metric(ctx, res.account_hash);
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

            // 手机面板空白加载期保护：等待设置齿轮模板或完整手机内容渲染（最长 5.0s）。
            std::optional<Point> gear_pt;
            const bool has_gear_tpl = (ctx.vision != nullptr && ctx.vision->claim.has_phone_settings_template());
            const double load_deadline = ctx.clock->now_s() + 5.0;
            while (!ctx.should_stop() && ctx.clock->now_s() < load_deadline) {
                auto pc = ctx.frames->capture();
                if (!pc.ok()) { res.ok = false; res.message = "截屏失败: " + pc.error; return res; }
                const ImageView pfv = pc.value.view();
                if (has_gear_tpl) {
                    if (auto found = ctx.vision->claim.find_phone_settings(pfv, *ctx.mapper, 0.74); found) {
                        gear_pt = *found;
                        break;
                    }
                } else if (detail::is_phone_menu_open(ctx, pfv)) {
                    break;
                }
                if (detail::is_main_world_hud(ctx, pfv) && !detail::open_phone_menu(ctx)) break;
                ctx.clock->sleep_s(0.25);
            }
            if (ctx.should_stop()) { res.ok = false; res.message = "已手动停止（等待手机界面加载中断）"; return res; }
            Point set_pt = settings_fb;
            if (gear_pt.has_value()) {
                set_pt = *gear_pt;
            } else {
                auto check_pc = ctx.frames->capture();
                if (!check_pc.ok() || !detail::is_phone_menu_open(ctx, check_pc.value.view())) {
                    res.ok = false;
                    res.message = "手机界面未渲染出内容（空白加载帧），已安全返回。";
                    detail::emit_warn(ctx, res.message);
                    return res;
                }
            }
            (void)ctx.touch->click(set_pt.x, set_pt.y);
            for (int poll = 0; poll < 5; ++poll) {
                if (ctx.should_stop()) { res.ok = false; res.message = "已手动停止（进入设置中断）"; return res; }
                ctx.clock->sleep_s(0.30);
                if (auto sc_wait = ctx.frames->capture(); sc_wait.ok() && is_in_settings(sc_wait.value.view())) break;
            }
        }
        opened_from_settings = true;
        auto sc = ctx.frames->capture();
        if (!sc.ok()) { res.ok = false; res.message = "截屏失败: " + sc.error; return res; }
        if (!is_in_account(sc.value.view())) {
            detail::emit_info(ctx, "已进入设置，正在切换到「账号」页……");
            bool matched_tpl = false;
            const Point acct_pt = resolve_settings_account_point(
                ctx, sc.value.view(), settings_left_rail_roi, settings_top_pill_roi, account_fb, s, &matched_tpl);
            (void)ctx.touch->click(acct_pt.x, acct_pt.y);
            bool acct_ok = false;
            for (int poll = 0; poll < 4; ++poll) {
                if (ctx.should_stop()) { res.ok = false; res.message = "已手动停止（切换账号页中断）"; return res; }
                ctx.clock->sleep_s(0.30);
                if (auto ac = ctx.frames->capture(); ac.ok() && is_in_account(ac.value.view())) {
                    acct_ok = true;
                    break;
                }
            }
            if (!acct_ok && !matched_tpl) {
                const Point pc_acct = detail::map_pt_720(*ctx.mapper, 751, 44);
                (void)ctx.touch->click(pc_acct.x, pc_acct.y);
                ctx.clock->sleep_s(0.6);
            }
        }

        auto gc = ctx.frames->capture();
        if (!gc.ok()) { res.ok = false; res.message = "截屏失败: " + gc.error; return res; }
        if (!detected_account.has_value()) {
            if (detected_account = detect_hashed_account_key(ctx, gc.value.view()); detected_account.has_value()) {
                res.account_hash = *detected_account;
                emit_redeem_account_metric(ctx, res.account_hash);
            }
        }
        detail::emit_info(ctx, "正在点击「前往兑换」打开输入弹窗……");
        auto go = detail::find_ocr_roi(ctx, gc.value.view(), go_roi, {"前往兑换"});
        detail::click_hit_or(ctx, go, go_fb);

        bool modal_ok = false;
        for (int poll = 0; poll < 5; ++poll) {
            if (ctx.should_stop()) { res.ok = false; res.message = "已手动停止（打开兑换弹窗中断）"; return res; }
            ctx.clock->sleep_s(0.30);
            cap = ctx.frames->capture();
            if (cap.ok() && is_modal_open(cap.value.view())) { modal_ok = true; break; }
        }
        if (!modal_ok) { res.ok = false; res.message = "未能打开兑换码输入弹窗"; return res; }
        detail::emit_info(ctx, "已打开兑换码输入弹窗，开始逐个兑换");
    }

    auto ensure_modal_open_for_next = [&](bool& reopened_out) -> bool {
        reopened_out = false;
        auto mc = ctx.frames->capture();
        if (!mc.ok() || mc.value.empty()) return false;
        if (check_redeem_net(mc.value.view(), /*throttled=*/true) < 0) return false;
        if (is_modal_open(mc.value.view())) return true;

        Image cur_img = std::move(mc.value);
        if (!is_in_account(cur_img.view()) && is_in_settings(cur_img.view())) {
            const Point acct_pt = resolve_settings_account_point(
                ctx, cur_img.view(), settings_left_rail_roi, settings_top_pill_roi, account_fb, s);
            (void)ctx.touch->click(acct_pt.x, acct_pt.y);
            for (int poll = 0; poll < 4 && !ctx.should_stop(); ++poll) {
                ctx.clock->sleep_s(0.30);
                auto ac = ctx.frames->capture();
                if (!ac.ok() || ac.value.empty()) return false;
                cur_img = std::move(ac.value);
                if (is_modal_open(cur_img.view())) { reopened_out = true; return true; }
                if (is_in_account(cur_img.view())) break;
            }
        }
        if (ctx.should_stop() || !is_in_account(cur_img.view())) return false;
        detail::emit_info(ctx, "兑换弹窗已关闭，正在重新点击「前往兑换」打开输入弹窗……");
        auto go_btn = detail::find_ocr_roi(ctx, cur_img.view(), go_roi, {"前往兑换"});
        detail::click_hit_or(ctx, go_btn, go_fb);
        for (int poll = 0; poll < 5 && !ctx.should_stop(); ++poll) {
            ctx.clock->sleep_s(0.30);
            if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty() && is_modal_open(rc.value.view())) {
                reopened_out = true;
                return true;
            }
        }
        return false;
    };

    auto format_tally = [&]() {
        const int rem = std::max(0, total_codes - res.total_attempted);
        return "｜成功 " + std::to_string(res.succeeded) +
               " / 已兑换或失效 " + std::to_string(res.already_or_invalid) +
               " / 失败待重试 " + std::to_string(res.retryable_errors) +
               " / 待兑换 " + std::to_string(rem);
    };
    auto record_retryable = [&](const std::string& tag, const std::string& code, std::string_view reason) {
        ++res.total_attempted;
        ++res.retryable_errors;
        res.retryable_codes.push_back(code);
        detail::emit_warn(ctx, tag + mask_redeem_code_for_log(code) + " → " + std::string(reason) + format_tally());
    };

    bool stopped_by_user = false;
    bool capture_failed_in_loop = false;
    double last_submit_at = -1e9;

    for (std::size_t idx = 0; idx < codes.size(); ++idx) {
        PETIT_OP_ROUND(ctx);
        PETIT_OP_SPAN(common::OpCategory::Action, "redeem_code");
        if (ctx.should_stop()) { stopped_by_user = true; break; }
        const std::string& code = codes[idx];
        const std::string masked_code = mask_redeem_code_for_log(code);
        const std::string tag = "[" + std::to_string(idx + 1) + "/" + std::to_string(total_codes) + "] ";

        bool modal_reopened = false;
        if (idx > 0) {
            if (!ensure_modal_open_for_next(modal_reopened)) {
                if (network_fatal_triggered || !res.ok) break;
                if (ctx.should_stop()) { stopped_by_user = true; break; }
                record_retryable(tag, code, "兑换弹窗已关闭且未能重新打开（已跳过提交，待重试）");
                continue;
            }
            if (!modal_reopened) {
                (void)ctx.touch->click(clear_pt.x, clear_pt.y);
                ctx.clock->sleep_s(0.25);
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
            record_retryable(tag, code, "输入失败（待重试）");
            continue;
        }
        ctx.clock->sleep_s(0.30);
        (void)routine::dismiss_unity_keyboard_bar(ctx);
        if (ctx.should_stop()) { stopped_by_user = true; break; }

        // 等待弹窗就绪、跨条 5s 冷却届满且提交按钮无倒计时数字（最长 10.5s）。
        std::optional<OcrHit> submit_hit;
        bool submit_capture_failed = false, modal_seen = false, logged_cd = false, tried_blank_dismiss = false;
        int submit_absent_polls = 0;
        const double wait_start = ctx.clock->now_s();
        const double wait_deadline = wait_start + submit_wait_s;
        while (ctx.clock->now_s() <= wait_deadline && !ctx.should_stop()) {
            auto sc = ctx.frames->capture();
            if (!sc.ok() || sc.value.empty()) { submit_capture_failed = true; break; }
            const ImageView sfv = sc.value.view();
            if (check_redeem_net(sfv, /*throttled=*/true) < 0) break;
            if (is_modal_open(sfv)) {
                modal_seen = true;
                const double now_poll = ctx.clock->now_s();
                const bool in_cd = (last_submit_at > -1e8) && ((now_poll - last_submit_at) < submit_cooldown_s);
                bool any_submit_text = false;
                for (const auto& h : detail::ocr_roi(ctx, sfv, submit_roi)) {
                    if (h.text.find("兑换") != std::string::npos) any_submit_text = true;
                    if (!h.box.empty() && is_submit_ready_text(h.text)) {
                        if (!in_cd) { submit_hit = h; break; }
                        if (!logged_cd) {
                            logged_cd = true;
                            const double rem_cd = std::max(0.1, submit_cooldown_s - (now_poll - last_submit_at));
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
                    ++submit_absent_polls;
                    if (routine::dismiss_unity_keyboard_bar_on_frame(ctx, sfv, /*allow_wide_right_scan=*/true)) {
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

        if (submit_capture_failed || !submit_hit.has_value() || submit_hit->box.empty()) {
            const char* skip_reason =
                submit_capture_failed
                    ? "等待提交截屏失败（已跳过提交，待重试）"
                    : (!modal_seen ? "兑换弹窗未就绪或已关闭（已跳过提交，待重试）"
                                   : "提交按钮冷却未结束或未识别（已跳过提交，待重试）");
            record_retryable(tag, code, skip_reason);
            if (submit_capture_failed) { capture_failed_in_loop = true; break; }
            continue;
        }
        const Point submit_pt = submit_hit->box.center();
        if (!ctx.touch->click(submit_pt.x, submit_pt.y)) {
            record_retryable(tag, code, "提交按钮点击失败（待重试）");
            continue;
        }
        last_submit_at = ctx.clock->now_s();

        // 轮询结果（最长 4.5s）：① 弹窗提示；② 内联红字提示。
        RedeemStatus status = RedeemStatus::Unknown;
        std::string detail_text;
        bool result_capture_failed = false;
        bool saw_unclassified_inline_red = false;
        const double res_deadline = ctx.clock->now_s() + result_wait_s;
        while (ctx.clock->now_s() <= res_deadline && !ctx.should_stop()) {
            ctx.clock->sleep_s(0.35);
            auto rc = ctx.frames->capture();
            if (!rc.ok() || rc.value.empty()) { result_capture_failed = true; break; }
            const ImageView fv = rc.value.view();
            if (check_redeem_net(fv, /*throttled=*/true) < 0) break;

            const auto dlg_hits = detail::ocr_roi(ctx, fv, result_dlg_roi);
            if (detail::find_ocr_any(dlg_hits, {"兑换提示", "确认", "确定", "兑换成功"}).has_value()) {
                // 提交后首帧可能落入 2.0s 节流窗内；点确认前必须非节流复核顶号/断线弹窗。
                if (check_redeem_net(fv, /*throttled=*/false) != 0) break;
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
                for (const auto& h : detail::ocr_roi(ctx, fv, inline_err_roi)) err_txt += h.text;
                detail_text = err_txt;
                status = detail::classify_redeem_inline_error_status(err_txt);
                saw_unclassified_inline_red = (status == RedeemStatus::Unknown);
                break;
            }
        }
        if (network_fatal_triggered || !res.ok) break;
        if (ctx.should_stop() && status == RedeemStatus::Unknown) { stopped_by_user = true; break; }

        if (status == RedeemStatus::Success) {
            ++res.total_attempted;
            ++res.succeeded;
            res.succeeded_codes.push_back(code);
            emit_redeem_outcome_metric(ctx, res.account_hash, code, "redeemed");
            detail::emit_ok(ctx, tag + masked_code + " → 兑换成功" + format_tally());
        } else if (status == RedeemStatus::TerminalFailed) {
            ++res.total_attempted;
            ++res.already_or_invalid;
            res.terminal_codes.push_back(code);
            emit_redeem_outcome_metric(
                ctx, res.account_hash, code, is_already_redeemed_detail(detail_text) ? "redeemed" : "invalid");
            detail::emit_warn(
                ctx, tag + masked_code + " → " + (detail_text.empty() ? "已兑换或失效" : detail_text) + format_tally());
        } else {
            const std::string unk_note =
                result_capture_failed
                    ? "（结果轮询截屏失败）"
                    : (saw_unclassified_inline_red
                           ? (detail_text.empty() ? "（检测到红字提示但未能识别，归入待重试）"
                                                  : ("（红字未分类：" + detail_text + "，归入待重试）"))
                           : (detail_text.empty() ? "（未识别到结果提示）" : ("（" + detail_text + "）")));
            record_retryable(tag, code, "失败/待重试" + unk_note);
            if (result_capture_failed) { capture_failed_in_loop = true; break; }
        }
    }

    if (!stopped_by_user && !capture_failed_in_loop) {
        close_modal_if_open();
        if (opened_from_settings && !ctx.should_stop()) {
            (void)detail::close_subapp_and_phone_to_world(ctx, is_in_settings, opened_from_phone, 0.74);
        } else if (opened_from_phone && !ctx.should_stop()) {
            (void)detail::close_phone_menu(ctx);
        }
    }

    if (network_fatal_triggered) return res;
    const int remaining = std::max(0, total_codes - res.total_attempted);
    std::string head = "批量兑换完成";
    if (stopped_by_user || ctx.should_stop()) { res.ok = false; head = "批量兑换已停止"; }
    else if (capture_failed_in_loop) { res.ok = false; head = "批量兑换因截屏失败中断"; }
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
    if (!res.succeeded_codes.empty()) res.message += "｜成功码: " + join_codes_preview(mask_code_list(res.succeeded_codes));
    if (!res.retryable_codes.empty()) res.message += "｜待重试: " + join_codes_preview(mask_code_list(res.retryable_codes));
    return res;
}

} // namespace petit
