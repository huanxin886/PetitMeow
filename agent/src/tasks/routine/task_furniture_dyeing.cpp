#include "petit/furniture_dyeing.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/math/stats.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/utf8.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/zh_text.hpp"
#include "../task_internal.hpp"

namespace petit {
namespace {

constexpr int kDarkPanelMaxChannel = 108;
constexpr int kDarkPanelMaxLuma = 96;
constexpr int kDarkPanelMaxChroma = 48;
constexpr double kDarkRunMinCoverage = 0.20;
constexpr double kPaletteMinDarkRatio = 0.24;
constexpr double kGoldSelectedMinRatio = 0.18;
constexpr int kGoldSelectedMinSides = 3;
constexpr double kGoldLeadMargin = 0.06;

constexpr std::array<std::string_view, 24> kExtraUnsafeKeywords = {
    "星钻",
    "星光结晶",
    "奇物商城",
    "格连商店",
    "前往商城",
    "前往购买",
    "购买色彩罐头",
    "购买染料",
    "补充星钻",
    "祈愿",
    "抽取",
    "全部出售",
    "预计获得",
    "出售物品",
    "收购",
    "回收",
    "shop",
    "store",
    "recharge",
    "purchase",
    "buy",
    "diamond",
    "gem",
    "top up",
};

constexpr std::array<std::string_view, 13> kInsufficientKeywords = {
    "色彩罐头不足",
    "色彩罐头数量不足",
    "罐头数量不足",
    "罐头不足",
    "缺少色彩罐头",
    "没有色彩罐头",
    "染色币不足",
    "染料不足",
    "颜料不足",
    "材料不足",
    "数量不足",
    "insufficient",
    "not enough",
};

constexpr std::array<std::string_view, 6> kSameColorKeywords = {
    "已是当前颜色",
    "当前已选择该颜色",
    "相同颜色",
    "颜色未变化",
    "无需染色",
    "same color",
};

constexpr std::array<std::string_view, 6> kBackpackTabHeaders = {
    "消耗品", "种植及材料", "生物", "服装", "家具", "其他",
};

constexpr std::array<std::string_view, 7> kConfirmButtonExactWords = {
    "应用", "确认", "确定", "确认染色", "应用染色", "apply", "confirm",
};

constexpr std::array<std::string_view, 10> kSuccessAcceptKeywords = {
    "收下", "领取", "点击屏幕继续", "点击空白处继续", "点击任意处继续",
    "点击继续", "accept", "collect", "tap to continue", "confirm",
};

constexpr std::array<std::string_view, 6> kSkipKeywords = {
    "跳过", "跳過", "skip",
};

double pixel_luma(std::uint8_t b, std::uint8_t g, std::uint8_t r) noexcept {
    return 0.114 * static_cast<double>(b) + 0.587 * static_cast<double>(g) + 0.299 * static_cast<double>(r);
}

bool is_dark_panel_pixel(std::uint8_t b, std::uint8_t g, std::uint8_t r) noexcept {
    const int mx = std::max({static_cast<int>(b), static_cast<int>(g), static_cast<int>(r)});
    const int mn = std::min({static_cast<int>(b), static_cast<int>(g), static_cast<int>(r)});
    const double luma = pixel_luma(b, g, r);
    return mx <= kDarkPanelMaxChannel && luma <= static_cast<double>(kDarkPanelMaxLuma) &&
           (mx - mn) <= kDarkPanelMaxChroma;
}

std::string normalize_dye_text(std::string_view raw) {
    return common::to_lower_ascii(common::compact_ascii_ws(normalize_zh_ocr(raw)));
}

bool parse_strict_int_value(const JsonValue& v, int& out_val) noexcept {
    if (v.is_number()) {
        const double d = v.as_double();
        if (!std::isfinite(d) || std::floor(d) != d) return false;
        if (d < static_cast<double>(std::numeric_limits<int>::min()) ||
            d > static_cast<double>(std::numeric_limits<int>::max())) {
            return false;
        }
        out_val = static_cast<int>(d);
        return true;
    }
    if (v.is_string()) {
        const std::string s = common::trim_ascii(v.as_string());
        if (s.empty()) return false;
        std::size_t idx = 0;
        bool neg = false;
        if (s[0] == '+' || s[0] == '-') {
            neg = (s[0] == '-');
            idx = 1;
            if (idx >= s.size()) return false;
        }
        std::int64_t acc = 0;
        for (; idx < s.size(); ++idx) {
            const char ch = s[idx];
            if (ch < '0' || ch > '9') return false;
            acc = acc * 10 + static_cast<std::int64_t>(ch - '0');
            if (acc > 1000000000LL) return false;
        }
        out_val = static_cast<int>(neg ? -acc : acc);
        return true;
    }
    return false;
}

bool parse_finite_double_value(const JsonValue& v, double& out_val) noexcept {
    if (v.is_number()) {
        const double d = v.as_double();
        if (!std::isfinite(d)) return false;
        out_val = d;
        return true;
    }
    if (v.is_string()) {
        const std::string s = common::trim_ascii(v.as_string());
        if (s.empty()) return false;
        char* end_ptr = nullptr;
        const double d = std::strtod(s.c_str(), &end_ptr);
        if (end_ptr == nullptr || *end_ptr != '\0' || !std::isfinite(d)) return false;
        out_val = d;
        return true;
    }
    return false;
}

// 查找一维布尔序列中的最长连续 true 区间，返回 [begin, end) 半开区间；无有效区间返回 {0, 0}。
std::pair<int, int> longest_true_run(const std::vector<std::uint8_t>& flags, int max_gap) noexcept {
    int best_start = 0;
    int best_len = 0;
    const int n = static_cast<int>(flags.size());
    int cur_start = -1;
    int last_true = -1;
    int gap = 0;

    for (int i = 0; i < n; ++i) {
        if (flags[static_cast<std::size_t>(i)] != 0u) {
            if (cur_start < 0) cur_start = i;
            last_true = i;
            gap = 0;
        } else if (cur_start >= 0) {
            ++gap;
            if (gap > max_gap) {
                const int len = (last_true - cur_start) + 1;
                if (len > best_len) {
                    best_len = len;
                    best_start = cur_start;
                }
                cur_start = -1;
                last_true = -1;
                gap = 0;
            }
        }
    }
    if (cur_start >= 0 && last_true >= cur_start) {
        const int len = (last_true - cur_start) + 1;
        if (len > best_len) {
            best_len = len;
            best_start = cur_start;
        }
    }
    return {best_start, best_start + best_len};
}

// 检测按钮区域的像素激活特征：支持高对比深色胶囊（白字深底）与亮彩激活胶囊，排除灰态低对比禁用按钮。
bool is_button_patch_lit(const ImageView& frame_bgr, const Rect& box) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || box.empty()) return false;
    const int pad_x = std::max(8, box.w / 3);
    const int pad_y = std::max(6, box.h / 3);
    const Rect pill = Rect{box.x - pad_x, box.y - pad_y, box.w + 2 * pad_x, box.h + 2 * pad_y}
                          .clamped(frame_bgr.width(), frame_bgr.height());
    if (pill.w < 12 || pill.h < 10) return false;

    const ImageView sub = frame_bgr.subview(pill);
    const Image gray = to_gray8(sub);
    const double std_val = patch_gray_std(gray.view());
    if (std_val < 12.0) {
        // 灰态/扁平低对比按钮标准差显著偏低。
        return false;
    }

    const int total = sub.width() * sub.height();
    if (total <= 0) return false;
    int dark_cnt = 0;
    int bright_cnt = 0;
    int vivid_cnt = 0;
    int muted_gray_cnt = 0;

    for (int y = 0; y < sub.height(); ++y) {
        const std::uint8_t* brow = sub.row(y);
        const std::uint8_t* grow = gray.row(y);
        for (int x = 0; x < sub.width(); ++x) {
            const std::uint8_t* p = brow + static_cast<std::size_t>(x * sub.channels());
            const std::uint8_t b = p[0], g = p[1], r = p[2];
            const std::uint8_t lv = grow[x];
            if (b <= 95 && g <= 95 && r <= 102) ++dark_cnt;
            if (lv >= 175) ++bright_cnt;
            std::uint8_t hh = 0, ss = 0, vv = 0;
            bgr_to_hsv_pixel(b, g, r, hh, ss, vv);
            if (ss >= 65 && vv >= 115) ++vivid_cnt;
            if (ss <= 24 && lv >= 110 && lv <= 205) ++muted_gray_cnt;
        }
    }

    const double inv = 1.0 / static_cast<double>(total);
    const double dark_ratio = static_cast<double>(dark_cnt) * inv;
    const double bright_ratio = static_cast<double>(bright_cnt) * inv;
    const double vivid_ratio = static_cast<double>(vivid_cnt) * inv;
    const double muted_ratio = static_cast<double>(muted_gray_cnt) * inv;

    if (vivid_ratio >= 0.18 && std_val >= 13.0) return true;
    if (dark_ratio >= 0.25 && bright_ratio >= 0.03 && std_val >= 18.0 && muted_ratio < 0.60) return true;
    return false;
}

bool has_center_dialog_card_visual(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const Rect r = mapper.map_roi(FurnitureDyeLayout720::kConfirmModalRoi)
                       .clamped(frame_bgr.width(), frame_bgr.height());
    if (r.w < 80 || r.h < 60) return false;

    const int sx0 = r.x + r.w / 6;
    const int sx1 = r.right() - r.w / 6;
    const int sy0 = r.y + r.h / 6;
    const int sy1 = r.bottom() - r.h / 6;
    const int step_x = std::max(2, (sx1 - sx0) / 30);
    const int step_y = std::max(2, (sy1 - sy0) / 20);
    int total = 0;
    int light_card = 0;
    int dark_card = 0;
    for (int y = sy0; y < sy1; y += step_y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = sx0; x < sx1; x += step_x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x * frame_bgr.channels());
            ++total;
            const int b = p[0], g = p[1], rv = p[2];
            if (rv >= 200 && g >= 195 && b >= 180 && std::abs(rv - g) <= 28 && (rv - b) <= 55) {
                ++light_card;
            } else if (is_dark_panel_pixel(p[0], p[1], p[2])) {
                ++dark_card;
            }
        }
    }
    if (total <= 0) return false;
    const double light_ratio = static_cast<double>(light_card) / static_cast<double>(total);
    const double dark_ratio = static_cast<double>(dark_card) / static_cast<double>(total);
    return light_ratio >= 0.30 || dark_ratio >= 0.45;
}

bool matches_confirm_button_label(std::string_view raw_text) {
    const std::string norm = normalize_dye_text(raw_text);
    if (norm.empty()) return false;
    for (const auto kw : kConfirmButtonExactWords) {
        if (norm == kw) return true;
    }
    return false;
}

bool matches_dye_button_label(std::string_view raw_text) {
    const std::string norm = normalize_dye_text(raw_text);
    if (norm.empty()) return false;
    if (norm == "染色" || norm == "家具染色" || norm == "dye") return true;
    // 兼容轻度 OCR 附带图标字符（如 "染色" + 1 噪点），但拒绝整句描述。
    return norm.find("染色") != std::string::npos && common::utf8_codepoint_count(norm) <= 4u;
}

// 检测顶部区域是否出现水平居中的浮动提示气泡条（兼容深色半透明条与浅色提示条）。
std::optional<Rect> detect_visual_top_toast_box(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return std::nullopt;
    const Rect roi = mapper.map_roi(FurnitureDyeLayout720::kTopToastRoi)
                         .clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.w < 120 || roi.h < 24) return std::nullopt;

    const double s = std::max(0.35, mapper.scale());
    const int min_w = static_cast<int>(std::lround(140.0 * s));
    const int min_h = static_cast<int>(std::lround(20.0 * s));
    const int max_h = static_cast<int>(std::lround(76.0 * s));

    // 用 ROI 四角外缘采样背景基色，避免强绑定某种固定游戏背景。
    std::vector<double> bg_b, bg_g, bg_r;
    const int margin_y = std::max(2, roi.h / 10);
    const int ch = frame_bgr.channels();
    for (int y = roi.y; y < roi.y + margin_y; ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = roi.x; x < roi.right(); x += 8) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x * ch);
            bg_b.push_back(static_cast<double>(p[0]));
            bg_g.push_back(static_cast<double>(p[1]));
            bg_r.push_back(static_cast<double>(p[2]));
        }
    }
    if (bg_b.empty()) return std::nullopt;
    const double mb = common::median_small(bg_b);
    const double mg = common::median_small(bg_g);
    const double mr = common::median_small(bg_r);

    // 仅在深色/半透明浮层胶囊与背景差异显著时触发：构造深色气泡掩膜。
    Image mask(roi.w, roi.h, PixelFormat::Gray8, 0);
    for (int y = 0; y < roi.h; ++y) {
        const std::uint8_t* srow = frame_bgr.row(roi.y + y);
        std::uint8_t* drow = mask.row(y);
        for (int x = 0; x < roi.w; ++x) {
            const std::uint8_t* p = srow + static_cast<std::size_t>((roi.x + x) * ch);
            const double diff = std::max({std::abs(static_cast<double>(p[0]) - mb),
                                          std::abs(static_cast<double>(p[1]) - mg),
                                          std::abs(static_cast<double>(p[2]) - mr)});
            if (diff >= 26.0 && is_dark_panel_pixel(p[0], p[1], p[2])) {
                drow[x] = 255;
            }
        }
    }

    const Image k3 = make_rect_kernel(5, 3);
    const Image closed = erode_binary(dilate_binary(mask.view(), k3.view(), 1).view(), k3.view(), 1);
    const auto comps = connected_components(closed.view());
    const double center_x = static_cast<double>(roi.x) + static_cast<double>(roi.w) * 0.5;

    std::optional<Rect> best;
    int best_area = 0;
    for (const auto& c : comps) {
        if (c.w < min_w || c.h < min_h || c.h > max_h) continue;
        const double aspect = static_cast<double>(c.w) / static_cast<double>(std::max(1, c.h));
        if (aspect < 2.6) continue;
        const double cx = static_cast<double>(roi.x + c.x) + static_cast<double>(c.w) * 0.5;
        if (std::abs(cx - center_x) > 150.0 * s) continue;
        const Rect box{roi.x + c.x, roi.y + c.y, c.w, c.h};
        const Image gray = to_gray8(frame_bgr.subview(box));
        if (patch_gray_std(gray.view()) < 10.0) continue; // 必须包含文字等亮度纹理
        if (c.area > best_area) {
            best_area = c.area;
            best = box;
        }
    }
    return best;
}

std::vector<OcrHit> cached_ocr_roi(TaskContext& ctx,
                                   perception::FramePerception& fp,
                                   const Rect& roi) {
    if (ctx.ocr == nullptr || !fp.has_frame() || roi.empty() || ctx.should_stop()) return {};
    const Rect clamped = roi.clamped(fp.frame().width(), fp.frame().height());
    if (clamped.empty()) return {};
    const auto res = fp.get_ocr_roi(*ctx.ocr, clamped);
    return res.ok() ? res.value : std::vector<OcrHit>{};
}

double clock_now(const TaskContext& ctx) noexcept {
    return (ctx.clock != nullptr) ? ctx.clock->now_s() : 0.0;
}

bool sleep_checked(TaskContext& ctx, double seconds) {
    if (seconds <= 0.0) return !ctx.should_stop();
    (void)common::sleep_interruptible(
        ctx.clock,
        seconds,
        [&ctx]() { return ctx.should_stop(); },
        0.05);
    return !ctx.should_stop();
}

const CoordMapper& resolve_mapper(const TaskContext& ctx,
                                  const ImageView& frame,
                                  CoordMapper& fallback) {
    if (ctx.mapper != nullptr) return *ctx.mapper;
    fallback.update_frame_geometry(frame.width(), frame.height(), Insets{});
    return fallback;
}

// 统一全帧安全门：同时拦截格连商店、弹窗付费/商城/购买/星钻与退出风险，命中即零点击中止。
DyeSafetyCheckResult inspect_frame_safety(TaskContext& ctx,
                                          perception::FramePerception& fp,
                                          const CoordMapper& mapper,
                                          const std::vector<OcrHit>* extra_hits = nullptr) {
    if (extra_hits != nullptr) {
        if (auto r = check_dyeing_ocr_safety(*extra_hits); !r.safe) return r;
    }
    const auto modal_hits = cached_ocr_roi(ctx, fp, mapper.map_roi(FurnitureDyeLayout720::kConfirmModalRoi));
    if (auto r = check_dyeing_ocr_safety(modal_hits); !r.safe) return r;

    const auto shop_hits = cached_ocr_roi(ctx, fp, mapper.map_roi(FurnitureDyeLayout720::kShopHeaderRoi));
    if (auto r = check_dyeing_ocr_safety(shop_hits); !r.safe) return r;

    return DyeSafetyCheckResult{true, {}};
}

std::optional<Point> detect_skip_badge_point(TaskContext& ctx,
                                             perception::FramePerception& fp,
                                             const CoordMapper& mapper) {
    const Rect skip_roi = mapper.map_roi(FurnitureDyeLayout720::kSkipBadgeRoi);
    const auto hits = cached_ocr_roi(ctx, fp, skip_roi);
    for (const auto& h : hits) {
        if (h.box.empty() || !std::isfinite(h.score) || h.score < 0.35) continue;
        const std::string norm = normalize_dye_text(h.text);
        for (const auto kw : kSkipKeywords) {
            if (norm.find(kw) != std::string::npos) {
                return h.box.center();
            }
        }
    }
    if (ctx.vision != nullptr && ctx.vision->cooking.has_any_template() && fp.has_frame()) {
        if (const auto sk = ctx.vision->cooking.detect_skip(fp.frame(), mapper); sk.has_value()) {
            return sk->click_pt;
        }
    }
    return std::nullopt;
}

BackpackDyeEntryDetection inspect_backpack_entry(TaskContext& ctx,
                                                 perception::FramePerception& fp,
                                                 const CoordMapper& mapper) {
    BackpackDyeEntryDetection out{};
    if (!fp.has_frame()) return out;
    const ImageView frame = fp.frame();

    const auto hdr_hits = cached_ocr_roi(ctx, fp, mapper.map_roi(FurnitureDyeLayout720::kBackpackHeaderRoi));
    for (const auto& h : hdr_hits) {
        if (!std::isfinite(h.score) || h.score < 0.30) continue;
        const std::string norm = normalize_dye_text(h.text);
        if (norm.find("家具") != std::string::npos) {
            out.in_backpack_panel = true;
            out.in_furniture_tab = true;
            break;
        }
        for (const auto tab_kw : kBackpackTabHeaders) {
            if (norm.find(tab_kw) != std::string::npos) {
                out.in_backpack_panel = true;
                break;
            }
        }
    }

    const auto btn_hits = cached_ocr_roi(ctx, fp, mapper.map_roi(FurnitureDyeLayout720::kBackpackDyeButtonRoi));
    if (const auto dye_btn = detect_backpack_dye_button(frame, mapper, btn_hits); dye_btn.has_value()) {
        out.dye_button = dye_btn->first;
        out.dye_button_lit = dye_btn->second;
        // 若画面出现亮起「染色」按钮且右侧存在家具卡片，即使 OCR 漏读顶部页签标题也认可当前处于家具页。
        out.in_backpack_panel = true;
    }

    out.cards = detect_backpack_furniture_cards(frame, mapper);
    if (!out.in_furniture_tab && out.dye_button.has_value() && !out.cards.empty()) {
        out.in_furniture_tab = true;
    }
    return out;
}

void finalize_result(TaskContext& ctx,
                     FurnitureDyeingResult& res,
                     FurnitureDyeingStopReason reason,
                     bool ok,
                     std::string message) {
    res.reason = reason;
    res.stop_reason = std::string(furniture_dyeing_stop_reason_to_string(reason));
    res.ok = ok;
    res.message = std::move(message);
    detail::emit_metric_json(ctx, build_furniture_dyeing_metric_json(res));
}

} // namespace

// ============================================================================
// 基础工具与配置解析
// ============================================================================

std::string_view furniture_dyeing_stop_reason_to_string(FurnitureDyeingStopReason reason) noexcept {
    switch (reason) {
    case FurnitureDyeingStopReason::Completed: return "completed";
    case FurnitureDyeingStopReason::InsufficientDyeCans: return "insufficient_dye_cans";
    case FurnitureDyeingStopReason::PaymentOrShopModalBlocked: return "payment_or_shop_modal_blocked";
    case FurnitureDyeingStopReason::StoppedByUser: return "stopped";
    case FurnitureDyeingStopReason::DurationLimitReached: return "max_duration_reached";
    case FurnitureDyeingStopReason::InvalidConfig: return "invalid_config";
    case FurnitureDyeingStopReason::MissingDependencies: return "missing_dependencies";
    case FurnitureDyeingStopReason::CaptureFailed: return "capture_failed";
    case FurnitureDyeingStopReason::FurnitureNotFoundOrLocked: return "furniture_not_found_or_locked";
    case FurnitureDyeingStopReason::StateTimeout: return "state_timeout";
    }
    return "state_timeout";
}

FurnitureDyeingConfig FurnitureDyeingConfig::from_json(std::string_view json_text) {
    FurnitureDyeingConfig cfg{};
    const std::string trimmed = common::trim_ascii(json_text);
    if (trimmed.empty()) return cfg;

    const auto parsed = parse_json(trimmed);
    if (!parsed.ok() || !parsed.value.is_object()) {
        cfg.config_valid = false;
        cfg.config_error = "家具染色配置 JSON 非法（根节点必须为对象）";
        return cfg;
    }
    const auto& o = parsed.value;

    if (const auto* v = o.find("rounds"); v != nullptr && !v->is_null()) {
        int val = 0;
        if (!parse_strict_int_value(*v, val) || val < kFurnitureDyeMinRounds || val > kFurnitureDyeMaxRounds) {
            cfg.config_valid = false;
            cfg.config_error = "rounds 必须为 1..999 之间的整数";
            return cfg;
        }
        cfg.rounds = val;
    }

    if (const auto* v = o.find("start_color_index"); v != nullptr && !v->is_null()) {
        if (!(v->is_string() && common::trim_ascii(v->as_string()).empty())) {
            int val = 0;
            if (!parse_strict_int_value(*v, val) || val < 0 || val >= kFurnitureDyeColorCount) {
                cfg.config_valid = false;
                cfg.config_error = "start_color_index 必须为 0..7 之间的整数";
                return cfg;
            }
            cfg.start_color_index = val;
        }
    }

    if (const auto* v = o.find("max_duration_s"); v != nullptr && !v->is_null()) {
        double val = 0.0;
        if (!parse_finite_double_value(*v, val) || val < kFurnitureDyeMinMaxDurationS) {
            cfg.config_valid = false;
            cfg.config_error = "max_duration_s 必须为正数（>= 0.1 秒）";
            return cfg;
        }
        cfg.max_duration_s = std::clamp(val, kFurnitureDyeMinMaxDurationS, kFurnitureDyeMaxMaxDurationS);
    }

    if (const auto* v = o.find("poll_interval_s"); v != nullptr && !v->is_null()) {
        double val = 0.0;
        if (parse_finite_double_value(*v, val)) {
            cfg.poll_interval_s = std::clamp(val, 0.0, 5.0);
        }
    }
    if (const auto* v = o.find("action_settle_s"); v != nullptr && !v->is_null()) {
        double val = 0.0;
        if (parse_finite_double_value(*v, val)) {
            cfg.action_settle_s = std::clamp(val, 0.0, 5.0);
        }
    }
    if (const auto* v = o.find("confirm_timeout_s"); v != nullptr && !v->is_null()) {
        double val = 0.0;
        if (parse_finite_double_value(*v, val)) {
            cfg.confirm_timeout_s = std::clamp(val, 0.1, 60.0);
        }
    }
    if (const auto* v = o.find("result_timeout_s"); v != nullptr && !v->is_null()) {
        double val = 0.0;
        if (parse_finite_double_value(*v, val)) {
            cfg.result_timeout_s = std::clamp(val, 0.1, 120.0);
        }
    }
    if (const auto* v = o.find("max_step_retries"); v != nullptr && !v->is_null()) {
        int val = 0;
        if (parse_strict_int_value(*v, val)) {
            cfg.max_step_retries = std::clamp(val, 1, 50);
        }
    }
    if (const auto* v = o.find("auto_switch_furniture_tab"); v != nullptr && v->is_bool()) {
        cfg.auto_switch_furniture_tab = v->as_bool(true);
    }
    return cfg;
}

// ============================================================================
// 8 色板纯几何定位 + 金色描边当前色识别
// ============================================================================

bool is_dye_gold_border_pixel(std::uint8_t b, std::uint8_t g, std::uint8_t r) noexcept {
    if (r < 165 || g < 120 || static_cast<int>(r) < static_cast<int>(b) + 55) {
        return false;
    }
    std::uint8_t h = 0, s = 0, v = 0;
    bgr_to_hsv_pixel(b, g, r, h, s, v);
    return h >= 14 && h <= 38 && s >= 90 && v >= 155;
}

std::array<DyeSwatchSlot, kFurnitureDyeColorCount> compute_dye_palette_slots(
    const Rect& panel_rect) noexcept {
    std::array<DyeSwatchSlot, kFurnitureDyeColorCount> slots{};
    if (panel_rect.empty()) return slots;

    // 默认右侧竖排深色面板为 2 列 × 4 行；若实测面板呈横向宽条则自动适配 4 列 × 2 行。
    const bool horizontal = static_cast<double>(panel_rect.w) > static_cast<double>(panel_rect.h) * 1.15;
    const int cols = horizontal ? 4 : 2;
    const int rows = horizontal ? 2 : 4;

    const double pad_x = static_cast<double>(panel_rect.w) * (horizontal ? 0.06 : 0.10);
    const double pad_y = static_cast<double>(panel_rect.h) * (horizontal ? 0.10 : 0.07);
    const double inner_w = std::max(8.0, static_cast<double>(panel_rect.w) - 2.0 * pad_x);
    const double inner_h = std::max(8.0, static_cast<double>(panel_rect.h) - 2.0 * pad_y);
    const double cell_w = inner_w / static_cast<double>(cols);
    const double cell_h = inner_h / static_cast<double>(rows);

    // 色块本体取每个网格单元内缩 72%，保留外围描边与色块间距，避免邻格金色描边串扰。
    const int box_w = std::max(8, static_cast<int>(std::lround(cell_w * 0.72)));
    const int box_h = std::max(8, static_cast<int>(std::lround(cell_h * 0.72)));

    int idx = 0;
    for (int r = 0; r < rows; ++r) {
        const double cy = static_cast<double>(panel_rect.y) + pad_y + (static_cast<double>(r) + 0.5) * cell_h;
        for (int c = 0; c < cols; ++c) {
            const double cx = static_cast<double>(panel_rect.x) + pad_x + (static_cast<double>(c) + 0.5) * cell_w;
            const int ix = static_cast<int>(std::lround(cx));
            const int iy = static_cast<int>(std::lround(cy));
            auto& slot = slots[static_cast<std::size_t>(idx)];
            slot.index = idx;
            slot.center = Point{ix, iy};
            slot.box = Rect{ix - box_w / 2, iy - box_h / 2, box_w, box_h};
            ++idx;
        }
    }
    return slots;
}

DyePaletteDetection detect_dye_palette(const ImageView& frame_bgr,
                                       const CoordMapper& mapper,
                                       const std::vector<OcrHit>* confirm_ocr_hits) {
    DyePaletteDetection out{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return out;

    const Rect search = mapper.map_roi(FurnitureDyeLayout720::kPaletteSearchRoi)
                            .clamped(frame_bgr.width(), frame_bgr.height());
    if (search.w < 60 || search.h < 80) return out;

    const int ch = frame_bgr.channels();
    std::vector<int> row_dark(static_cast<std::size_t>(search.h), 0);
    std::vector<int> col_dark(static_cast<std::size_t>(search.w), 0);

    for (int y = 0; y < search.h; ++y) {
        const std::uint8_t* srow = frame_bgr.row(search.y + y);
        for (int x = 0; x < search.w; ++x) {
            const std::uint8_t* p = srow + static_cast<std::size_t>((search.x + x) * ch);
            if (is_dark_panel_pixel(p[0], p[1], p[2])) {
                ++row_dark[static_cast<std::size_t>(y)];
                ++col_dark[static_cast<std::size_t>(x)];
            }
        }
    }

    // 用行列深色覆盖投影定位右侧深色色板面板外框，避免内部高亮色块把面板连通域切碎。
    std::vector<std::uint8_t> row_flags(static_cast<std::size_t>(search.h), 0u);
    std::vector<std::uint8_t> col_flags(static_cast<std::size_t>(search.w), 0u);
    const int row_thr = std::max(8, static_cast<int>(std::lround(static_cast<double>(search.w) * kDarkRunMinCoverage)));
    const int col_thr = std::max(8, static_cast<int>(std::lround(static_cast<double>(search.h) * kDarkRunMinCoverage)));
    for (int y = 0; y < search.h; ++y) {
        if (row_dark[static_cast<std::size_t>(y)] >= row_thr) row_flags[static_cast<std::size_t>(y)] = 1u;
    }
    for (int x = 0; x < search.w; ++x) {
        if (col_dark[static_cast<std::size_t>(x)] >= col_thr) col_flags[static_cast<std::size_t>(x)] = 1u;
    }

    const double s = std::max(0.35, mapper.scale());
    const int gap_tol = std::max(4, static_cast<int>(std::lround(14.0 * s)));
    const auto [y0, y1] = longest_true_run(row_flags, gap_tol);
    const auto [x0, x1] = longest_true_run(col_flags, gap_tol);
    const int pw = x1 - x0;
    const int ph = y1 - y0;
    const int min_pw = static_cast<int>(std::lround(130.0 * s));
    const int min_ph = static_cast<int>(std::lround(170.0 * s));
    if (pw < min_pw || ph < min_ph) return out;

    Rect panel_rect{search.x + x0, search.y + y0, pw, ph};

    // 解析底部「确认」按钮（优先 OCR 命中，且若确认按钮位于深色面板底部内部则自动裁出上方的 8 色块区）。
    if (confirm_ocr_hits != nullptr) {
        for (const auto& h : *confirm_ocr_hits) {
            if (h.box.empty() || !std::isfinite(h.score) || h.score < 0.35) continue;
            if (matches_confirm_button_label(h.text)) {
                out.confirm_button = h.box.center();
                out.confirm_enabled = is_button_patch_lit(frame_bgr, h.box);
                // 若确认按钮被包在深色面板底部区域内，将色块网格下界截到按钮上方，防止第 4 行色块漂移。
                if (h.box.y > panel_rect.y + panel_rect.h / 2 && h.box.y < panel_rect.bottom()) {
                    const int clipped_h = h.box.y - panel_rect.y - std::max(6, static_cast<int>(std::lround(10.0 * s)));
                    if (clipped_h >= min_ph) {
                        panel_rect.h = clipped_h;
                    }
                }
                break;
            }
        }
    }

    // 统计面板背景深色像素占比与背景中位色，用于剔除纯黑屏/纯亮非色板画面。
    int panel_dark = 0;
    int panel_total = 0;
    std::vector<double> dark_b, dark_g, dark_r;
    const int step = std::max(2, static_cast<int>(std::lround(3.0 * s)));
    for (int y = panel_rect.y; y < panel_rect.bottom(); y += step) {
        const std::uint8_t* srow = frame_bgr.row(y);
        for (int x = panel_rect.x; x < panel_rect.right(); x += step) {
            const std::uint8_t* p = srow + static_cast<std::size_t>(x * ch);
            ++panel_total;
            if (is_dark_panel_pixel(p[0], p[1], p[2])) {
                ++panel_dark;
                dark_b.push_back(static_cast<double>(p[0]));
                dark_g.push_back(static_cast<double>(p[1]));
                dark_r.push_back(static_cast<double>(p[2]));
            }
        }
    }
    if (panel_total <= 0 || dark_b.empty()) return out;
    out.panel_dark_ratio = static_cast<double>(panel_dark) / static_cast<double>(panel_total);
    if (out.panel_dark_ratio < kPaletteMinDarkRatio) return out;

    const std::array<double, 3> panel_bg = {
        common::median_small(dark_b),
        common::median_small(dark_g),
        common::median_small(dark_r),
    };

    out.panel_rect = panel_rect;
    out.slots = compute_dye_palette_slots(panel_rect);

    // 评估 8 个色块的实际存在性（PR #1918 present_blocks，支持 <8 色家具跳过空槽）
    // 以及外环四边金色描边占比（避免黄色染料块误判）。
    std::array<std::array<double, 3>, kFurnitureDyeColorCount> slot_means{};
    double best_gold = 0.0;
    double second_gold = 0.0;
    int best_idx = -1;
    int best_sides = 0;

    for (int i = 0; i < kFurnitureDyeColorCount; ++i) {
        auto& slot = out.slots[static_cast<std::size_t>(i)];
        slot.present = false;
        const Rect b = slot.box.clamped(frame_bgr.width(), frame_bgr.height());
        if (b.w < 6 || b.h < 6) continue;

        // 1) 内核采样（内缩 25%，避开边框描边）：同时统计与深色面板底色差异 > 12 的像素占比，判定该槽位是否有色块。
        const int in_x = std::max(1, b.w / 4);
        const int in_y = std::max(1, b.h / 4);
        const Rect core = Rect{b.x + in_x, b.y + in_y, std::max(2, b.w - 2 * in_x), std::max(2, b.h - 2 * in_y)}
                              .clamped(frame_bgr.width(), frame_bgr.height());
        double sb = 0.0, sg = 0.0, sr = 0.0;
        int core_n = 0;
        int diff_px = 0;
        for (int y = core.y; y < core.bottom(); ++y) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = core.x; x < core.right(); ++x) {
                const std::uint8_t* p = row + static_cast<std::size_t>(x * ch);
                sb += static_cast<double>(p[0]);
                sg += static_cast<double>(p[1]);
                sr += static_cast<double>(p[2]);
                const double px_diff = std::max({
                    std::abs(static_cast<double>(p[0]) - panel_bg[0]),
                    std::abs(static_cast<double>(p[1]) - panel_bg[1]),
                    std::abs(static_cast<double>(p[2]) - panel_bg[2]),
                });
                if (px_diff > 12.0) {
                    ++diff_px;
                }
                ++core_n;
            }
        }
        if (core_n > 0) {
            const double inv = 1.0 / static_cast<double>(core_n);
            slot_means[static_cast<std::size_t>(i)] = {sb * inv, sg * inv, sr * inv};
            slot.mean_luma = 0.114 * slot_means[static_cast<std::size_t>(i)][0] +
                             0.587 * slot_means[static_cast<std::size_t>(i)][1] +
                             0.299 * slot_means[static_cast<std::size_t>(i)][2];
            const double diff_share = static_cast<double>(diff_px) * inv;
            const double bg_delta = std::max({
                std::abs(slot_means[static_cast<std::size_t>(i)][0] - panel_bg[0]),
                std::abs(slot_means[static_cast<std::size_t>(i)][1] - panel_bg[1]),
                std::abs(slot_means[static_cast<std::size_t>(i)][2] - panel_bg[2]),
            });
            // 有效色块须相对面板背景存在明显像素色差占比（对齐 PR #1918 present_blocks）。
            if (diff_share >= 0.25 && bg_delta >= 12.0) {
                slot.present = true;
            }
        }

        // 2) 外环四边金色描边采样（仅查紧贴色块外侧边框环，不深入色块内部，防止黄色色块自触发）
        const int ring_out = std::max(4, static_cast<int>(std::lround(std::min(b.w, b.h) * 0.11)));
        const int ring_in = std::max(1, static_cast<int>(std::lround(std::min(b.w, b.h) * 0.04)));

        const std::array<Rect, 4> edges = {{
            Rect{b.x - ring_out, b.y - ring_out, b.w + 2 * ring_out, ring_out + ring_in},               // 上边
            Rect{b.x - ring_out, b.bottom() - ring_in, b.w + 2 * ring_out, ring_out + ring_in},         // 下边
            Rect{b.x - ring_out, b.y, ring_out + ring_in, b.h},                                         // 左边
            Rect{b.right() - ring_in, b.y, ring_out + ring_in, b.h},                                    // 右边
        }};

        int total_ring = 0;
        int gold_ring = 0;
        int sides_hit = 0;
        for (const Rect& eraw : edges) {
            const Rect e = eraw.clamped(frame_bgr.width(), frame_bgr.height());
            if (e.empty()) continue;
            int side_total = 0;
            int side_gold = 0;
            for (int y = e.y; y < e.bottom(); ++y) {
                const std::uint8_t* row = frame_bgr.row(y);
                for (int x = e.x; x < e.right(); ++x) {
                    const std::uint8_t* p = row + static_cast<std::size_t>(x * ch);
                    ++side_total;
                    if (is_dye_gold_border_pixel(p[0], p[1], p[2])) ++side_gold;
                }
            }
            total_ring += side_total;
            gold_ring += side_gold;
            if (side_total > 0 &&
                (static_cast<double>(side_gold) / static_cast<double>(side_total)) >= 0.14) {
                ++sides_hit;
            }
        }

        slot.gold_border_ratio =
            (total_ring > 0) ? (static_cast<double>(gold_ring) / static_cast<double>(total_ring)) : 0.0;
        slot.gold_sides_hit = sides_hit;

        if (slot.gold_border_ratio > best_gold) {
            second_gold = best_gold;
            best_gold = slot.gold_border_ratio;
            best_idx = i;
            best_sides = sides_hit;
        } else if (slot.gold_border_ratio > second_gold) {
            second_gold = slot.gold_border_ratio;
        }
    }

    const bool has_gold_selected =
        best_idx >= 0 && best_gold >= kGoldSelectedMinRatio && best_sides >= kGoldSelectedMinSides &&
        (best_gold >= second_gold + kGoldLeadMargin || second_gold < 0.12);
    if (has_gold_selected) {
        // 深色系染料块可能与暗面板接近，但金色选中外框可确证该槽位存在。
        out.slots[static_cast<std::size_t>(best_idx)].present = true;
    }

    out.present_blocks.clear();
    out.present_blocks.reserve(kFurnitureDyeColorCount);
    for (int i = 0; i < kFurnitureDyeColorCount; ++i) {
        if (out.slots[static_cast<std::size_t>(i)].present) {
            out.present_blocks.push_back(i);
        }
    }

    // 计算实际存在色块之间的最大颜色差异，确保不是整块纯黑或均匀单色误检，同时允许 2..7 色家具正常染色。
    double max_pair_diff = 0.0;
    for (std::size_t a = 0; a < out.present_blocks.size(); ++a) {
        const int i = out.present_blocks[a];
        for (std::size_t b = a + 1; b < out.present_blocks.size(); ++b) {
            const int j = out.present_blocks[b];
            const double d = std::max({
                std::abs(slot_means[static_cast<std::size_t>(i)][0] - slot_means[static_cast<std::size_t>(j)][0]),
                std::abs(slot_means[static_cast<std::size_t>(i)][1] - slot_means[static_cast<std::size_t>(j)][1]),
                std::abs(slot_means[static_cast<std::size_t>(i)][2] - slot_means[static_cast<std::size_t>(j)][2]),
            });
            if (d > max_pair_diff) max_pair_diff = d;
        }
    }

    if (out.present_blocks.size() < 2u || max_pair_diff < 18.0) {
        return DyePaletteDetection{};
    }

    out.valid = true;
    if (has_gold_selected) {
        out.selected_index = best_idx;
        out.slots[static_cast<std::size_t>(best_idx)].selected = true;
    }

    // 若未通过 OCR 传入确认按钮，则在面板下方确认按钮区自动搜索高对比深色胶囊（兼容 16:9 与 16:10 锚距变化）。
    if (!out.confirm_button.has_value()) {
        const Rect confirm_roi = mapper.map_roi(FurnitureDyeLayout720::kPaletteConfirmRoi)
                                     .clamped(frame_bgr.width(), frame_bgr.height());
        const int sx0 = std::max(confirm_roi.x, panel_rect.x);
        const int sx1 = std::min(confirm_roi.right(), panel_rect.right());
        const int sy0 = std::max(confirm_roi.y, panel_rect.bottom());
        const int sy1 = confirm_roi.bottom();
        if (sx1 - sx0 >= 30 && sy1 - sy0 >= 16) {
            const int rw = sx1 - sx0;
            const int rh = sy1 - sy0;
            Image pill_mask(rw, rh, PixelFormat::Gray8, 0);
            for (int y = 0; y < rh; ++y) {
                const std::uint8_t* row = frame_bgr.row(sy0 + y);
                std::uint8_t* dst = pill_mask.row(y);
                for (int x = 0; x < rw; ++x) {
                    const std::uint8_t* p = row + static_cast<std::size_t>((sx0 + x) * ch);
                    if (is_dark_panel_pixel(p[0], p[1], p[2])) {
                        dst[x] = 255;
                    }
                }
            }
            const Image k3 = make_rect_kernel(5, 3);
            const Image closed = erode_binary(dilate_binary(pill_mask.view(), k3.view(), 1).view(), k3.view(), 1);
            const auto comps = connected_components(closed.view());
            const int min_bw = std::max(40, static_cast<int>(std::lround(70.0 * s)));
            const int min_bh = std::max(16, static_cast<int>(std::lround(22.0 * s)));
            int best_area = 0;
            std::optional<Rect> best_pill;
            for (const auto& c : comps) {
                if (c.w < min_bw || c.h < min_bh) continue;
                const Rect cand{sx0 + c.x, sy0 + c.y, c.w, c.h};
                if (is_button_patch_lit(frame_bgr, cand) && c.area > best_area) {
                    best_area = c.area;
                    best_pill = cand;
                }
            }
            if (best_pill.has_value()) {
                out.confirm_button = best_pill->center();
                out.confirm_enabled = true;
            }
        }
    }

    return out;
}

int pick_next_dye_color_index(std::optional<int> current_selected,
                              std::optional<int> last_target,
                              std::optional<int> start_color_index,
                              bool is_first_round,
                              const std::vector<int>& present_blocks) noexcept {
    // 规范化有效色块掩码（0..7 升序去重），为空时回退默认 8 槽。
    std::array<bool, kFurnitureDyeColorCount> present_mask{};
    int present_count = 0;
    for (int idx : present_blocks) {
        if (idx >= 0 && idx < kFurnitureDyeColorCount && !present_mask[static_cast<std::size_t>(idx)]) {
            present_mask[static_cast<std::size_t>(idx)] = true;
            ++present_count;
        }
    }
    if (present_count == 0) {
        present_mask.fill(true);
        present_count = kFurnitureDyeColorCount;
    }

    std::array<int, kFurnitureDyeColorCount> avail{};
    int n = 0;
    for (int i = 0; i < kFurnitureDyeColorCount; ++i) {
        if (present_mask[static_cast<std::size_t>(i)]) {
            avail[static_cast<std::size_t>(n++)] = i;
        }
    }

    auto wrap8 = [](int idx) noexcept -> int {
        const int m = idx % kFurnitureDyeColorCount;
        return (m < 0) ? (m + kFurnitureDyeColorCount) : m;
    };
    const std::optional<int> cur_norm =
        current_selected.has_value() ? std::optional<int>(wrap8(*current_selected)) : std::nullopt;

    if (n == 1) {
        return (cur_norm.has_value() && avail[0] == *cur_norm) ? -1 : avail[0];
    }

    auto next_strictly_after = [&](int after_idx) noexcept -> int {
        const int norm = wrap8(after_idx);
        for (int i = 0; i < n; ++i) {
            if (avail[static_cast<std::size_t>(i)] > norm) {
                return i;
            }
        }
        return 0;
    };
    auto first_at_or_after = [&](int target_idx) noexcept -> int {
        const int norm = wrap8(target_idx);
        for (int i = 0; i < n; ++i) {
            if (avail[static_cast<std::size_t>(i)] >= norm) {
                return i;
            }
        }
        return 0;
    };

    int pos = 0;
    if (is_first_round && start_color_index.has_value()) {
        pos = first_at_or_after(*start_color_index);
    } else if (last_target.has_value()) {
        pos = next_strictly_after(*last_target);
    } else if (cur_norm.has_value()) {
        pos = next_strictly_after(*cur_norm);
    } else {
        pos = 0;
    }

    if (cur_norm.has_value() && avail[static_cast<std::size_t>(pos)] == *cur_norm) {
        pos = (pos + 1) % n;
    }
    return avail[static_cast<std::size_t>(pos)];
}

int pick_next_dye_color_index(std::optional<int> current_selected,
                              std::optional<int> last_target,
                              std::optional<int> start_color_index,
                              bool is_first_round) noexcept {
    static const std::vector<int> kAllEight = {0, 1, 2, 3, 4, 5, 6, 7};
    return pick_next_dye_color_index(
        current_selected, last_target, start_color_index, is_first_round, kAllEight);
}

std::optional<std::pair<int, int>> find_selected_furniture_cell(
    const std::vector<BackpackFurnitureCard>& cards) noexcept {
    for (const auto& card : cards) {
        if (card.selected_ring) {
            return std::make_pair(card.row, card.col);
        }
    }
    return std::nullopt;
}

const BackpackFurnitureCard* find_furniture_card_by_cell(
    const std::vector<BackpackFurnitureCard>& cards,
    int row,
    int col) noexcept {
    for (const auto& card : cards) {
        if (card.row == row && card.col == col) {
            return &card;
        }
    }
    return nullptr;
}

// ============================================================================
// 背包家具卡片检测（兼容普通白/灰无品质框卡片 + 彩色品质框）与亮起「染色」按钮检测
// ============================================================================

std::vector<BackpackFurnitureCard> detect_backpack_furniture_cards(const ImageView& frame_bgr,
                                                                   const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return {};

    const Rect grid = mapper.map_roi(FurnitureDyeLayout720::kBackpackGridRoi)
                          .clamped(frame_bgr.width(), frame_bgr.height());
    if (grid.w < 60 || grid.h < 60) return {};

    const double s = std::max(0.35, mapper.scale());
    const int ch = frame_bgr.channels();

    // 以网格区背景色中位数为自适应基准（不假设彩色品质框，也不写死单一面板色调）。
    std::vector<double> sb, sg, sr;
    const int sample_step = std::max(4, static_cast<int>(std::lround(7.0 * s)));
    for (int y = grid.y; y < grid.bottom(); y += sample_step) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = grid.x; x < grid.right(); x += sample_step) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x * ch);
            sb.push_back(static_cast<double>(p[0]));
            sg.push_back(static_cast<double>(p[1]));
            sr.push_back(static_cast<double>(p[2]));
        }
    }
    if (sb.empty()) return {};
    const double bg_b = common::median_small(sb);
    const double bg_g = common::median_small(sg);
    const double bg_r = common::median_small(sr);

    // 双线索前景掩膜：
    // 1) 背景差分：覆盖所有彩色品质卡片、白/灰普通卡片与卡片内图标；
    // 2) 局部梯度：兜底贴近面板底色的浅白/淡灰无品质框卡片外沿与内部家具轮廓。
    Image fg(grid.w, grid.h, PixelFormat::Gray8, 0);
    const Image gray = to_gray8(frame_bgr.subview(grid));
    for (int y = 0; y < grid.h; ++y) {
        const std::uint8_t* brow = frame_bgr.row(grid.y + y);
        const std::uint8_t* grow = gray.row(y);
        const std::uint8_t* grow_u = gray.row(std::max(0, y - 1));
        const std::uint8_t* grow_d = gray.row(std::min(grid.h - 1, y + 1));
        std::uint8_t* drow = fg.row(y);
        for (int x = 0; x < grid.w; ++x) {
            const std::uint8_t* p = brow + static_cast<std::size_t>((grid.x + x) * ch);
            const double diff = std::max({std::abs(static_cast<double>(p[0]) - bg_b),
                                          std::abs(static_cast<double>(p[1]) - bg_g),
                                          std::abs(static_cast<double>(p[2]) - bg_r)});
            const int xl = std::max(0, x - 1);
            const int xr = std::min(grid.w - 1, x + 1);
            const int grad = std::abs(static_cast<int>(grow[xr]) - static_cast<int>(grow[xl])) +
                             std::abs(static_cast<int>(grow_d[x]) - static_cast<int>(grow_u[x]));
            if (diff > 10.0 || grad >= 26) {
                drow[x] = 255;
            }
        }
    }

    const int min_side = std::max(28, static_cast<int>(std::lround(40.0 * s)));
    const int max_side = std::max(60, static_cast<int>(std::lround(108.0 * s)));
    const int min_area = (min_side * min_side) / 3;

    // 先轻闭连结细边框、填补无彩色品质框卡片内部空洞，再开运算滤除零散噪点，保留独立格位连通域。
    const Image k3 = make_rect_kernel(3, 3);
    const Image closed = erode_binary(dilate_binary(fg.view(), k3.view(), 1).view(), k3.view(), 1);
    const Image filled = fill_small_holes_binary(closed.view(), max_side * max_side);
    const Image opened = dilate_binary(erode_binary(filled.view(), k3.view(), 1).view(), k3.view(), 1);
    const auto comps = connected_components(opened.view());

    std::vector<BackpackFurnitureCard> cards;
    for (const auto& c : comps) {
        if (c.w < min_side || c.w > max_side || c.h < min_side || c.h > max_side || c.area < min_area) {
            continue;
        }
        const double aspect = static_cast<double>(c.w) / static_cast<double>(std::max(1, c.h));
        if (aspect < 0.65 || aspect > 1.55) continue;

        const Rect box{grid.x + c.x, grid.y + c.y, c.w, c.h};
        const ImageView patch = frame_bgr.subview(box);
        const Image patch_gray = to_gray8(patch);
        // 卡片区域须具备一定内部纹理或相对于面板背景的清晰色差（排除空槽或反光块）。
        double mean_diff = 0.0;
        int colored_border_px = 0;
        int border_total = 0;
        int bright_ring_px = 0;
        int ring_total = 0;
        const int bw = std::max(2, std::min(box.w, box.h) / 8);
        // 选中亮环仅存在于卡片最外缘 ~2-3px 描边带；严禁向卡片内部采样 8px 误把白底普通家具卡判成选中环。
        const int ring_bw = std::max(2, static_cast<int>(std::lround(3.0 * s)));

        for (int y = 0; y < patch.height(); ++y) {
            const std::uint8_t* row = patch.row(y);
            const bool on_y_edge = (y < bw || y >= patch.height() - bw);
            const bool on_y_ring = (y < ring_bw || y >= patch.height() - ring_bw);
            for (int x = 0; x < patch.width(); ++x) {
                const std::uint8_t* p = row + static_cast<std::size_t>(x * ch);
                mean_diff += std::max({std::abs(static_cast<double>(p[0]) - bg_b),
                                       std::abs(static_cast<double>(p[1]) - bg_g),
                                       std::abs(static_cast<double>(p[2]) - bg_r)});
                if (on_y_edge || x < bw || x >= patch.width() - bw) {
                    ++border_total;
                    std::uint8_t hh = 0, ss = 0, vv = 0;
                    bgr_to_hsv_pixel(p[0], p[1], p[2], hh, ss, vv);
                    if (ss >= 75 && vv >= 95) ++colored_border_px;
                }
                if (on_y_ring || x < ring_bw || x >= patch.width() - ring_bw) {
                    ++ring_total;
                    // 选中亮环（对齐背包暖奶油亮环 BGR≈(226,254,254) 或亮金环；排除普通灰白卡片底/灰框）
                    const bool is_cream_ring =
                        (p[1] >= 242 && p[2] >= 242 && p[0] >= 180) &&
                        ((static_cast<int>(std::max(p[1], p[2])) - static_cast<int>(p[0])) >= 8 ||
                         (p[0] >= 220 && p[1] >= 248 && p[2] >= 248));
                    if (is_cream_ring || is_dye_gold_border_pixel(p[0], p[1], p[2])) {
                        ++bright_ring_px;
                    }
                }
            }
        }
        mean_diff /= static_cast<double>(std::max(1, patch.width() * patch.height()));
        if (mean_diff < 8.0 && patch_gray_std(patch_gray.view()) < 6.0) continue;

        BackpackFurnitureCard card{};
        card.box = box;
        card.center = box.center();
        card.has_colored_quality_border =
            border_total > 0 &&
            (static_cast<double>(colored_border_px) / static_cast<double>(border_total)) >= 0.22;
        card.selected_ring =
            ring_total > 0 &&
            (static_cast<double>(bright_ring_px) / static_cast<double>(ring_total)) >= 0.40;
        cards.push_back(card);
    }

    if (cards.empty()) return cards;

    // 按行聚类并做行优先排序，确保 cards[0] 稳定对应背包第 1 行第 1 格家具。
    std::sort(cards.begin(), cards.end(), [](const auto& a, const auto& b) {
        return a.center.y < b.center.y;
    });
    const int row_tol = std::max(14, static_cast<int>(std::lround(28.0 * s)));
    std::vector<std::vector<BackpackFurnitureCard>> grouped;
    for (const auto& card : cards) {
        if (!grouped.empty() && std::abs(card.center.y - grouped.back().front().center.y) <= row_tol) {
            grouped.back().push_back(card);
        } else {
            grouped.push_back({card});
        }
    }

    std::vector<BackpackFurnitureCard> ordered;
    ordered.reserve(cards.size());
    for (std::size_t r = 0; r < grouped.size(); ++r) {
        auto& row_cards = grouped[r];
        std::sort(row_cards.begin(), row_cards.end(), [](const auto& a, const auto& b) {
            return a.center.x < b.center.x;
        });
        for (std::size_t c = 0; c < row_cards.size(); ++c) {
            row_cards[c].row = static_cast<int>(r);
            row_cards[c].col = static_cast<int>(c);
            ordered.push_back(row_cards[c]);
        }
    }
    return ordered;
}

std::optional<std::pair<Point, bool>> detect_backpack_dye_button(const ImageView& frame_bgr,
                                                                 const CoordMapper& mapper,
                                                                 const std::vector<OcrHit>& button_ocr_hits) {
    (void)mapper;
    std::optional<std::pair<Point, bool>> fallback_dim;
    for (const auto& h : button_ocr_hits) {
        if (h.box.empty() || !std::isfinite(h.score) || h.score < 0.35) continue;
        if (!matches_dye_button_label(h.text)) continue;
        const bool lit = is_button_patch_lit(frame_bgr, h.box);
        if (lit) {
            return std::make_pair(h.box.center(), true);
        }
        if (!fallback_dim.has_value()) {
            fallback_dim = std::make_pair(h.box.center(), false);
        }
    }
    return fallback_dim;
}

// ============================================================================
// 付费/商城安全门、双帧确认弹窗、顶部气泡与成功页识别
// ============================================================================

DyeSafetyCheckResult check_dyeing_texts_safety(const std::vector<std::string>& texts) {
    if (texts.empty()) return DyeSafetyCheckResult{true, {}};

    const auto& lex = perception::default_ui_lexicon();
    // 复用全局单一真源词表：严禁用含裸「消耗」的 BlockingOverlayForbid，避免误杀合法的「消耗色彩罐头」。
    if (const auto hit = lex.find_first_match(texts, perception::LexiconCategory::BattlePassPayForbid);
        hit.has_value()) {
        return DyeSafetyCheckResult{false, std::string(*hit)};
    }
    if (const auto hit = lex.find_first_match(texts, perception::LexiconCategory::PanelCloseForbid);
        hit.has_value()) {
        return DyeSafetyCheckResult{false, std::string(*hit)};
    }
    if (const auto hit = lex.find_first_match(texts, perception::LexiconCategory::BlockingExitForbid);
        hit.has_value()) {
        return DyeSafetyCheckResult{false, std::string(*hit)};
    }

    for (const auto& raw : texts) {
        const std::string norm = normalize_dye_text(raw);
        if (norm.empty()) continue;
        for (const auto kw : kExtraUnsafeKeywords) {
            if (norm.find(kw) != std::string::npos) {
                return DyeSafetyCheckResult{false, std::string(kw)};
            }
        }
    }
    return DyeSafetyCheckResult{true, {}};
}

DyeSafetyCheckResult check_dyeing_ocr_safety(const std::vector<OcrHit>& hits) {
    std::vector<std::string> texts;
    texts.reserve(hits.size());
    for (const auto& h : hits) {
        if (!std::isfinite(h.score) || h.score < 0.25) continue;
        if (!h.text.empty()) texts.push_back(h.text);
    }
    return check_dyeing_texts_safety(texts);
}

DyeConfirmModalDetection detect_dye_confirm_modal(const ImageView& frame_bgr,
                                                  const CoordMapper& mapper,
                                                  const std::vector<OcrHit>& modal_ocr_hits) {
    DyeConfirmModalDetection out{};
    // 1. 最高优先级：付费/商城/购买/星钻/格连商店/退出风险硬阻断（零点击）。
    const auto safety = check_dyeing_ocr_safety(modal_ocr_hits);
    if (!safety.safe) {
        out.blocked_unsafe = true;
        out.unsafe_keyword = safety.matched_keyword;
        return out;
    }
    if (modal_ocr_hits.empty()) return out;

    const Rect modal_roi = mapper.map_roi(FurnitureDyeLayout720::kConfirmModalRoi);
    const int lower_half_y = modal_roi.y + modal_roi.h / 3;

    std::optional<OcrHit> apply_hit;
    bool has_cancel = false;
    bool has_dye_context = false;
    for (const auto& h : modal_ocr_hits) {
        if (h.box.empty() || !std::isfinite(h.score) || h.score < 0.35) continue;
        const std::string norm = normalize_dye_text(h.text);
        if (norm.empty()) continue;

        if (norm == "取消" || norm == "cancel" || norm == "算了" || norm == "返回") {
            has_cancel = true;
            continue;
        }
        if (norm.find("染色") != std::string::npos || norm.find("色彩罐头") != std::string::npos ||
            norm.find("颜色") != std::string::npos || norm.find("外观") != std::string::npos ||
            norm.find("覆盖") != std::string::npos || norm.find("应用") != std::string::npos) {
            has_dye_context = true;
        }
        if (matches_confirm_button_label(h.text) && h.box.center().y >= lower_half_y) {
            if (!apply_hit.has_value() || h.box.center().x > apply_hit->box.center().x) {
                apply_hit = h;
            }
        }
    }

    if (!apply_hit.has_value()) return out;
    const bool has_visual_card = has_center_dialog_card_visual(frame_bgr, mapper);
    if (!has_cancel && !has_dye_context && !has_visual_card) {
        return out;
    }

    out.visible = true;
    out.apply_button = apply_hit->box.center();
    out.modal_box = modal_roi;
    return out;
}

bool are_confirm_modals_consistent(const DyeConfirmModalDetection& prev,
                                   const DyeConfirmModalDetection& curr,
                                   double max_shift_px) noexcept {
    if (!prev.visible || !curr.visible || prev.blocked_unsafe || curr.blocked_unsafe) {
        return false;
    }
    const double dx = static_cast<double>(curr.apply_button.x - prev.apply_button.x);
    const double dy = static_cast<double>(curr.apply_button.y - prev.apply_button.y);
    return std::hypot(dx, dy) <= std::max(0.0, max_shift_px);
}

DyeToastDetection detect_dye_toast(const ImageView& frame_bgr,
                                   const CoordMapper& mapper,
                                   const std::vector<OcrHit>& top_ocr_hits) {
    DyeToastDetection out{};
    if (const auto box = detect_visual_top_toast_box(frame_bgr, mapper); box.has_value()) {
        out.visible = true;
        out.box = *box;
    }

    std::string joined;
    for (const auto& h : top_ocr_hits) {
        if (!std::isfinite(h.score) || h.score < 0.30 || h.text.empty()) continue;
        if (!joined.empty()) joined += " ";
        joined += h.text;
        if (out.box.empty() && !h.box.empty()) out.box = h.box;
    }

    if (!joined.empty()) {
        out.text = joined;
        const std::string norm = normalize_dye_text(joined);
        for (const auto kw : kInsufficientKeywords) {
            if (norm.find(kw) != std::string::npos) {
                out.visible = true;
                out.insufficient_cans = true;
                return out;
            }
        }
        // 组合词兜底：同时含「色彩/罐头/染料/染色」与「不足/不够/缺少」即判耗尽。
        const bool has_dye_noun = norm.find("色彩") != std::string::npos ||
                                  norm.find("罐头") != std::string::npos ||
                                  norm.find("染料") != std::string::npos ||
                                  norm.find("染色") != std::string::npos;
        const bool has_short_word = norm.find("不足") != std::string::npos ||
                                    norm.find("不够") != std::string::npos ||
                                    norm.find("缺少") != std::string::npos;
        if (has_dye_noun && has_short_word) {
            out.visible = true;
            out.insufficient_cans = true;
            return out;
        }
        for (const auto kw : kSameColorKeywords) {
            if (norm.find(kw) != std::string::npos) {
                out.visible = true;
                out.same_color_notice = true;
                return out;
            }
        }
    }
    return out;
}

DyeSuccessPageDetection detect_dye_success_page(const ImageView& frame_bgr,
                                                const CoordMapper& mapper,
                                                const std::vector<OcrHit>& bottom_ocr_hits,
                                                const std::vector<OcrHit>* center_ocr_hits) {
    (void)frame_bgr;
    (void)mapper;
    DyeSuccessPageDetection out{};

    if (const auto s1 = check_dyeing_ocr_safety(bottom_ocr_hits); !s1.safe) {
        out.blocked_unsafe = true;
        out.unsafe_keyword = s1.matched_keyword;
        return out;
    }
    if (center_ocr_hits != nullptr) {
        if (const auto s2 = check_dyeing_ocr_safety(*center_ocr_hits); !s2.safe) {
            out.blocked_unsafe = true;
            out.unsafe_keyword = s2.matched_keyword;
            return out;
        }
    }

    // 优先匹配精确「收下」按钮，其次匹配通用继续提示。
    std::optional<OcrHit> fallback_hit;
    for (const auto& h : bottom_ocr_hits) {
        if (h.box.empty() || !std::isfinite(h.score) || h.score < 0.35) continue;
        const std::string norm = normalize_dye_text(h.text);
        if (norm == "收下" || norm == "全部收下" || norm == "accept") {
            out.visible = true;
            out.accept_button = h.box.center();
            return out;
        }
        for (const auto kw : kSuccessAcceptKeywords) {
            if (norm.find(kw) != std::string::npos) {
                if (!fallback_hit.has_value()) fallback_hit = h;
                break;
            }
        }
    }

    if (fallback_hit.has_value()) {
        out.visible = true;
        out.accept_button = fallback_hit->box.center();
    }
    return out;
}

JsonValue build_furniture_dyeing_metric_json(const FurnitureDyeingResult& result) {
    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string(kFurnitureDyeEventName));
    obj.set("schema_version", kFurnitureDyeSchemaVersion);
    obj.set("ok", result.ok);
    obj.set("stopped", result.stopped);
    obj.set("insufficient_cans", result.insufficient_cans);
    obj.set("safety_blocked", result.safety_blocked);
    obj.set("target_rounds", result.target_rounds);
    obj.set("completed_rounds", result.completed_rounds);
    obj.set("stop_reason", result.stop_reason);
    if (result.last_color_index.has_value()) {
        obj.set("last_color_index", *result.last_color_index);
    }
    return obj;
}

// ============================================================================
// 状态机主流程
// ============================================================================

FurnitureDyeingResult run_furniture_dyeing_detailed(TaskContext& ctx,
                                                    const FurnitureDyeingConfig& cfg) {
    FurnitureDyeingResult res{};
    res.target_rounds = cfg.rounds;

    if (!cfg.config_valid) {
        detail::emit_err(ctx, "家具染色参数非法：" + cfg.config_error);
        finalize_result(ctx, res, FurnitureDyeingStopReason::InvalidConfig, false,
                        cfg.config_error.empty() ? "家具染色参数非法" : cfg.config_error);
        return res;
    }
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr || ctx.ocr == nullptr) {
        detail::emit_err(ctx, "家具染色缺少必要运行依赖（frames/touch/clock/ocr）");
        finalize_result(ctx, res, FurnitureDyeingStopReason::MissingDependencies, false,
                        "家具染色缺少必要运行依赖");
        return res;
    }

    const double start_t = clock_now(ctx);
    const double deadline_t = start_t + cfg.max_duration_s;

    auto is_timed_out = [&]() noexcept -> bool {
        return (clock_now(ctx) - start_t) >= cfg.max_duration_s || clock_now(ctx) >= deadline_t;
    };

    enum class Phase : std::uint8_t {
        LocateEntry,
        DyeSelectAndConfirm,
        WaitConfirmModal,
        WaitResultAndAccept,
        WaitSuccessExit,
    };

    Phase phase = Phase::LocateEntry;
    perception::FramePerception fp;
    CoordMapper fallback_mapper(1280, 720);
    std::uint64_t frame_seq = 0;
    detail::TransientCaptureTracker cap_tracker{};

    std::optional<int> last_target_color;
    std::optional<std::pair<int, int>> locked_furniture_cell; // PR #1918：跨轮锁定同一件家具 (row, col)
    std::optional<int> prev_palette_panel_x;                  // PR #1918：面板滑入静止判定 abs(dx)<=2
    int last_present_color_count = kFurnitureDyeColorCount;
    std::optional<DyeConfirmModalDetection> prev_confirm_frame;
    double phase_enter_t = start_t;
    int phase_retries = 0;
    int selected_card_clicks = 0;
    int tab_switch_clicks = 0;
    int same_color_retries = 0;
    int total_ticks = 0;
    const int max_total_ticks = std::max(80, cfg.rounds * 45 + 60);

    auto switch_phase = [&](Phase next) noexcept {
        phase = next;
        phase_enter_t = clock_now(ctx);
        phase_retries = 0;
        if (next != Phase::WaitConfirmModal) {
            prev_confirm_frame.reset();
        }
        if (next != Phase::DyeSelectAndConfirm) {
            prev_palette_panel_x.reset();
        }
        if (next == Phase::LocateEntry) {
            selected_card_clicks = 0;
            tab_switch_clicks = 0;
        }
    };

    detail::emit_info(ctx, "开始家具染色任务：目标 " + std::to_string(cfg.rounds) + " 轮" +
                               (cfg.start_color_index.has_value()
                                    ? ("，首轮目标色块 #" + std::to_string(*cfg.start_color_index))
                                    : ""));

    while (res.completed_rounds < cfg.rounds) {
        if (ctx.should_stop()) {
            res.stopped = true;
            detail::emit_warn(ctx, "收到停止信号，家具染色安全中止（已完成 " +
                                       std::to_string(res.completed_rounds) + "/" +
                                       std::to_string(cfg.rounds) + " 次）");
            finalize_result(ctx, res, FurnitureDyeingStopReason::StoppedByUser, false,
                            "已收到停止信号，完成 " + std::to_string(res.completed_rounds) + "/" +
                                std::to_string(cfg.rounds) + " 次");
            return res;
        }
        if (is_timed_out() || ++total_ticks > max_total_ticks) {
            detail::emit_warn(ctx, "家具染色达到时长/步数上限，安全停机（已完成 " +
                                       std::to_string(res.completed_rounds) + "/" +
                                       std::to_string(cfg.rounds) + " 次）");
            finalize_result(ctx, res, FurnitureDyeingStopReason::DurationLimitReached, false,
                            "达到任务时长上限，安全停机（已完成 " + std::to_string(res.completed_rounds) + "/" +
                                std::to_string(cfg.rounds) + " 次）");
            return res;
        }

        Result<Image> cap;
        std::string cap_err;
        const auto cap_act = cap_tracker.capture(ctx, cap, cap_err);
        if (cap_act == detail::TransientCaptureAction::Retry) {
            continue;
        }
        if (cap_act == detail::TransientCaptureAction::Abort) {
            if (ctx.recheck_stopped()) {
                res.stopped = true;
                finalize_result(ctx, res, FurnitureDyeingStopReason::StoppedByUser, false, "已停止");
                return res;
            }
            detail::emit_err(ctx, "家具染色连续截屏失败：" + cap_err);
            finalize_result(ctx, res, FurnitureDyeingStopReason::CaptureFailed, false,
                            "截屏失败: " + cap_err);
            return res;
        }

        const ImageView fv = cap.value.view();
        const CoordMapper& mapper = resolve_mapper(ctx, fv, fallback_mapper);
        fp.reset_for_frame(fv, ++frame_seq);

        // 每帧最高优先级安全守卫：付费/商城/购买/星钻/格连商店/退出弹窗零点击硬停。
        if (const auto safety = inspect_frame_safety(ctx, fp, mapper); !safety.safe) {
            fp.detach_frame();
            res.safety_blocked = true;
            ctx.emit_risk("furniture_dyeing_payment_or_shop_blocked", safety.matched_keyword);
            detail::emit_err(ctx, "检测到高风险付费/商城弹窗词「" + safety.matched_keyword +
                                      "」，已零点击硬阻断家具染色");
            finalize_result(ctx, res, FurnitureDyeingStopReason::PaymentOrShopModalBlocked, false,
                            "命中付费/商城安全阻断词「" + safety.matched_keyword + "」，已零点击停机");
            return res;
        }

        // 每帧检测顶部「色彩罐头不足」气泡：命中立即安全停机，绝不重复点「确认」。
        const auto top_hits = cached_ocr_roi(ctx, fp, mapper.map_roi(FurnitureDyeLayout720::kTopToastRoi));
        const DyeToastDetection toast = detect_dye_toast(fv, mapper, top_hits);
        if (toast.insufficient_cans) {
            fp.detach_frame();
            res.insufficient_cans = true;
            detail::emit_warn(ctx, "检测到顶部提示「" +
                                       (toast.text.empty() ? std::string("色彩罐头不足") : toast.text) +
                                       "」，立即安全停机（已完成 " + std::to_string(res.completed_rounds) +
                                       "/" + std::to_string(cfg.rounds) + " 次）");
            finalize_result(ctx, res, FurnitureDyeingStopReason::InsufficientDyeCans, true,
                            "色彩罐头不足，安全停机（已完成 " + std::to_string(res.completed_rounds) + "/" +
                                std::to_string(cfg.rounds) + " 次）");
            return res;
        }

        if (phase == Phase::LocateEntry) {
            const auto confirm_hits =
                cached_ocr_roi(ctx, fp, mapper.map_roi(FurnitureDyeLayout720::kPaletteConfirmRoi));
            if (const auto confirm_safety = check_dyeing_ocr_safety(confirm_hits); !confirm_safety.safe) {
                fp.detach_frame();
                res.safety_blocked = true;
                ctx.emit_risk("furniture_dyeing_payment_or_shop_blocked", confirm_safety.matched_keyword);
                detail::emit_err(ctx, "染色确认区命中付费/商城风险词「" + confirm_safety.matched_keyword +
                                          "」，零点击硬阻断");
                finalize_result(ctx, res, FurnitureDyeingStopReason::PaymentOrShopModalBlocked, false,
                                "染色确认区命中风险词「" + confirm_safety.matched_keyword + "」，已零点击停机");
                return res;
            }
            const DyePaletteDetection pal = detect_dye_palette(fv, mapper, &confirm_hits);
            if (pal.valid) {
                const int panel_x = pal.panel_rect.x;
                fp.detach_frame();
                switch_phase(Phase::DyeSelectAndConfirm);
                // 仅作静止比对首帧锚点：进入 DyeSelectAndConfirm 后仍须下一帧满足 abs(dx)<=2 才点击。
                prev_palette_panel_x = panel_x;
                continue;
            }

            // 兼容中途重入：若刚好停在成功页则先点「收下」再进下一轮。
            const auto bottom_hits =
                cached_ocr_roi(ctx, fp, mapper.map_roi(FurnitureDyeLayout720::kSuccessAcceptRoi));
            const DyeSuccessPageDetection succ = detect_dye_success_page(fv, mapper, bottom_hits);
            if (succ.blocked_unsafe) {
                fp.detach_frame();
                res.safety_blocked = true;
                ctx.emit_risk("furniture_dyeing_payment_or_shop_blocked", succ.unsafe_keyword);
                finalize_result(ctx, res, FurnitureDyeingStopReason::PaymentOrShopModalBlocked, false,
                                "成功页安全阻断：" + succ.unsafe_keyword);
                return res;
            }
            if (succ.visible) {
                fp.detach_frame();
                if (!ctx.touch->click(succ.accept_button.x, succ.accept_button.y)) {
                    ++phase_retries;
                }
                if (!sleep_checked(ctx, cfg.action_settle_s)) continue;
                continue;
            }

            const BackpackDyeEntryDetection bag = inspect_backpack_entry(ctx, fp, mapper);
            fp.detach_frame();

            if (bag.in_backpack_panel && !bag.in_furniture_tab && cfg.auto_switch_furniture_tab &&
                tab_switch_clicks < 2) {
                const Point tab_pt = mapper.map_point(FurnitureDyeLayout720::kBackpackFurnitureTabPt);
                ++tab_switch_clicks;
                (void)ctx.touch->click(tab_pt.x, tab_pt.y);
                if (!sleep_checked(ctx, cfg.action_settle_s)) continue;
                continue;
            }

            // PR #1918：优先从 selected_ring 锁定 (row, col)，跨轮始终点回同一件家具，绝不盲点 cards.front()。
            const std::optional<std::pair<int, int>> ringed_cell =
                find_selected_furniture_cell(bag.cards);
            if (!locked_furniture_cell.has_value() && ringed_cell.has_value()) {
                locked_furniture_cell = ringed_cell;
            }

            if (locked_furniture_cell.has_value()) {
                const BackpackFurnitureCard* locked_card = find_furniture_card_by_cell(
                    bag.cards, locked_furniture_cell->first, locked_furniture_cell->second);
                const bool wrong_ring =
                    ringed_cell.has_value() && (*ringed_cell != *locked_furniture_cell);
                if (locked_card != nullptr) {
                    if (bag.dye_button.has_value() && bag.dye_button_lit && !wrong_ring) {
                        (void)ctx.touch->click(bag.dye_button->x, bag.dye_button->y);
                        if (!sleep_checked(ctx, cfg.action_settle_s)) continue;
                        switch_phase(Phase::DyeSelectAndConfirm);
                        continue;
                    }
                    if (selected_card_clicks < 2) {
                        ++selected_card_clicks;
                        (void)ctx.touch->click(locked_card->center.x, locked_card->center.y);
                        if (!sleep_checked(ctx, cfg.action_settle_s)) continue;
                        continue;
                    }
                }
            } else {
                if (bag.dye_button.has_value() && bag.dye_button_lit) {
                    (void)ctx.touch->click(bag.dye_button->x, bag.dye_button->y);
                    if (!sleep_checked(ctx, cfg.action_settle_s)) continue;
                    switch_phase(Phase::DyeSelectAndConfirm);
                    continue;
                }
                // 首轮背包未带亮环时仅在第 0 轮兜底首格并立即锁定其 (row, col)；跨轮后严禁猜测点击。
                if (res.completed_rounds == 0 && !bag.cards.empty() && selected_card_clicks < 2) {
                    const auto& first_card = bag.cards.front();
                    locked_furniture_cell = std::make_pair(first_card.row, first_card.col);
                    ++selected_card_clicks;
                    (void)ctx.touch->click(first_card.center.x, first_card.center.y);
                    if (!sleep_checked(ctx, cfg.action_settle_s)) continue;
                    continue;
                }
            }

            ++phase_retries;
            if (phase_retries > cfg.max_step_retries) {
                const std::string msg =
                    locked_furniture_cell.has_value() &&
                            find_furniture_card_by_cell(bag.cards, locked_furniture_cell->first,
                                                        locked_furniture_cell->second) == nullptr
                        ? "回到背包后未在原位置找到已锁定的家具（列表位置可能已变化），安全停机"
                        : (bag.dye_button.has_value() && !bag.dye_button_lit
                               ? "目标家具的「染色」按钮未亮起（可能不可染色），安全停机"
                               : "未检测到背包家具卡片/亮起「染色」按钮或染色色板界面，安全停机");
                detail::emit_warn(ctx, msg);
                finalize_result(ctx, res, FurnitureDyeingStopReason::FurnitureNotFoundOrLocked, false, msg);
                return res;
            }
            if (!sleep_checked(ctx, cfg.poll_interval_s)) continue;
            continue;
        }

        if (phase == Phase::DyeSelectAndConfirm) {
            const auto confirm_hits =
                cached_ocr_roi(ctx, fp, mapper.map_roi(FurnitureDyeLayout720::kPaletteConfirmRoi));
            // 右下确认区必须先过安全词守卫：命中购买/星钻/前往商城等高危词时零点击立即停机
            if (const auto confirm_safety = check_dyeing_ocr_safety(confirm_hits); !confirm_safety.safe) {
                fp.detach_frame();
                res.safety_blocked = true;
                ctx.emit_risk("furniture_dyeing_payment_or_shop_blocked", confirm_safety.matched_keyword);
                detail::emit_err(ctx, "染色确认区命中付费/商城风险词「" + confirm_safety.matched_keyword +
                                          "」，零点击硬阻断");
                finalize_result(ctx, res, FurnitureDyeingStopReason::PaymentOrShopModalBlocked, false,
                                "染色确认区命中风险词「" + confirm_safety.matched_keyword + "」，已零点击停机");
                return res;
            }
            const DyePaletteDetection pal = detect_dye_palette(fv, mapper, &confirm_hits);
            if (!pal.valid) {
                prev_palette_panel_x.reset();
                // 若界面已退回背包则回到 LocateEntry 重新进入染色页。
                const BackpackDyeEntryDetection bag = inspect_backpack_entry(ctx, fp, mapper);
                fp.detach_frame();
                if (bag.in_backpack_panel && (!bag.cards.empty() || bag.dye_button.has_value())) {
                    switch_phase(Phase::LocateEntry);
                    continue;
                }
                ++phase_retries;
                if (phase_retries > cfg.max_step_retries) {
                    finalize_result(ctx, res, FurnitureDyeingStopReason::StateTimeout, false,
                                    "等待染色色板界面超时，安全停机");
                    return res;
                }
                if (!sleep_checked(ctx, cfg.poll_interval_s)) continue;
                continue;
            }

            // PR #1918：右侧色板滑入静止判定（相邻两帧面板左缘位移 abs(dx) <= 2 才允许点击色块）。
            if (!is_dye_palette_panel_settled(prev_palette_panel_x, pal.panel_rect.x)) {
                prev_palette_panel_x = pal.panel_rect.x;
                fp.detach_frame();
                if (++phase_retries > cfg.max_step_retries * 2) {
                    finalize_result(ctx, res, FurnitureDyeingStopReason::StateTimeout, false,
                                    "等待染色色板滑入静止超时，安全停机");
                    return res;
                }
                if (!sleep_checked(ctx, cfg.poll_interval_s)) continue;
                continue;
            }

            const bool is_first_round = (res.completed_rounds == 0 && !last_target_color.has_value());
            last_present_color_count =
                std::max(1, static_cast<int>(pal.present_blocks.size()));
            const int target_idx = pick_next_dye_color_index(
                pal.selected_index, last_target_color, cfg.start_color_index, is_first_round,
                pal.present_blocks);
            if (target_idx < 0 || target_idx >= kFurnitureDyeColorCount) {
                fp.detach_frame();
                finalize_result(ctx, res, FurnitureDyeingStopReason::FurnitureNotFoundOrLocked, false,
                                "当前家具可用色块不足，无法切换颜色，安全停机");
                return res;
            }
            const Point swatch_pt = pal.slots[static_cast<std::size_t>(target_idx)].center;
            const std::optional<Point> confirm_pt = pal.confirm_button;
            fp.detach_frame();

            if (!confirm_pt.has_value()) {
                ++phase_retries;
                if (phase_retries > cfg.max_step_retries) {
                    finalize_result(ctx, res, FurnitureDyeingStopReason::StateTimeout, false,
                                    "未定位到染色页「确认」按钮，安全停机");
                    return res;
                }
                if (!sleep_checked(ctx, cfg.poll_interval_s)) continue;
                continue;
            }

            // 1) 点击非当前色块
            if (!ctx.touch->click(swatch_pt.x, swatch_pt.y)) {
                ++phase_retries;
                if (!sleep_checked(ctx, cfg.poll_interval_s)) continue;
                continue;
            }
            last_target_color = target_idx;
            res.last_color_index = target_idx;
            if (!sleep_checked(ctx, cfg.action_settle_s)) continue;
            if (ctx.should_stop()) continue;

            // 2) 点击「确认」
            if (!ctx.touch->click(confirm_pt->x, confirm_pt->y)) {
                ++phase_retries;
                if (!sleep_checked(ctx, cfg.poll_interval_s)) continue;
                continue;
            }
            if (!sleep_checked(ctx, cfg.action_settle_s)) continue;
            switch_phase(Phase::WaitConfirmModal);
            continue;
        }

        if (phase == Phase::WaitConfirmModal) {
            if (toast.same_color_notice) {
                fp.detach_frame();
                const int retry_cap = std::clamp(last_present_color_count, 2, kFurnitureDyeColorCount);
                if (++same_color_retries >= retry_cap) {
                    finalize_result(ctx, res, FurnitureDyeingStopReason::StateTimeout, false,
                                    "连续多个有效色块均触发同色提示，安全停机");
                    return res;
                }
                // 偶发同色提示时推进至下一有效色块重试，受 consecutive 上限保护。
                switch_phase(Phase::DyeSelectAndConfirm);
                continue;
            }

            const auto modal_hits =
                cached_ocr_roi(ctx, fp, mapper.map_roi(FurnitureDyeLayout720::kConfirmModalRoi));
            const DyeConfirmModalDetection modal = detect_dye_confirm_modal(fv, mapper, modal_hits);
            if (modal.blocked_unsafe) {
                fp.detach_frame();
                res.safety_blocked = true;
                ctx.emit_risk("furniture_dyeing_payment_or_shop_blocked", modal.unsafe_keyword);
                detail::emit_err(ctx, "确认弹窗命中付费/商城风险词「" + modal.unsafe_keyword +
                                          "」，零点击硬阻断");
                finalize_result(ctx, res, FurnitureDyeingStopReason::PaymentOrShopModalBlocked, false,
                                "确认弹窗命中风险词「" + modal.unsafe_keyword + "」，已零点击停机");
                return res;
            }

            if (modal.visible) {
                const double max_shift = 24.0 * std::max(0.5, mapper.scale());
                if (prev_confirm_frame.has_value() &&
                    are_confirm_modals_consistent(*prev_confirm_frame, modal, max_shift)) {
                    const Point apply_pt = modal.apply_button;
                    fp.detach_frame();
                    prev_confirm_frame.reset();
                    if (!ctx.touch->click(apply_pt.x, apply_pt.y)) {
                        ++phase_retries;
                        if (!sleep_checked(ctx, cfg.poll_interval_s)) continue;
                        continue;
                    }
                    if (!sleep_checked(ctx, cfg.action_settle_s)) continue;
                    switch_phase(Phase::WaitResultAndAccept);
                    continue;
                }
                // 第 1 帧记录快照，等待第 2 帧一致核验后再点击，杜绝过渡闪帧或突现付费弹窗误点。
                prev_confirm_frame = modal;
                fp.detach_frame();
                if (!sleep_checked(ctx, cfg.poll_interval_s)) continue;
                continue;
            }

            // 弹窗中断或消失，清空首帧缓存。
            prev_confirm_frame.reset();

            // 兼容无确认弹窗直达成功页的极速路径（或已跳过弹窗进入成功页）。
            const auto bottom_hits =
                cached_ocr_roi(ctx, fp, mapper.map_roi(FurnitureDyeLayout720::kSuccessAcceptRoi));
            const DyeSuccessPageDetection succ = detect_dye_success_page(fv, mapper, bottom_hits);
            if (succ.blocked_unsafe) {
                fp.detach_frame();
                res.safety_blocked = true;
                ctx.emit_risk("furniture_dyeing_payment_or_shop_blocked", succ.unsafe_keyword);
                detail::emit_err(ctx, "等待确认弹窗时底部区域命中付费/商城风险词「" + succ.unsafe_keyword +
                                          "」，零点击硬阻断");
                finalize_result(ctx, res, FurnitureDyeingStopReason::PaymentOrShopModalBlocked, false,
                                "等待确认弹窗时底部命中风险词「" + succ.unsafe_keyword + "」，已零点击停机");
                return res;
            }
            if (succ.visible) {
                fp.detach_frame();
                switch_phase(Phase::WaitResultAndAccept);
                continue;
            }

            // 点确认后若仅检测到视觉顶部提示气泡（OCR 未读出具体文案）且无确认弹窗，保守停机防止反复猛点确认。
            if (toast.visible && (clock_now(ctx) - phase_enter_t) >= std::min(1.2, cfg.confirm_timeout_s)) {
                fp.detach_frame();
                res.insufficient_cans = true;
                detail::emit_warn(ctx, "点确认后检测到顶部提示气泡且未弹出确认框，按材料不足安全停机");
                finalize_result(ctx, res, FurnitureDyeingStopReason::InsufficientDyeCans, true,
                                "点确认后出现顶部提示气泡，已安全停机（已完成 " +
                                    std::to_string(res.completed_rounds) + "/" + std::to_string(cfg.rounds) + " 次）");
                return res;
            }

            fp.detach_frame();
            if ((clock_now(ctx) - phase_enter_t) >= cfg.confirm_timeout_s ||
                ++phase_retries > cfg.max_step_retries) {
                detail::emit_warn(ctx, "等待染色确认弹窗超时（未检测到稳定确认框），安全停机");
                finalize_result(ctx, res, FurnitureDyeingStopReason::StateTimeout, false,
                                "等待染色确认弹窗超时（已完成 " + std::to_string(res.completed_rounds) + "/" +
                                    std::to_string(cfg.rounds) + " 次）");
                return res;
            }
            if (!sleep_checked(ctx, cfg.poll_interval_s)) continue;
            continue;
        }

        if (phase == Phase::WaitResultAndAccept) {
            const auto bottom_hits =
                cached_ocr_roi(ctx, fp, mapper.map_roi(FurnitureDyeLayout720::kSuccessAcceptRoi));
            const auto center_hits =
                cached_ocr_roi(ctx, fp, mapper.map_roi(FurnitureDyeLayout720::kConfirmModalRoi));
            const DyeSuccessPageDetection succ =
                detect_dye_success_page(fv, mapper, bottom_hits, &center_hits);
            if (succ.blocked_unsafe) {
                fp.detach_frame();
                res.safety_blocked = true;
                ctx.emit_risk("furniture_dyeing_payment_or_shop_blocked", succ.unsafe_keyword);
                finalize_result(ctx, res, FurnitureDyeingStopReason::PaymentOrShopModalBlocked, false,
                                "成功页命中风险词「" + succ.unsafe_keyword + "」，已零点击停机");
                return res;
            }
            if (succ.visible) {
                const Point accept_pt = succ.accept_button;
                fp.detach_frame();
                if (!ctx.touch->click(accept_pt.x, accept_pt.y)) {
                    ++phase_retries;
                    if (!sleep_checked(ctx, cfg.poll_interval_s)) continue;
                    continue;
                }
                if (!sleep_checked(ctx, cfg.action_settle_s)) continue;
                switch_phase(Phase::WaitSuccessExit);
                continue;
            }

            if (const auto skip_pt = detect_skip_badge_point(ctx, fp, mapper); skip_pt.has_value()) {
                fp.detach_frame();
                (void)ctx.touch->click(skip_pt->x, skip_pt->y);
                if (!sleep_checked(ctx, cfg.action_settle_s)) continue;
                continue;
            }

            fp.detach_frame();
            if ((clock_now(ctx) - phase_enter_t) >= cfg.result_timeout_s ||
                ++phase_retries > cfg.max_step_retries * 2) {
                detail::emit_warn(ctx, "等待染色成功页「收下」超时，安全停机");
                finalize_result(ctx, res, FurnitureDyeingStopReason::StateTimeout, false,
                                "等待染色成功页超时（已完成 " + std::to_string(res.completed_rounds) + "/" +
                                    std::to_string(cfg.rounds) + " 次）");
                return res;
            }
            if (!sleep_checked(ctx, cfg.poll_interval_s)) continue;
            continue;
        }

        if (phase == Phase::WaitSuccessExit) {
            const auto bottom_hits =
                cached_ocr_roi(ctx, fp, mapper.map_roi(FurnitureDyeLayout720::kSuccessAcceptRoi));
            const DyeSuccessPageDetection succ = detect_dye_success_page(fv, mapper, bottom_hits);
            if (succ.blocked_unsafe) {
                fp.detach_frame();
                res.safety_blocked = true;
                ctx.emit_risk("furniture_dyeing_payment_or_shop_blocked", succ.unsafe_keyword);
                finalize_result(ctx, res, FurnitureDyeingStopReason::PaymentOrShopModalBlocked, false,
                                "退出成功页时命中风险词「" + succ.unsafe_keyword + "」，已零点击停机");
                return res;
            }
            if (succ.visible) {
                fp.detach_frame();
                if (++phase_retries > cfg.max_step_retries) {
                    finalize_result(ctx, res, FurnitureDyeingStopReason::StateTimeout, false,
                                    "点击「收下」后未能退出成功页，安全停机");
                    return res;
                }
                (void)ctx.touch->click(succ.accept_button.x, succ.accept_button.y);
                if (!sleep_checked(ctx, cfg.action_settle_s)) continue;
                continue;
            }

            // 已确认离开成功页才计次，避免未结算虚计数。
            ++res.completed_rounds;
            same_color_retries = 0;
            detail::emit_info(ctx, "已完成第 " + std::to_string(res.completed_rounds) + "/" +
                                       std::to_string(cfg.rounds) + " 次家具染色");

            if (res.completed_rounds >= cfg.rounds) {
                fp.detach_frame();
                break;
            }

            // 依据落点画面自动决定回到背包重新选家具，或直接在染色页继续下一轮。
            const auto confirm_hits =
                cached_ocr_roi(ctx, fp, mapper.map_roi(FurnitureDyeLayout720::kPaletteConfirmRoi));
            const DyePaletteDetection pal = detect_dye_palette(fv, mapper, &confirm_hits);
            const std::optional<int> next_panel_x =
                pal.valid ? std::optional<int>(pal.panel_rect.x) : std::nullopt;
            fp.detach_frame();
            switch_phase(pal.valid ? Phase::DyeSelectAndConfirm : Phase::LocateEntry);
            prev_palette_panel_x = next_panel_x;
            continue;
        }
    }

    detail::emit_ok(ctx, "家具染色完成：共完成 " + std::to_string(res.completed_rounds) + "/" +
                             std::to_string(cfg.rounds) + " 次");
    finalize_result(ctx, res, FurnitureDyeingStopReason::Completed, true,
                    "家具染色完成（" + std::to_string(res.completed_rounds) + "/" +
                        std::to_string(cfg.rounds) + " 次）");
    return res;
}

bool run_furniture_dyeing(TaskContext& ctx, const std::string& param_json) {
    const auto cfg = FurnitureDyeingConfig::from_json(param_json);
    const auto res = run_furniture_dyeing_detailed(ctx, cfg);
    return res.ok;
}

} // namespace petit
