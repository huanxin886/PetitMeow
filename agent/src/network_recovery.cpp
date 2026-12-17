#include "petit/network_recovery.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <utility>

#include "petit/coastal/coastal_micro_runner.hpp"
#include "petit/json_lite.hpp"
#include "petit/route_metrics.hpp"
#include "petit/task_recovery.hpp"
#include "petit/virtual_joystick.hpp"
#include "task_internal.hpp"

namespace petit {

namespace {

constexpr double kModalCenterX720 = 640.0;
constexpr double kModalCenterY720 = 360.0;
constexpr double kRightReconnectFallbackX720 = 752.0;
constexpr double kRightReconnectFallbackY720 = 454.0;

// 网络断线弹窗正文关键词（对齐上游 network_recovery.py）。
constexpr std::array<std::string_view, 22> kDisconnectTextKeywords = {
    "网络异常",
    "网络波动",
    "网络连接异常",
    "网络连接失败",
    "网络连接中断",
    "网络连接已断开",
    "网络断开",
    "网络中断",
    "网络错误",
    "连接异常",
    "连接已断开",
    "连接断开",
    "连接中断",
    "连接超时",
    "连接失败",
    "与服务器断开",
    "服务器连接失败",
    "服务器断开",
    "请重新登录",
    "重新登录(",
    "请检查网络",
    "断线重连",
};

constexpr std::array<std::string_view, 2> kExplicitReconnectButtonKeywords = {
    "重新连接",
    "重连",
};

constexpr std::array<std::string_view, 2> kGenericReconnectButtonKeywords = {
    "重新登录",
    "重试",
};

constexpr std::array<std::string_view, 2> kConfirmFallbackKeywords = {
    "确定",
    "确认",
};

// 硬阻断词表 1：支付/充值/消费词（共享常量，统一用于正文阻断与按钮禁点，杜绝遗漏）。
constexpr std::array<std::string_view, 9> kPaymentKeywords = {
    "购买",
    "充值",
    "支付",
    "续费",
    "付款",
    "开通",
    "订阅",
    "¥",
    "￥",
};

// 按钮级禁点词（含左侧退出按钮与全部支付词）。
constexpr std::array<std::string_view, 5> kExitButtonForbidKeywords = {
    "退出游戏",
    "退出",
    "离开",
    "关闭游戏",
    "取消",
};

constexpr std::array<std::string_view, 3> kLeftExitButtonKeywords = {
    "退出游戏",
    "退出",
    "离开",
};

// 硬阻断词表 2：纯退出游戏确认弹窗词。
constexpr std::array<std::string_view, 4> kPureExitModalKeywords = {
    "确定退出游戏",
    "确认退出游戏",
    "是否退出游戏",
    "是否确认退出",
};

// 硬阻断词表 3：人工登录 / 扫码 / 密码 / 验证码 / 异地顶号 / 账号风控词。
// 所有英文项均以小写存储，匹配前对 OCR 合并串做 ASCII 转小写（UTF-8 中文原样保留）。
constexpr std::array<std::string_view, 31> kRemoteLoginRiskKeywords = {
    "异地登录",
    "顶号",
    "其他设备登录",
    "已在其他设备",
    "登录状态已失效",
    "您的账号已在其他设备",
    "被迫下线",
    "别处登录",
    "在别处登录",
    "其他地点登录",
    "其他地方登录",
    "另一台设备",
    "另一设备",
    "其他客户端",
    "其他终端",
    "同一账号",
    "重复登录",
    "强制下线",
    "被踢下线",
    "账号已下线",
    "已下线",
    "登录已失效",
    "登录失效",
    "登录已过期",
    "登录过期",
    "登录凭证",
    "会话已失效",
    "logged in on another",
    "logged in elsewhere",
    "kicked",
    "session expired",
};

constexpr std::array<std::string_view, 6> kHardSecurityCaptchaKeywords = {
    "图形验证码",
    "滑动验证",
    "行为验证",
    "安全验证",
    "人机验证",
    "请完成验证",
};

constexpr std::array<std::string_view, 5> kAccountRestrictKeywords = {
    "账号异常",
    "账号封禁",
    "封停",
    "风险提示",
    "环境异常",
};

// 可受顶部「欢迎进入游戏」淡出豁免的常规登录表单/验证码词（若同时命中上述硬风控词则永不豁免）。
constexpr std::array<std::string_view, 7> kSoftManualLoginKeywords = {
    "验证码",
    "密码登录",
    "扫码登录",
    "账号登录",
    "手机登录",
    "请输入密码",
    "切换账号",
};

constexpr std::array<std::string_view, 9> kUpdateOrRestartKeywords = {
    "重新启动",
    "重启游戏",
    "需要重启",
    "请重启",
    "发现新版本",
    "资源更新",
    "需要更新",
    "下载更新",
    "更新资源",
};

constexpr std::array<std::string_view, 4> kTitleStartKeywords = {
    "开始游戏",
    "開始遊戲",
    "点击开始",
    "Start Game",
};

constexpr std::array<std::string_view, 7> kTitleEnterKeywords = {
    "进入游戏",
    "進入遊戲",
    "点击进入",
    "點擊進入",
    "点击屏幕进入",
    "点击任意位置进入",
    "Tap to Enter",
};

constexpr std::array<std::string_view, 14> kContinuePopupKeywords = {
    "点击任意处领取奖励",
    "点击任意位置领取奖励",
    "点击任意区域领取奖励",
    "点击空白处领取奖励",
    "点击屏幕领取奖励",
    "点击任意处领取",
    "点击空白处领取",
    "点击屏幕领取",
    "点击屏幕继续",
    "点击空白处继续",
    "点击任意位置继续",
    "点击任意处继续",
    "点击继续",
    "跳过",
};

template <std::size_t N>
bool contains_any_kw(std::string_view text, const std::array<std::string_view, N>& kws) noexcept {
    if (text.empty()) return false;
    for (std::string_view kw : kws) {
        if (!kw.empty() && text.find(kw) != std::string_view::npos) {
            return true;
        }
    }
    return false;
}

bool is_forbidden_button_text(std::string_view text) noexcept {
    return contains_any_kw(text, kExitButtonForbidKeywords) || contains_any_kw(text, kPaymentKeywords);
}

std::string trim_copy(std::string_view sv) {
    while (!sv.empty() && static_cast<unsigned char>(sv.front()) <= 0x20u) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && static_cast<unsigned char>(sv.back()) <= 0x20u) {
        sv.remove_suffix(1);
    }
    return std::string(sv);
}

std::string ascii_lower_copy(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        const auto uc = static_cast<unsigned char>(c);
        out.push_back((uc >= 'A' && uc <= 'Z') ? static_cast<char>(uc - 'A' + 'a') : c);
    }
    return out;
}

// 仅保留 UTF-8 常用汉字（U+4E00..U+9FFF），用于「确定/确认」纯按钮文本精确比对。
std::string extract_cjk_only(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i + 2 < text.size()) {
        const auto b0 = static_cast<unsigned char>(text[i]);
        if ((b0 & 0xF0u) == 0xE0u) {
            const auto b1 = static_cast<unsigned char>(text[i + 1]);
            const auto b2 = static_cast<unsigned char>(text[i + 2]);
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
                const std::uint32_t cp =
                    ((static_cast<std::uint32_t>(b0 & 0x0Fu) << 12) |
                     (static_cast<std::uint32_t>(b1 & 0x3Fu) << 6) |
                     static_cast<std::uint32_t>(b2 & 0x3Fu));
                if (cp >= 0x4E00u && cp <= 0x9FFFu) {
                    out.push_back(text[i]);
                    out.push_back(text[i + 1]);
                    out.push_back(text[i + 2]);
                }
                i += 3;
                continue;
            }
        }
        ++i;
    }
    return out;
}

// UTF-8 安全前缀截断，避免在多字节中文字符中间截断导致乱码。
std::string truncate_utf8(std::string_view s, std::size_t max_bytes) {
    if (s.size() <= max_bytes) return std::string(s);
    std::size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    return std::string(s.substr(0, cut));
}

double clamp_vscale(double vscale) noexcept {
    if (!std::isfinite(vscale) || vscale <= 0.0) return 1.0;
    return std::clamp(vscale, 0.65, 1.35);
}

// 围绕 720p 中心 (640, 360) 做双向缩放并经 CoordMapper 映射到当前移动端动态安全区。
// 16:10 平板场景下 Unity 可能按 MatchWidth(xy 同缩 base_vscale) 或 MatchHeight(xy=1.0) 渲染弹窗。
Rect map_centered_modal_rect(const CoordMapper& mapper,
                             double x1_720,
                             double y1_720,
                             double x2_720,
                             double y2_720,
                             double xscale,
                             double yscale) {
    const double xs = clamp_vscale(xscale);
    const double ys = clamp_vscale(yscale);
    const double dx = (x1_720 - kModalCenterX720) * xs;
    const double dy = (y1_720 - kModalCenterY720) * ys;
    const double w = std::max(1.0, (x2_720 - x1_720) * xs);
    const double h = std::max(1.0, (y2_720 - y1_720) * ys);
    return mapper.map_roi({Anchor::Center, dx, dy, w, h});
}

Point map_centered_modal_point(const CoordMapper& mapper, double x_720, double y_720, double vscale) {
    const double vs = clamp_vscale(vscale);
    return mapper.map_point({Anchor::Center, x_720 - kModalCenterX720, (y_720 - kModalCenterY720) * vs});
}

struct BandPixelStats {
    int count = 0;
    int pass_count = 0;
    double mean_gray = 0.0;
    double std_gray = 0.0;
    double median_gray = 0.0;
    double pass_std_gray = 0.0;
    double pass_median_gray = 0.0;
};

// 采样 1~2 个矩形条带并计算全像素与命中像素各自的灰度统计（pass_std_gray 抗多行深色文字笔画干扰）。
template <typename Pred>
BandPixelStats sample_modal_bands(const ImageView& bgr,
                                  const std::vector<Rect>& rects,
                                  int step,
                                  Pred&& pred) {
    BandPixelStats out{};
    if (bgr.empty() || bgr.channels() < 3) return out;
    const int s = std::max(1, step);
    const int ch = bgr.channels();
    std::vector<double> grays;
    std::vector<double> pass_grays;
    double sum = 0.0;
    double sq = 0.0;
    double pass_sum = 0.0;
    double pass_sq = 0.0;
    for (const Rect& raw_r : rects) {
        const Rect r = raw_r.clamped(bgr.width(), bgr.height());
        if (r.empty()) continue;
        for (int y = r.y; y < r.bottom(); y += s) {
            const std::uint8_t* row = bgr.row(y);
            for (int x = r.x; x < r.right(); x += s) {
                const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
                const int b = p[0];
                const int g = p[1];
                const int rv = p[2];
                const int gray = (b + 2 * g + rv) / 4;
                const double gd = static_cast<double>(gray);
                if (pred(b, g, rv, gray)) {
                    ++out.pass_count;
                    pass_grays.push_back(gd);
                    pass_sum += gd;
                    pass_sq += gd * gd;
                }
                grays.push_back(gd);
                sum += gd;
                sq += gd * gd;
            }
        }
    }
    out.count = static_cast<int>(grays.size());
    if (out.count <= 0) return out;
    out.mean_gray = sum / static_cast<double>(out.count);
    const double var = std::max(0.0, sq / static_cast<double>(out.count) - out.mean_gray * out.mean_gray);
    out.std_gray = std::sqrt(var);
    out.median_gray = percentile(std::move(grays), 50.0);
    if (!pass_grays.empty()) {
        const double pmean = pass_sum / static_cast<double>(pass_grays.size());
        const double pvar = std::max(0.0, pass_sq / static_cast<double>(pass_grays.size()) - pmean * pmean);
        out.pass_std_gray = std::sqrt(pvar);
        out.pass_median_gray = percentile(std::move(pass_grays), 50.0);
    }
    return out;
}

bool detect_center_prompt_modal_at_scale(const ImageView& bgr,
                                         const CoordMapper& mapper,
                                         double xscale,
                                         double yscale) {
    const double sc = std::max(0.25, mapper.scale());
    const int step3 = std::max(1, static_cast<int>(std::lround(3.0 * sc)));
    const int step2 = std::max(1, static_cast<int>(std::lround(2.0 * sc)));

    // 1. 正文上下两条暖米白带：改用通过像素的标准差与占比，容忍 2~3 行深色正文文字落入采样带。
    const Rect c1 = map_centered_modal_rect(mapper, 415.0, 232.0, 865.0, 292.0, xscale, yscale);
    const Rect c2 = map_centered_modal_rect(mapper, 415.0, 376.0, 865.0, 412.0, xscale, yscale);
    const auto cream = sample_modal_bands(bgr, {c1, c2}, step3, [](int b, int g, int r, int) {
        const int mx = std::max({b, g, r});
        const int mn = std::min({b, g, r});
        const int sat = (mx > 0) ? ((mx - mn) * 255 / mx) : 0;
        return mx >= 145 && sat <= 60 && r >= (b - 4) && (r - b) <= 55;
    });
    if (cream.count <= 0 || cream.pass_count <= 0) return false;
    if (static_cast<double>(cream.pass_count) / static_cast<double>(cream.count) < 0.62) return false;
    if (cream.pass_std_gray > 16.0) return false;

    // 2. 顶部深炭色标题栏左右翼（避开居中白色「提示」字样）。
    const Rect h1 = map_centered_modal_rect(mapper, 420.0, 178.0, 565.0, 208.0, xscale, yscale);
    const Rect h2 = map_centered_modal_rect(mapper, 715.0, 178.0, 860.0, 208.0, xscale, yscale);
    const auto hdr = sample_modal_bands(bgr, {h1, h2}, step2, [](int b, int g, int r, int gray) {
        const int mx = std::max({b, g, r});
        const int mn = std::min({b, g, r});
        const int sat = (mx > 0) ? ((mx - mn) * 255 / mx) : 0;
        return gray >= 25 && gray <= 135 && sat <= 55;
    });
    if (hdr.count <= 0) return false;
    if (static_cast<double>(hdr.pass_count) / static_cast<double>(hdr.count) < 0.82) return false;
    if (hdr.std_gray > 20.0) return false;
    if ((cream.pass_median_gray - hdr.median_gray) < 75.0) return false;

    // 3. 弹窗底部深色按钮胶囊带（兼容单窄按钮占比 ~20% 以上，不再要求双宽按钮 >= 30%）。
    const Rect btn = map_centered_modal_rect(mapper, 435.0, 434.0, 845.0, 474.0, xscale, yscale);
    const double dark_thr = std::min(125.0, cream.pass_median_gray - 70.0);
    const auto btn_stats = sample_modal_bands(bgr, {btn}, step2, [dark_thr](int, int, int, int gray) {
        return static_cast<double>(gray) <= dark_thr;
    });
    if (btn_stats.count <= 0) return false;
    return (static_cast<double>(btn_stats.pass_count) / static_cast<double>(btn_stats.count)) >= 0.18;
}

bool detect_warm_card_modal_at_scale(const ImageView& bgr,
                                     const CoordMapper& mapper,
                                     double xscale,
                                     double yscale) {
    const double sc = std::max(0.25, mapper.scale());
    const int step4 = std::max(1, static_cast<int>(std::lround(4.0 * sc)));
    auto is_warm_or_light_card = [](int b, int g, int r, int) {
        const int mx = std::max({b, g, r});
        const int mn = std::min({b, g, r});
        const int sat = (mx > 0) ? ((mx - mn) * 255 / mx) : 0;
        return mx >= 165 && sat <= 55 && r >= (b - 8) && (r - b) <= 55;
    };

    // 居中核心卡片区 Center(-220, -130, 440, 210) -> 720p (420..860, 230..440)。
    const Rect card_roi = map_centered_modal_rect(mapper, 420.0, 230.0, 860.0, 440.0, xscale, yscale);
    const auto card = sample_modal_bands(bgr, {card_roi}, step4, is_warm_or_light_card);
    if (card.count <= 0 || card.pass_count <= 0) return false;
    const double card_ratio = static_cast<double>(card.pass_count) / static_cast<double>(card.count);
    if (card_ratio < 0.50 || card.pass_std_gray > 18.0) return false;

    // 排除整屏纯白/雪地/过场画面：四角不可大面积呈现同样浅白底色。
    const Rect tl = mapper.map_roi({Anchor::TopLeft, 20.0, 20.0, 100.0, 100.0});
    const Rect tr = mapper.map_roi({Anchor::TopRight, -120.0, 20.0, 100.0, 100.0});
    const Rect bl = mapper.map_roi({Anchor::BottomLeft, 20.0, -120.0, 100.0, 100.0});
    const Rect br = mapper.map_roi({Anchor::BottomRight, -120.0, -120.0, 100.0, 100.0});
    const auto top_corners = sample_modal_bands(bgr, {tl, tr}, step4, is_warm_or_light_card);
    const auto all_corners = sample_modal_bands(bgr, {tl, tr, bl, br}, step4, is_warm_or_light_card);
    if (top_corners.count > 0 &&
        static_cast<double>(top_corners.pass_count) / static_cast<double>(top_corners.count) >= 0.70) {
        return false;
    }
    if (all_corners.count > 0 &&
        static_cast<double>(all_corners.pass_count) / static_cast<double>(all_corners.count) >= 0.65) {
        return false;
    }

    // 确认弹窗卡片与外部背景存在明显亮度反差，或卡片内部/底部存在深色文字/按钮对比区。
    if (all_corners.count > 0 && (card.pass_median_gray - all_corners.mean_gray) >= 35.0) {
        return true;
    }
    const Rect contrast_roi = map_centered_modal_rect(mapper, 420.0, 240.0, 860.0, 480.0, xscale, yscale);
    const double dark_thr = card.pass_median_gray - 55.0;
    const auto contrast = sample_modal_bands(bgr, {contrast_roi}, step4, [dark_thr](int, int, int, int gray) {
        return static_cast<double>(gray) <= dark_thr;
    });
    return contrast.count > 0 &&
           (static_cast<double>(contrast.pass_count) / static_cast<double>(contrast.count)) >= 0.015;
}

bool has_dark_right_pill(const ImageView& bgr, const CoordMapper& mapper, double vscale) {
    if (bgr.empty() || bgr.channels() < 3) return false;
    const double sc = std::max(0.25, mapper.scale());
    const int step2 = std::max(1, static_cast<int>(std::lround(2.0 * sc)));
    const Rect pill = map_centered_modal_rect(mapper, 655.0, 434.0, 850.0, 474.0, 1.0, vscale);
    const auto stats = sample_modal_bands(bgr, {pill}, step2, [](int, int, int, int gray) {
        return gray <= 125;
    });
    if (stats.count <= 0) return false;
    return (static_cast<double>(stats.pass_count) / static_cast<double>(stats.count)) >= 0.40;
}

bool is_blank_or_flat_splash(const ImageView& fv, double* out_center_std = nullptr) {
    if (fv.empty() || fv.width() <= 0 || fv.height() <= 0) return true;
    const int step = std::max(4, std::min(fv.width(), fv.height()) / 90);
    const int ch = fv.channels();
    int total = 0;
    int white_cnt = 0;
    int black_cnt = 0;
    double sum = 0.0;
    double sq = 0.0;
    int center_cnt = 0;
    const int cx0 = fv.width() / 5;
    const int cx1 = fv.width() * 4 / 5;
    const int cy0 = fv.height() / 5;
    const int cy1 = fv.height() * 4 / 5;
    for (int y = 0; y < fv.height(); y += step) {
        const std::uint8_t* row = fv.row(y);
        for (int x = 0; x < fv.width(); x += step) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            double lum = 0.0;
            if (ch >= 3) {
                const int b = p[0], g = p[1], r = p[2];
                if (b >= 238 && g >= 238 && r >= 238) ++white_cnt;
                if (b <= 18 && g <= 18 && r <= 18) ++black_cnt;
                lum = 0.114 * b + 0.587 * g + 0.299 * r;
            } else {
                const int v = p[0];
                if (v >= 238) ++white_cnt;
                if (v <= 18) ++black_cnt;
                lum = static_cast<double>(v);
            }
            ++total;
            if (x >= cx0 && x < cx1 && y >= cy0 && y < cy1) {
                sum += lum;
                sq += lum * lum;
                ++center_cnt;
            }
        }
    }
    const double white_ratio = (total > 0) ? (static_cast<double>(white_cnt) / static_cast<double>(total)) : 0.0;
    const double black_ratio = (total > 0) ? (static_cast<double>(black_cnt) / static_cast<double>(total)) : 0.0;
    double cstd = 0.0;
    if (center_cnt > 0) {
        const double mean = sum / static_cast<double>(center_cnt);
        cstd = std::sqrt(std::max(0.0, sq / static_cast<double>(center_cnt) - mean * mean));
    }
    if (out_center_std != nullptr) *out_center_std = cstd;
    return white_ratio >= 0.72 || black_ratio >= 0.72;
}

struct HardBlockMatch {
    NetworkModalKind kind = NetworkModalKind::None;
    std::string risk_category;
    std::string matched_text;
};

// 三类安全硬阻断统一判定（无条件前置拦截，严禁被任何欢迎横幅、按钮词或「请重新登录」豁免）。
HardBlockMatch match_hard_block_keywords(std::string_view joined) {
    HardBlockMatch m{};
    if (joined.empty()) return m;
    const std::string summary = truncate_utf8(joined, 160);
    const std::string lower_joined = ascii_lower_copy(joined);
    if (contains_any_kw(lower_joined, kRemoteLoginRiskKeywords)) {
        m.kind = NetworkModalKind::BlockedManualLogin;
        m.risk_category = "remote_login";
        m.matched_text = summary;
        return m;
    }
    if (contains_any_kw(lower_joined, kAccountRestrictKeywords)) {
        m.kind = NetworkModalKind::BlockedManualLogin;
        m.risk_category = "account_restricted";
        m.matched_text = summary;
        return m;
    }
    if (contains_any_kw(lower_joined, kHardSecurityCaptchaKeywords)) {
        m.kind = NetworkModalKind::BlockedManualLogin;
        m.risk_category = "security_captcha";
        m.matched_text = summary;
        return m;
    }
    if (contains_any_kw(lower_joined, kSoftManualLoginKeywords)) {
        m.kind = NetworkModalKind::BlockedManualLogin;
        m.risk_category =
            (lower_joined.find("验证码") != std::string::npos) ? "security_captcha" : "manual_login";
        m.matched_text = summary;
        return m;
    }
    if (contains_any_kw(lower_joined, kPaymentKeywords)) {
        m.kind = NetworkModalKind::BlockedPayment;
        m.matched_text = summary;
        return m;
    }
    if (contains_any_kw(lower_joined, kPureExitModalKeywords)) {
        m.kind = NetworkModalKind::BlockedPureExit;
        m.matched_text = summary;
        return m;
    }
    return m;
}

std::optional<OcrHit> find_title_reentry_hit(TaskContext& ctx, const ImageView& fv) {
    if (!ctx.ocr || !ctx.mapper || fv.empty()) return std::nullopt;
    const Rect title_roi = ctx.mapper->roi("title_btn");
    const auto hits = detail::ocr_roi(ctx, fv, title_roi);
    for (const auto& h : hits) {
        if (contains_any_kw(h.text, kTitleStartKeywords)) return h;
    }
    for (const auto& h : hits) {
        if (contains_any_kw(h.text, kTitleEnterKeywords)) return h;
    }
    // 移动端按钮可能因状态栏/安全区上下偏移，未命中时再扩扫下半屏（排除空白过场）。
    if (!is_blank_or_flat_splash(fv)) {
        const Rect wide_roi = ctx.mapper->map_roi({Anchor::BottomCenter, -490.0, -340.0, 980.0, 320.0});
        const auto wide_hits = detail::ocr_roi(ctx, fv, wide_roi);
        for (const auto& h : wide_hits) {
            if (contains_any_kw(h.text, kTitleStartKeywords)) return h;
        }
        for (const auto& h : wide_hits) {
            if (contains_any_kw(h.text, kTitleEnterKeywords)) return h;
        }
    }
    return std::nullopt;
}

bool has_update_or_restart_prompt(TaskContext& ctx, const ImageView& fv) {
    if (!ctx.ocr || !ctx.mapper || fv.empty()) return false;
    const auto hits = detail::ocr_roi(ctx, fv, center_dialog_roi(*ctx.mapper));
    for (const auto& h : hits) {
        if (contains_any_kw(h.text, kUpdateOrRestartKeywords)) {
            return true;
        }
    }
    return false;
}

struct PostReconnectOverlayResult {
    bool dismissed = false;
    HardBlockMatch blocked{};
};

PostReconnectOverlayResult try_dismiss_post_reconnect_overlay(TaskContext& ctx, const ImageView& fv) {
    PostReconnectOverlayResult out{};
    if (!ctx.ocr || !ctx.mapper || !ctx.touch || !ctx.clock || fv.empty()) return out;

    // 前置全量硬阻断预检：在调用 dismiss_blocking_overlay_if_safe 或任何点击之前，
    // 先联合扫描 blocking_prompt / blocking_modal / popup_roi，命中三类硬阻断词立即零点击上报 Fatal。
    const Rect popup_roi = ctx.mapper->map_roi({Anchor::BottomCenter, -260.0, -200.0, 520.0, 170.0});
    const auto prompt_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("blocking_prompt"));
    const auto modal_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("blocking_modal"));
    const auto popup_hits = detail::ocr_roi(ctx, fv, popup_roi);

    std::string combined;
    auto append_hits = [&](const std::vector<OcrHit>& hs) {
        for (const auto& h : hs) {
            if (!h.text.empty()) combined += h.text;
        }
    };
    append_hits(prompt_hits);
    append_hits(modal_hits);
    append_hits(popup_hits);

    out.blocked = match_hard_block_keywords(combined);
    if (out.blocked.kind != NetworkModalKind::None) {
        return out;
    }

    if (detail::dismiss_blocking_overlay_if_safe(ctx, fv)) {
        out.dismissed = true;
        return out;
    }
    for (const auto& h : popup_hits) {
        if (contains_any_kw(h.text, kContinuePopupKeywords)) {
            const Point pt = reward_blank_point(*ctx.mapper);
            (void)ctx.touch->click(pt.x, pt.y);
            ctx.clock->sleep_s(0.45);
            if (ctx.frames) {
                const auto gd = guard_post_reward_click(ctx, /*max_taps=*/2, /*allow_back_fallback=*/true);
                if (gd.blocked_unsafe || gd.limit_exceeded) {
                    out.dismissed = false;
                    return out;
                }
            }
            out.dismissed = true;
            return out;
        }
    }
    return out;
}

bool parse_bool_field(const JsonValue& obj, std::string_view key, bool fallback) {
    const JsonValue* v = obj.find(key);
    if (!v) return fallback;
    if (v->is_bool()) return v->as_bool(fallback);
    if (v->is_number()) return v->as_double(fallback ? 1.0 : 0.0) != 0.0;
    if (v->is_string()) {
        std::string s = trim_copy(v->as_string());
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
            return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
        });
        if (s == "1" || s == "true" || s == "yes" || s == "y" || s == "on") return true;
        if (s == "0" || s == "false" || s == "no" || s == "n" || s == "off") return false;
    }
    return fallback;
}

int parse_int_field(const JsonValue& obj, std::string_view key, int fallback, int lo, int hi) {
    const JsonValue* v = obj.find(key);
    if (!v || v->is_bool()) return fallback;
    if (v->is_number()) {
        const double d = v->as_double(-1.0);
        if (!std::isfinite(d) || d <= 0.0) return fallback;
        return std::clamp(static_cast<int>(std::llround(d)), lo, hi);
    }
    return fallback;
}

double parse_double_field(const JsonValue& obj, std::string_view key, double fallback, double lo, double hi) {
    const JsonValue* v = obj.find(key);
    if (!v || v->is_bool()) return fallback;
    if (v->is_number()) {
        const double d = v->as_double(-1.0);
        if (!std::isfinite(d) || d <= 0.0) return fallback;
        return std::clamp(d, lo, hi);
    }
    return fallback;
}

} // namespace

NetworkReconnectConfig NetworkReconnectConfig::from_json(std::string_view json_text) {
    NetworkReconnectConfig cfg{};
    if (json_text.empty()) return cfg;
    const auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const JsonValue& obj = parsed.value;
    if (obj.find("network_reconnect_enabled") != nullptr) {
        cfg.enabled = parse_bool_field(obj, "network_reconnect_enabled", cfg.enabled);
    } else if (obj.find("enabled") != nullptr) {
        cfg.enabled = parse_bool_field(obj, "enabled", cfg.enabled);
    }
    if (obj.find("network_reconnect_max_retries") != nullptr) {
        cfg.max_retries = parse_int_field(obj, "network_reconnect_max_retries", cfg.max_retries, 1, 20);
    } else if (obj.find("max_retries") != nullptr) {
        cfg.max_retries = parse_int_field(obj, "max_retries", cfg.max_retries, 1, 20);
    }
    if (obj.find("network_reconnect_max_wait_seconds") != nullptr) {
        cfg.max_wait_seconds =
            parse_double_field(obj, "network_reconnect_max_wait_seconds", cfg.max_wait_seconds, 10.0, 600.0);
    } else if (obj.find("max_wait_seconds") != nullptr) {
        cfg.max_wait_seconds = parse_double_field(obj, "max_wait_seconds", cfg.max_wait_seconds, 10.0, 600.0);
    }
    if (obj.find("network_reconnect_window_seconds") != nullptr) {
        cfg.window_seconds =
            parse_double_field(obj, "network_reconnect_window_seconds", cfg.window_seconds, 30.0, 3600.0);
    } else if (obj.find("window_seconds") != nullptr) {
        cfg.window_seconds = parse_double_field(obj, "window_seconds", cfg.window_seconds, 30.0, 3600.0);
    }
    return cfg;
}

const char* network_recovery_outcome_to_string(NetworkRecoveryOutcome outcome) noexcept {
    switch (outcome) {
    case NetworkRecoveryOutcome::Ok: return "ok";
    case NetworkRecoveryOutcome::Recovered: return "recovered";
    case NetworkRecoveryOutcome::Fatal: return "fatal";
    case NetworkRecoveryOutcome::Stopped: return "stopped";
    case NetworkRecoveryOutcome::Handback: return "handback";
    }
    return "ok";
}

const char* network_fatal_reason_to_code(NetworkFatalReason reason) noexcept {
    switch (reason) {
    case NetworkFatalReason::None: return "";
    case NetworkFatalReason::Disabled: return "RECONNECT_DISABLED";
    case NetworkFatalReason::ManualLoginRequired: return "MANUAL_LOGIN_REQUIRED";
    case NetworkFatalReason::BlockedModal: return "BLOCKED_MODAL";
    case NetworkFatalReason::QuotaExceeded: return "QUOTA_EXCEEDED";
    case NetworkFatalReason::Timeout: return "RECONNECT_TIMEOUT";
    }
    return "";
}

Rect network_modal_roi(const CoordMapper& mapper) {
    const double vscale = clamp_vscale(mapper.vertical_scale());
    return map_centered_modal_rect(mapper, 340.0, 160.0, 940.0, 520.0, 1.0, vscale);
}

Rect center_dialog_roi(const CoordMapper& mapper) {
    if (mapper.has_roi("center_dialog")) {
        return mapper.roi("center_dialog");
    }
    return mapper.map_roi({Anchor::Center, -320.0, -180.0, 640.0, 380.0});
}

Rect network_modal_scan_roi(const CoordMapper& mapper) {
    const Rect a = network_modal_roi(mapper);
    const Rect b = center_dialog_roi(mapper);
    if (a.empty()) return b;
    if (b.empty()) return a;
    const int x1 = std::min(a.x, b.x);
    const int y1 = std::min(a.y, b.y);
    const int x2 = std::max(a.right(), b.right());
    const int y2 = std::max(a.bottom(), b.bottom());
    return Rect{x1, y1, std::max(0, x2 - x1), std::max(0, y2 - y1)}.clamped(
        mapper.frame_width(), mapper.frame_height());
}

bool detect_center_prompt_modal(const ImageView& frame_bgr,
                                const CoordMapper& mapper,
                                std::optional<double> vscale_override) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    if (frame_bgr.width() < 640 || frame_bgr.height() < 360) return false;

    if (vscale_override.has_value()) {
        const double ov = clamp_vscale(*vscale_override);
        return detect_center_prompt_modal_at_scale(frame_bgr, mapper, 1.0, ov) ||
               (std::abs(ov - 1.0) > 0.02 && detect_center_prompt_modal_at_scale(frame_bgr, mapper, ov, ov));
    }

    const double base_vscale = clamp_vscale(mapper.vertical_scale());
    if (detect_center_prompt_modal_at_scale(frame_bgr, mapper, 1.0, base_vscale)) {
        return true;
    }

    // 16:10 / 异形屏双向多尺度候选探测：覆盖 Unity MatchWidth (base_vscale, base_vscale) 与 MatchHeight (1.0, 1.0)。
    if (std::abs(base_vscale - 1.0) > 0.02) {
        if (detect_center_prompt_modal_at_scale(frame_bgr, mapper, base_vscale, base_vscale)) {
            return true;
        }
        return detect_center_prompt_modal_at_scale(frame_bgr, mapper, 1.0, 1.0);
    }

    // 16:9 / 宽屏回退探测 0.9 缩放比（覆盖部分等比缩放或异形安全区 UI）。
    return detect_center_prompt_modal_at_scale(frame_bgr, mapper, 1.0, 0.9) ||
           detect_center_prompt_modal_at_scale(frame_bgr, mapper, 0.9, 0.9);
}

bool detect_center_modal_visual_cue(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    if (frame_bgr.width() < 640 || frame_bgr.height() < 360) return false;

    if (detect_center_prompt_modal(frame_bgr, mapper)) {
        return true;
    }

    const double base_vscale = clamp_vscale(mapper.vertical_scale());
    if (detect_warm_card_modal_at_scale(frame_bgr, mapper, 1.0, base_vscale)) {
        return true;
    }
    if (std::abs(base_vscale - 1.0) > 0.02) {
        if (detect_warm_card_modal_at_scale(frame_bgr, mapper, base_vscale, base_vscale)) {
            return true;
        }
        return detect_warm_card_modal_at_scale(frame_bgr, mapper, 1.0, 1.0);
    }
    return false;
}

NetworkModalDecision classify_network_disconnect_hits(const std::vector<OcrHit>& hits,
                                                      const CoordMapper& mapper,
                                                      const ImageView* frame_bgr,
                                                      bool has_welcome_toast) {
    NetworkModalDecision decision{};
    struct ParsedHit {
        std::string text;
        std::optional<Point> center;
    };
    std::vector<ParsedHit> parsed;
    parsed.reserve(hits.size());
    std::string joined;
    for (const auto& h : hits) {
        std::string t = trim_copy(h.text);
        if (t.empty()) continue;
        joined += t;
        std::optional<Point> c;
        if (!h.box.empty()) {
            c = h.box.center();
        }
        parsed.push_back({std::move(t), c});
    }
    if (parsed.empty()) {
        return decision;
    }

    (void)has_welcome_toast;
    const std::string summary_text = truncate_utf8(joined, 160);

    // 1~3. 无条件前置硬阻断（人工登录/扫码/密码/验证码/异地顶号/账号风控、支付充值、纯退出弹窗），严禁任何豁免。
    if (const HardBlockMatch blocked = match_hard_block_keywords(joined);
        blocked.kind != NetworkModalKind::None) {
        decision.kind = blocked.kind;
        decision.risk_category = blocked.risk_category;
        decision.matched_text = blocked.matched_text;
        return decision;
    }

    const double vscale = clamp_vscale(mapper.vertical_scale());
    const double sc = std::max(0.25, mapper.scale());
    const Point center_pt = mapper.map_point({Anchor::Center, 0.0, 0.0});
    const int button_min_y = map_centered_modal_point(mapper, kModalCenterX720, 390.0, vscale).y;
    const int left_exit_max_x = center_pt.x - static_cast<int>(std::lround(20.0 * sc)); // 720p: 620
    const int safe_right_min_x = center_pt.x - static_cast<int>(std::lround(5.0 * sc)); // 720p: 635
    const int forbid_x_margin = std::max(24, static_cast<int>(std::lround(100.0 * sc)));

    // 收集按钮区全部禁点词坐标，杜绝候选按钮或兜底点与「退出游戏/取消/付费」发生水平重叠。
    std::vector<Point> forbidden_centers;
    std::optional<int> left_exit_cx;
    for (const auto& item : parsed) {
        if (!item.center.has_value() || item.center->y < button_min_y) continue;
        if (is_forbidden_button_text(item.text)) {
            forbidden_centers.push_back(*item.center);
            if (!left_exit_cx.has_value() && item.center->x < left_exit_max_x &&
                contains_any_kw(item.text, kLeftExitButtonKeywords)) {
                left_exit_cx = item.center->x;
            }
        }
    }

    auto safe_from_forbidden = [&](Point pt) -> bool {
        for (const Point& fc : forbidden_centers) {
            if (std::abs(pt.x - fc.x) < forbid_x_margin) return false;
        }
        if (left_exit_cx.has_value() && pt.x < safe_right_min_x) return false;
        return true;
    };

    const bool has_network_body = contains_any_kw(joined, kDisconnectTextKeywords);

    // 优先匹配显式重连按钮（「重新连接」「重连」）；通用按钮（「重新登录」「重试」）仅在正文已确认断线时启用。
    std::optional<Point> explicit_btn;
    std::optional<Point> generic_btn;
    for (const auto& item : parsed) {
        if (!item.center.has_value() || item.center->y < button_min_y) continue;
        if (is_forbidden_button_text(item.text)) continue;
        if (contains_any_kw(item.text, kExplicitReconnectButtonKeywords)) {
            if (safe_from_forbidden(*item.center)) {
                explicit_btn = *item.center;
                break;
            }
        } else if (!generic_btn.has_value() && contains_any_kw(item.text, kGenericReconnectButtonKeywords)) {
            if (safe_from_forbidden(*item.center)) {
                generic_btn = *item.center;
            }
        }
    }

    if (explicit_btn.has_value()) {
        decision.kind = NetworkModalKind::NetworkDisconnect;
        decision.click_xy = explicit_btn;
        decision.matched_text = summary_text;
        return decision;
    }

    if (!has_network_body) {
        return decision;
    }

    if (generic_btn.has_value()) {
        decision.kind = NetworkModalKind::NetworkDisconnect;
        decision.click_xy = generic_btn;
        decision.matched_text = summary_text;
        return decision;
    }

    // 二级匹配：正文已确认断线后，允许点击纯净的「确定/确认」按钮。
    for (const auto& item : parsed) {
        if (!item.center.has_value() || item.center->y < button_min_y) continue;
        if (is_forbidden_button_text(item.text)) continue;
        const std::string cjk = extract_cjk_only(item.text);
        if (std::any_of(kConfirmFallbackKeywords.begin(), kConfirmFallbackKeywords.end(),
                        [&](std::string_view kw) { return cjk == kw; }) &&
            safe_from_forbidden(*item.center)) {
            decision.kind = NetworkModalKind::NetworkDisconnect;
            decision.click_xy = *item.center;
            decision.matched_text = summary_text;
            return decision;
        }
    }

    // 严苛受限右侧兜底：仅当断线正文 + 左侧退出钮均确认、右侧无禁点词且右侧胶囊视觉深色时生效。
    const bool right_pill_has_forbidden =
        std::any_of(forbidden_centers.begin(), forbidden_centers.end(),
                    [left_exit_max_x](const Point& fc) { return fc.x >= left_exit_max_x; });
    if (left_exit_cx.has_value() && !right_pill_has_forbidden &&
        (frame_bgr == nullptr || frame_bgr->empty() || has_dark_right_pill(*frame_bgr, mapper, vscale))) {
        decision.kind = NetworkModalKind::NetworkDisconnect;
        decision.click_xy =
            map_centered_modal_point(mapper, kRightReconnectFallbackX720, kRightReconnectFallbackY720, vscale);
        decision.matched_text = summary_text;
        return decision;
    }

    return decision;
}

bool is_main_world_ready_for_reconnect(TaskContext& ctx, const ImageView& frame_bgr) {
    if (!ctx.mapper || frame_bgr.empty()) return false;
    // 居中模态弹窗仍盖在画面上时，底层模糊 HUD 绝不能误判为已回主世界。
    if (detect_center_prompt_modal(frame_bgr, *ctx.mapper)) {
        return false;
    }
    if (detail::is_phone_menu_open(ctx, frame_bgr)) {
        return false;
    }
    double center_std = 0.0;
    const bool blank_splash = is_blank_or_flat_splash(frame_bgr, &center_std);
    if (blank_splash) {
        return false;
    }
    const auto tr = detail::ocr_roi(ctx, frame_bgr, ctx.mapper->roi("top_right_hud"));
    if (detail::find_ocr_any(tr, {"活动中心", "星海唤舟", "星湾", "络米足迹", "背包", "街市导览"}).has_value()) {
        return true;
    }
    if (ctx.hud_probe != nullptr && center_std >= 18.0 && ctx.hud_probe->is_idle_hud(frame_bgr, *ctx.mapper)) {
        return true;
    }
    return false;
}

NetworkReconnectGuard::NetworkReconnectGuard(NetworkReconnectConfig cfg) : cfg_(cfg) {
    cfg_.max_retries = std::clamp(cfg_.max_retries, 1, 20);
    cfg_.max_wait_seconds = std::clamp(cfg_.max_wait_seconds, 10.0, 600.0);
    cfg_.window_seconds = std::clamp(cfg_.window_seconds, 30.0, 3600.0);
}

int NetworkReconnectGuard::retries_in_window(double now_s) const {
    const double cutoff = now_s - std::max(1.0, cfg_.window_seconds);
    int cnt = 0;
    for (double ts : retry_timestamps_) {
        if (ts >= cutoff) ++cnt;
    }
    return cnt;
}

void NetworkReconnectGuard::prune_window(double now_s) {
    const double cutoff = now_s - std::max(1.0, cfg_.window_seconds);
    std::erase_if(retry_timestamps_, [cutoff](double ts) { return ts < cutoff; });
}

NetworkRecoveryResult NetworkReconnectGuard::make_fatal(TaskContext& ctx,
                                                        VirtualJoystick* stick,
                                                        NetworkFatalReason reason,
                                                        std::string_view risk_category,
                                                        std::string message,
                                                        const ImageView& frame_bgr,
                                                        double start_t,
                                                        int retries) {
    if (stick != nullptr) {
        stick->release_all(TouchReleaseReason::UserStop);
    } else if (ctx.touch != nullptr) {
        ctx.touch->release_all();
    }

    NetworkRecoveryResult res{};
    res.outcome = NetworkRecoveryOutcome::Fatal;
    res.fatal_reason = reason;
    res.error_code = network_fatal_reason_to_code(reason);
    res.message = std::move(message);
    res.retries_in_window = retries;
    res.elapsed_s = ctx.clock ? std::max(0.0, ctx.clock->now_s() - start_t) : 0.0;
    if (!frame_bgr.empty()) {
        res.last_frame = Image::from_view(frame_bgr);
    }

    if (reason == NetworkFatalReason::ManualLoginRequired) {
        const std::string_view cat = risk_category.empty() ? std::string_view("manual_login") : risk_category;
        petit::coastal::emit_risk_circuit_breaker(ctx, cat, res.error_code + " " + res.message);
    } else {
        detail::emit_err(ctx, "[" + res.error_code + "] " + res.message);
    }
    return res;
}

NetworkRecoveryResult NetworkReconnectGuard::check_throttled(TaskContext& ctx,
                                                             const ImageView& frame_bgr,
                                                             VirtualJoystick* stick,
                                                             double min_interval_s,
                                                             bool require_visual_hint,
                                                             double unconditional_ocr_interval_s) {
    if (!ctx.clock || frame_bgr.empty()) {
        return {};
    }
    const double now = ctx.clock->now_s();
    const bool enable_unconditional =
        require_visual_hint && std::isfinite(unconditional_ocr_interval_s) && unconditional_ocr_interval_s > 0.0;
    bool force_ocr = false;
    if (enable_unconditional) {
        if (last_unconditional_ocr_s_ < -1e8) {
            // 首次调用初始化基线时钟，避免正常启动首帧即触发无条件 OCR；满周期后必做一次兜底核验。
            last_unconditional_ocr_s_ = now;
        } else if ((now - last_unconditional_ocr_s_) >= unconditional_ocr_interval_s) {
            force_ocr = true;
        }
    }
    if (!force_ocr && (now - last_visual_check_s_) < std::max(0.0, min_interval_s)) {
        return {};
    }
    last_visual_check_s_ = now;
    const bool effective_require_visual = require_visual_hint && !force_ocr;
    if (!effective_require_visual) {
        last_unconditional_ocr_s_ = now;
    }
    return check_and_recover(ctx, frame_bgr, stick, effective_require_visual, /*handback_on_update=*/false);
}

NetworkRecoveryResult NetworkReconnectGuard::check_and_recover(TaskContext& ctx,
                                                               const ImageView& frame_bgr,
                                                               VirtualJoystick* stick,
                                                               bool require_visual_hint,
                                                               bool handback_on_update,
                                                               std::optional<double> max_wait_override_s) {
    NetworkRecoveryResult res{};
    if (!ctx.mapper || !ctx.clock || !ctx.touch || !ctx.frames || frame_bgr.empty()) {
        return res;
    }
    const double start_t = ctx.clock->now_s();

    auto inspect_frame = [&](const ImageView& fv, bool use_visual_hint) -> NetworkModalDecision {
        if (use_visual_hint && !detect_center_modal_visual_cue(fv, *ctx.mapper)) {
            return {};
        }
        if (!ctx.ocr) {
            return {};
        }
        last_unconditional_ocr_s_ = ctx.clock->now_s();
        const auto hits = detail::ocr_roi(ctx, fv, network_modal_scan_roi(*ctx.mapper));
        return classify_network_disconnect_hits(hits, *ctx.mapper, &fv, false);
    };

    const NetworkModalDecision first = inspect_frame(frame_bgr, require_visual_hint);
    if (first.kind == NetworkModalKind::None) {
        return res;
    }

    if (first.kind == NetworkModalKind::BlockedManualLogin) {
        return make_fatal(ctx, stick, NetworkFatalReason::ManualLoginRequired, first.risk_category,
                          "检测到账号登录/安全验证/异地顶号弹窗，严禁自动点击，任务已立即熔断停止。",
                          frame_bgr, start_t, retries_in_window(ctx.clock->now_s()));
    }
    if (first.kind == NetworkModalKind::BlockedPayment) {
        return make_fatal(ctx, stick, NetworkFatalReason::BlockedModal, {},
                          "检测到支付/充值/消费相关弹窗，触发安全硬阻断（零点击），任务已停止。",
                          frame_bgr, start_t, retries_in_window(ctx.clock->now_s()));
    }
    if (first.kind == NetworkModalKind::BlockedPureExit) {
        return make_fatal(ctx, stick, NetworkFatalReason::BlockedModal, {},
                          "检测到纯退出游戏确认弹窗，触发安全硬阻断（零点击），任务已停止。",
                          frame_bgr, start_t, retries_in_window(ctx.clock->now_s()));
    }

    if (!first.click_xy.has_value()) {
        return res;
    }

    // 确认断线弹窗：先释放全部摇杆/触点，防止重连期间残留按压。
    if (stick != nullptr) {
        stick->release_all(TouchReleaseReason::Interact);
    } else {
        ctx.touch->release_all();
    }

    if (!cfg_.enabled) {
        return make_fatal(ctx, stick, NetworkFatalReason::Disabled, {},
                          "检测到网络波动/断线弹窗，但断线自动重连已关闭，任务已停止。",
                          frame_bgr, start_t, 0);
    }

    double now = ctx.clock->now_s();
    prune_window(now);
    if (static_cast<int>(retry_timestamps_.size()) >= cfg_.max_retries) {
        return make_fatal(ctx, stick, NetworkFatalReason::QuotaExceeded, {},
                          "10 分钟滑动窗口内断线重连次数已达上限（" + std::to_string(cfg_.max_retries) +
                              " 次），触发熔断并停止任务。",
                          frame_bgr, start_t, static_cast<int>(retry_timestamps_.size()) + 1);
    }

    double max_wait_s = cfg_.max_wait_seconds;
    if (max_wait_override_s.has_value() && std::isfinite(*max_wait_override_s) && *max_wait_override_s > 0.0) {
        max_wait_s = std::clamp(*max_wait_override_s, 1.0, max_wait_s);
    }

    retry_timestamps_.push_back(now);
    int attempt_no = static_cast<int>(retry_timestamps_.size());
    // 重连等待计入活跃时钟暂停，确保不计入 RouteMetrics 停滞与海岸无鱼获计时。
    auto route_pause = RouteMetrics::pause_active(ctx);
    const double deadline = now + max_wait_s;
    const double min_settle_s = std::min(1.2, max_wait_s * 0.20);
    const double ready_interval_s = std::min(0.5, max_wait_s * 0.08);

    detail::emit_warn(ctx, "检测到网络波动/断线弹窗，正在点击「重新连接」返回世界（滑窗第 " +
                               std::to_string(attempt_no) + "/" + std::to_string(cfg_.max_retries) +
                               " 次，最长等待 " + std::to_string(static_cast<int>(std::lround(max_wait_s))) +
                               " 秒）……");
    double last_modal_click_at = now;
    (void)ctx.touch->click(first.click_xy->x, first.click_xy->y);
    ctx.clock->sleep_s(std::min(0.65, std::max(0.0, deadline - ctx.clock->now_s())));

    double last_title_click_at = -1e9;
    double last_popup_click_at = -1e9;
    int ready_streak = 0;
    double last_ready_at = -1e9;
    double prev_loop_now = ctx.clock->now_s();
    int stalled_clock_iters = 0;
    Image curr = Image::from_view(frame_bgr);

    auto make_timeout = [&](const ImageView& latest) -> NetworkRecoveryResult {
        return make_fatal(ctx, stick, NetworkFatalReason::Timeout, {},
                          "网络断线重连等待超过 " + std::to_string(static_cast<int>(std::lround(max_wait_s))) +
                              " 秒仍未回到游戏主界面，已放弃并停止任务。",
                          latest, start_t, static_cast<int>(retry_timestamps_.size()));
    };

    while (!ctx.should_stop()) {
        now = ctx.clock->now_s();
        if (now >= deadline) {
            return make_timeout(curr.view());
        }
        if (now <= prev_loop_now) {
            if (++stalled_clock_iters > 500) {
                return make_timeout(curr.view());
            }
        } else {
            prev_loop_now = now;
            stalled_clock_iters = 0;
        }

        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            res.outcome = NetworkRecoveryOutcome::Stopped;
            res.message = "断线重连期间截屏失败: " + cap.error;
            res.retries_in_window = static_cast<int>(retry_timestamps_.size());
            res.elapsed_s = std::max(0.0, ctx.clock->now_s() - start_t);
            return res;
        }
        curr = std::move(cap.value);
        const ImageView fv = curr.view();
        now = ctx.clock->now_s();
        if (now >= deadline) {
            return make_timeout(fv);
        }

        // 1. 复查断线弹窗与三类硬阻断词（含居中全弹窗扫描，防止重连后跳出登录/验证码/支付/顶号弹窗）。
        const NetworkModalDecision again = inspect_frame(fv, /*use_visual_hint=*/false);
        now = ctx.clock->now_s();
        if (now >= deadline) {
            return make_timeout(fv);
        }
        if (again.kind == NetworkModalKind::BlockedManualLogin) {
            return make_fatal(ctx, stick, NetworkFatalReason::ManualLoginRequired, again.risk_category,
                              "断线重连期间出现账号登录/验证/异地顶号弹窗，无法自动重连，任务已熔断停止。",
                              fv, start_t, static_cast<int>(retry_timestamps_.size()));
        }
        if (again.kind == NetworkModalKind::BlockedPayment) {
            return make_fatal(ctx, stick, NetworkFatalReason::BlockedModal, {},
                              "断线重连期间出现支付/充值弹窗，触发安全硬阻断，任务已停止。",
                              fv, start_t, static_cast<int>(retry_timestamps_.size()));
        }
        if (again.kind == NetworkModalKind::BlockedPureExit) {
            return make_fatal(ctx, stick, NetworkFatalReason::BlockedModal, {},
                              "断线重连期间出现纯退出游戏确认弹窗，触发安全硬阻断，任务已停止。",
                              fv, start_t, static_cast<int>(retry_timestamps_.size()));
        }
        if (again.kind == NetworkModalKind::NetworkDisconnect && again.click_xy.has_value()) {
            ready_streak = 0;
            if ((now - last_modal_click_at) >= 2.2) {
                prune_window(now);
                if (static_cast<int>(retry_timestamps_.size()) >= cfg_.max_retries) {
                    return make_fatal(ctx, stick, NetworkFatalReason::QuotaExceeded, {},
                                      "10 分钟滑动窗口内连续断线重连超过 " + std::to_string(cfg_.max_retries) +
                                          " 次，触发熔断并停止任务。",
                                      fv, start_t, static_cast<int>(retry_timestamps_.size()) + 1);
                }
                retry_timestamps_.push_back(now);
                attempt_no = static_cast<int>(retry_timestamps_.size());
                detail::emit_warn(ctx, "重连期间再次出现断线弹窗，继续点击「重新连接」（滑窗第 " +
                                           std::to_string(attempt_no) + "/" + std::to_string(cfg_.max_retries) +
                                           " 次）……");
                last_modal_click_at = now;
                (void)ctx.touch->click(again.click_xy->x, again.click_xy->y);
                ctx.clock->sleep_s(std::min(0.65, std::max(0.0, deadline - ctx.clock->now_s())));
                continue;
            }
            ctx.clock->sleep_s(std::min(0.40, std::max(0.05, deadline - now)));
            continue;
        }

        // 2. 在更宽的 center_dialog_roi 补查人工登录/安全验证/异地顶号词，防大号登录框超出 modal 裁切区。
        if (ctx.ocr) {
            const auto dlg_hits = detail::ocr_roi(ctx, fv, center_dialog_roi(*ctx.mapper));
            const auto dlg_dec = classify_network_disconnect_hits(dlg_hits, *ctx.mapper, &fv, false);
            if (dlg_dec.kind == NetworkModalKind::BlockedManualLogin) {
                return make_fatal(ctx, stick, NetworkFatalReason::ManualLoginRequired, dlg_dec.risk_category,
                                  "断线重连期间检测到账号登录/验证/异地顶号弹窗，任务已熔断停止。",
                                  fv, start_t, static_cast<int>(retry_timestamps_.size()));
            }
            if (dlg_dec.kind == NetworkModalKind::BlockedPayment ||
                dlg_dec.kind == NetworkModalKind::BlockedPureExit) {
                return make_fatal(ctx, stick, NetworkFatalReason::BlockedModal, {},
                                  "断线重连期间检测到支付或纯退出弹窗，触发安全硬阻断，任务已停止。",
                                  fv, start_t, static_cast<int>(retry_timestamps_.size()));
            }
        }

        // 3. 热更新 / 重启弹窗交回启动流程（仅 handback_on_update=true 时）。
        if (handback_on_update && has_update_or_restart_prompt(ctx, fv)) {
            res.outcome = NetworkRecoveryOutcome::Handback;
            res.message = "重连期间检测到热更新/重启提示，移交启动流程处理";
            res.retries_in_window = static_cast<int>(retry_timestamps_.size());
            res.elapsed_s = std::max(0.0, ctx.clock->now_s() - start_t);
            res.last_frame = std::move(curr);
            return res;
        }

        // 4. 退回标题页自动点击「开始游戏 / 进入游戏」重进。
        const auto title_hit = find_title_reentry_hit(ctx, fv);
        now = ctx.clock->now_s();
        if (now >= deadline) {
            return make_timeout(fv);
        }
        if (title_hit.has_value()) {
            ready_streak = 0;
            if ((now - last_title_click_at) >= 2.0) {
                const Point fallback = ctx.mapper->has_point("title_start_button")
                                           ? ctx.mapper->point("title_start_button")
                                           : ctx.mapper->map_point({Anchor::BottomCenter, 0.0, -130.0});
                const Point pt = !title_hit->box.empty() ? title_hit->box.center() : fallback;
                detail::emit_info(ctx, "断线重连已退回标题界面，正在点击「" +
                                           (title_hit->text.empty() ? std::string("进入游戏") : title_hit->text) +
                                           "」重新进入世界……");
                last_title_click_at = now;
                (void)ctx.touch->click(pt.x, pt.y);
                ctx.clock->sleep_s(std::min(1.2, std::max(0.0, deadline - ctx.clock->now_s())));
                continue;
            }
            ctx.clock->sleep_s(std::min(0.50, std::max(0.05, deadline - now)));
            continue;
        }

        // 5. 校验是否已恢复至可玩的 3D 主世界（稳定等待后需连续 2 帧确认）。
        if ((now - last_modal_click_at) >= min_settle_s && is_main_world_ready_for_reconnect(ctx, fv)) {
            now = ctx.clock->now_s();
            if (now >= deadline) {
                return make_timeout(fv);
            }
            if (ready_streak == 0 || (now - last_ready_at) >= ready_interval_s) {
                ++ready_streak;
                last_ready_at = now;
            }
            if (ready_streak >= 2) {
                detail::emit_ok(ctx, "网络断线已重连并连续确认返回主世界，继续执行任务");
                res.outcome = NetworkRecoveryOutcome::Recovered;
                res.retries_in_window = static_cast<int>(retry_timestamps_.size());
                res.elapsed_s = std::max(0.0, now - start_t);
                res.message = "网络断线自动重连成功";
                res.last_frame = std::move(curr);
                return res;
            }
            ctx.clock->sleep_s(std::min(0.45, std::max(0.05, std::min(ready_interval_s, deadline - now))));
            continue;
        }

        ready_streak = 0;

        // 6. 清理重连入服后可能遮挡主 HUD 的安全奖励/月卡/继续弹窗（前置扫描三类硬阻断词，命中立即 Fatal 止损）。
        now = ctx.clock->now_s();
        if (now >= deadline) {
            return make_timeout(fv);
        }
        if ((now - last_popup_click_at) >= 1.0) {
            const auto ov = try_dismiss_post_reconnect_overlay(ctx, fv);
            if (ov.blocked.kind == NetworkModalKind::BlockedManualLogin) {
                return make_fatal(ctx, stick, NetworkFatalReason::ManualLoginRequired, ov.blocked.risk_category,
                                  "断线重连遮罩检查命中账号登录/安全验证/异地顶号词，零点击立即熔断停止。",
                                  fv, start_t, static_cast<int>(retry_timestamps_.size()));
            }
            if (ov.blocked.kind == NetworkModalKind::BlockedPayment ||
                ov.blocked.kind == NetworkModalKind::BlockedPureExit) {
                return make_fatal(ctx, stick, NetworkFatalReason::BlockedModal, {},
                                  "断线重连遮罩检查命中支付/充值或纯退出弹窗词，零点击立即阻断停止。",
                                  fv, start_t, static_cast<int>(retry_timestamps_.size()));
            }
            if (ov.dismissed) {
                last_popup_click_at = ctx.clock->now_s();
                if (last_popup_click_at >= deadline) {
                    return make_timeout(fv);
                }
                ctx.clock->sleep_s(std::min(0.75, std::max(0.0, deadline - last_popup_click_at)));
                continue;
            }
        }

        now = ctx.clock->now_s();
        if (now >= deadline) {
            return make_timeout(fv);
        }
        ctx.clock->sleep_s(std::min(0.50, std::max(0.05, deadline - now)));
    }

    res.outcome = NetworkRecoveryOutcome::Stopped;
    res.message = "断线重连被用户手动停止";
    res.retries_in_window = static_cast<int>(retry_timestamps_.size());
    res.elapsed_s = std::max(0.0, ctx.clock->now_s() - start_t);
    res.last_frame = std::move(curr);
    return res;
}

} // namespace petit
