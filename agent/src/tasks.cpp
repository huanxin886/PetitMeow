#include "petit/tasks.hpp"
#include "task_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <sstream>

#include "petit/json_lite.hpp"
#include "petit/png_loader.hpp"
#include "petit/zh_text.hpp"

namespace petit {

namespace {
// UTF-8 逐码点解码工具（避免 std::regex 对中文多字节字符集行为不一致）。
std::vector<std::uint32_t> utf8_to_codepoints(std::string_view s) {
    std::vector<std::uint32_t> cps;
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80u) {
            cps.push_back(c);
            ++i;
        } else if ((c & 0xE0u) == 0xC0u && i + 1 < s.size()) {
            const std::uint32_t cp = ((c & 0x1Fu) << 6) |
                                     (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
            cps.push_back(cp);
            i += 2;
        } else if ((c & 0xF0u) == 0xE0u && i + 2 < s.size()) {
            const std::uint32_t cp = ((c & 0x0Fu) << 12) |
                                     ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                                     (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
            cps.push_back(cp);
            i += 3;
        } else if ((c & 0xF8u) == 0xF0u && i + 3 < s.size()) {
            const std::uint32_t cp = ((c & 0x07u) << 18) |
                                     ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                                     ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) |
                                     (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
            cps.push_back(cp);
            i += 4;
        } else {
            ++i;
        }
    }
    return cps;
}

std::string codepoints_to_utf8(const std::vector<std::uint32_t>& cps) {
    std::string out;
    for (std::uint32_t cp : cps) {
        if (cp <= 0x7Fu) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFu) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0xFFFFu) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0x10FFFFu) {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }
    return out;
}

bool is_cjk(std::uint32_t cp) {
    return cp >= 0x4E00u && cp <= 0x9FFFu;
}

bool is_allowed_name_cp(std::uint32_t cp) {
    if (is_cjk(cp)) return true;
    if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) return true;
    return cp == 0x00B7u /* · */ || cp == 0x2022u /* • */ || cp == '-';
}

bool is_space_cp(std::uint32_t cp) {
    return cp == ' ' || cp == '\t' || cp == '\r' || cp == '\n' || cp == 0x3000u;
}

bool is_ascii_digit(std::uint32_t cp) {
    return cp >= '0' && cp <= '9';
}

bool starts_with_str(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

std::string trim_ascii_ws(std::string_view s) {
    std::size_t a = 0;
    std::size_t b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return std::string(s.substr(a, b - a));
}

bool has_progress_ratio_pattern(std::string_view raw) {
    // 屏蔽左栏备忘录/任务追踪进度模式（如 "(0/1)"、"0/3"、"（2/5）"），防止被 wide_roi 误读为鱼名。
    for (std::size_t i = 0; i < raw.size(); ++i) {
        std::size_t sep_len = 0;
        if (raw[i] == '/') {
            sep_len = 1u;
        } else if (i + 2 < raw.size() &&
                   static_cast<unsigned char>(raw[i]) == 0xEF &&
                   static_cast<unsigned char>(raw[i + 1]) == 0xBC &&
                   static_cast<unsigned char>(raw[i + 2]) == 0x8F) {
            sep_len = 3u; // 全角 '／'
        }
        if (sep_len == 0) continue;
        std::size_t l = i;
        while (l > 0 && (raw[l - 1] == ' ' || raw[l - 1] == '\t')) --l;
        std::size_t r = i + sep_len;
        while (r < raw.size() && (raw[r] == ' ' || raw[r] == '\t')) ++r;
        const bool left_digit = (l > 0 && raw[l - 1] >= '0' && raw[l - 1] <= '9');
        const bool right_digit = (r < raw.size() && raw[r] >= '0' && raw[r] <= '9');
        if (left_digit && right_digit) {
            return true;
        }
    }
    return false;
}

bool has_harvest_ignore_substring(const std::string& candidate) {
    static const std::vector<std::string_view> kIgnore = {
        "点击", "继续", "屏幕", "空白", "背包", "力气", "工具", "食物",
        "烹饪", "摇树", "新纪录", "新记录", "尺寸", "厘米", "图鉴", "足迹",
        "经验", "首次", "第一次",
        // 屏蔽左栏备忘录/任务追踪噪声与断线提示文案（Issue #16）
        "与友邻", "今日收获", "拍摄照片", "每日当季", "赶海生物", "闲聊",
        "暂无追踪", "查看备忘", "备忘录", "任务追踪",
        "鱼线断", "线断了", "断线", "鱼跑了", "鱼儿跑了", "跑掉了", "逃走了",
        "溜走了", "脱钩", "挣脱", "钓鱼失败", "没钓到", "太可惜",
    };
    for (std::string_view bad : kIgnore) {
        if (candidate.find(bad) != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::string filter_name_chars(std::string_view raw, std::size_t& out_cp_len, bool& out_has_cjk) {
    const auto cps = utf8_to_codepoints(raw);
    std::vector<std::uint32_t> kept;
    out_has_cjk = false;
    for (std::uint32_t cp : cps) {
        if (is_allowed_name_cp(cp)) {
            kept.push_back(cp);
            if (is_cjk(cp)) {
                out_has_cjk = true;
            }
        }
    }
    out_cp_len = kept.size();
    return codepoints_to_utf8(kept);
}

// 剥离 `^(?:恭喜)?(?:获得了?|钓到了?|钓上了?|捕获了?|[+＋]\s*\d+)\s*`。
std::string strip_leading_catch_prefix(std::string_view raw, bool& out_had_prefix) {
    out_had_prefix = false;
    std::string_view cur = raw;
    while (!cur.empty() && (cur.front() == ' ' || cur.front() == '\t')) cur.remove_prefix(1);
    std::string_view after_congrats = cur;
    if (starts_with_str(after_congrats, "恭喜")) {
        after_congrats.remove_prefix(std::string_view("恭喜").size());
    }
    static constexpr std::string_view kVerbs[] = {
        "获得了", "获得", "钓到了", "钓到", "钓上了", "钓上", "捕获了", "捕获",
    };
    for (std::string_view v : kVerbs) {
        if (starts_with_str(after_congrats, v)) {
            out_had_prefix = true;
            after_congrats.remove_prefix(v.size());
            while (!after_congrats.empty() && (after_congrats.front() == ' ' || after_congrats.front() == '\t')) {
                after_congrats.remove_prefix(1);
            }
            return std::string(after_congrats);
        }
    }
    // 检查 `[+＋]\s*\d+`
    std::string_view plus = after_congrats;
    bool has_plus = false;
    if (starts_with_str(plus, "+")) {
        plus.remove_prefix(1);
        has_plus = true;
    } else if (starts_with_str(plus, "＋")) {
        plus.remove_prefix(std::string_view("＋").size());
        has_plus = true;
    }
    if (has_plus) {
        while (!plus.empty() && (plus.front() == ' ' || plus.front() == '\t')) plus.remove_prefix(1);
        std::size_t digits = 0;
        while (digits < plus.size() && plus[digits] >= '0' && plus[digits] <= '9') ++digits;
        if (digits > 0) {
            out_had_prefix = true;
            plus.remove_prefix(digits);
            while (!plus.empty() && (plus.front() == ' ' || plus.front() == '\t')) plus.remove_prefix(1);
            return std::string(plus);
        }
    }
    return std::string(cur);
}

// 剥离尾部数量 `(?:\s*(?:[xX×*＋+]\s*\d+|\d+\s*[条尾个只份]))+$`。
std::string strip_trailing_qty(std::string_view s) {
    auto cps = utf8_to_codepoints(s);
    while (!cps.empty()) {
        while (!cps.empty() && is_space_cp(cps.back())) cps.pop_back();
        if (cps.empty()) break;

        // 分支 1：`\d+\s*[条尾个只份]`
        const std::uint32_t last = cps.back();
        if (last == 0x6761u /* 条 */ || last == 0x5C3Eu /* 尾 */ ||
            last == 0x4E2Au /* 个 */ || last == 0x53EAu /* 只 */ || last == 0x4EFDu /* 份 */) {
            std::size_t idx = cps.size() - 1;
            while (idx > 0 && is_space_cp(cps[idx - 1])) --idx;
            const std::size_t dig_end = idx;
            while (idx > 0 && is_ascii_digit(cps[idx - 1])) --idx;
            if (idx < dig_end) {
                cps.resize(idx);
                continue;
            }
        }

        // 分支 2：`[xX×*＋+]\s*\d+`
        if (is_ascii_digit(last)) {
            std::size_t idx = cps.size();
            while (idx > 0 && is_ascii_digit(cps[idx - 1])) --idx;
            while (idx > 0 && is_space_cp(cps[idx - 1])) --idx;
            if (idx > 0) {
                const std::uint32_t op = cps[idx - 1];
                if (op == 'x' || op == 'X' || op == 0x00D7u /* × */ ||
                    op == '*' || op == '+' || op == 0xFF0Bu /* ＋ */) {
                    cps.resize(idx - 1);
                    continue;
                }
            }
        }
        break;
    }
    while (!cps.empty() && is_space_cp(cps.back())) cps.pop_back();
    return codepoints_to_utf8(cps);
}

} // namespace

Result<bool> TemplateHudProbe::load_from_resolver(const ResourceResolver& resolver) {
    // 移动端严禁加载 PC tool_tab.png，使用无键帽白色钓竿轮廓 rod_action_icon.png。
    const auto path = resolver.resolve_image("fishing/rod_action_icon.png");
    if (!path.has_value()) {
        return Result<bool>::success(false);
    }
    auto img = load_png_file(*path);
    if (!img.ok()) {
        return Result<bool>::failure("加载 rod_action_icon.png 失败: " + img.error);
    }
    set_rod_action_template(img.value);
    rod_tpl_scale_ = resolver.resolve_image_scale_factor("fishing/rod_action_icon.png");
    return Result<bool>::success(true);
}

void TemplateHudProbe::set_rod_action_template(const Image& img) {
    rod_gray_ = to_gray8(img.view());
    rod_tpl_scale_ = 1.0;
}

double TemplateHudProbe::rod_match_score(const ImageView& frame, const CoordMapper& mapper) const {
    if (rod_gray_.empty() || frame.empty()) {
        return 0.0;
    }
    const Rect roi = mapper.roi("rod_action").clamped(frame.width(), frame.height());
    if (roi.empty()) {
        return 0.0;
    }
    const double s = std::max(0.25, mapper.scale() * rod_tpl_scale_);
    Image tpl = rod_gray_;
    if (std::abs(s - 1.0) >= 1e-3) {
        const int tw = std::max(6, static_cast<int>(std::lround(rod_gray_.width() * s)));
        const int th = std::max(6, static_cast<int>(std::lround(rod_gray_.height() * s)));
        tpl = resize(rod_gray_.view(), tw, th, s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
    }
    const Image crop = to_gray8(frame.subview(roi));
    if (crop.width() < tpl.width() || crop.height() < tpl.height()) {
        return 0.0;
    }
    // 过场纯白/纯黑或极低对比度渐变块绝不视为钓竿 HUD 图标。
    double sum = 0.0;
    double sq = 0.0;
    const int n_px = crop.width() * crop.height();
    for (int y = 0; y < crop.height(); ++y) {
        const std::uint8_t* row = crop.row(y);
        for (int x = 0; x < crop.width(); ++x) {
            const double v = static_cast<double>(row[x]);
            sum += v;
            sq += v * v;
        }
    }
    const double mean = sum / static_cast<double>(std::max(1, n_px));
    const double var = std::max(0.0, sq / static_cast<double>(std::max(1, n_px)) - mean * mean);
    if (var < 144.0) { // std < 12.0
        return 0.0;
    }
    // r112: 720p+ 下 rod_action ROI (114x112) 与 64x64 模板全分辨率 5 尺度暴力匹配在未命中时耗 ~230ms，
    // 先在 0.5x 降采样上做粗匹配（计算量降 16x -> ~8ms），落入边界带 [0.48, 0.66) 时回退全分辨率精校；
    // 若紧致 ROI 未命中，再做一次扩大 ROI（±32px）+ 宽尺度（0.82x..1.30x）兜底以适配异形屏/安全区偏移。
    static constexpr double kMults[6] = {1.15, 1.22, 1.08, 0.90, 0.82, 1.30};
    auto match_crop_fast = [&](const Image& c) -> double {
        if (c.width() >= 80 && c.height() >= 80 && tpl.width() >= 36 && tpl.height() >= 36) {
            const Image crop_h = resize(c.view(), c.width() / 2, c.height() / 2, InterpMode::Area);
            auto match_half = [&](double mult) -> double {
                const double eff = s * mult * 0.5;
                const int tw = std::max(6, static_cast<int>(std::lround(rod_gray_.width() * eff)));
                const int th = std::max(6, static_cast<int>(std::lround(rod_gray_.height() * eff)));
                if (crop_h.width() < tw || crop_h.height() < th) return 0.0;
                const Image ft = resize(rod_gray_.view(), tw, th, InterpMode::Area);
                const MatchResult mr = match_template_best(crop_h.view(), ft.view(), MatchMethod::CCoeffNormed);
                return mr.valid ? std::max(0.0, mr.score) : 0.0;
            };
            double best_h = match_half(1.0);
            double best_mult = 1.0;
            if (best_h >= kRodCcThreshold + 0.04) {
                return best_h;
            }
            for (double mult : kMults) {
                const double sc = match_half(mult);
                if (sc > best_h) {
                    best_h = sc;
                    best_mult = mult;
                }
                if (best_h >= kRodCcThreshold + 0.04) {
                    return best_h;
                }
            }
            if (best_h < kRodCcThreshold - 0.14) {
                return best_h;
            }
            // 边界带 [0.48, 0.66) 用最佳尺度做一次全分辨率精校确保阈值精确。
            const double eff = s * best_mult;
            const int tw = std::max(6, static_cast<int>(std::lround(rod_gray_.width() * eff)));
            const int th = std::max(6, static_cast<int>(std::lround(rod_gray_.height() * eff)));
            if (c.width() >= tw && c.height() >= th) {
                const Image ft = resize(rod_gray_.view(), tw, th, eff < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
                const MatchResult mr = match_template_best(c.view(), ft.view(), MatchMethod::CCoeffNormed);
                if (mr.valid) {
                    return std::max(0.0, mr.score);
                }
            }
            return best_h;
        }
        const MatchResult res = match_template_best(c.view(), tpl.view(), MatchMethod::CCoeffNormed);
        double best = res.valid ? std::max(0.0, res.score) : 0.0;
        if (best >= kRodCcThreshold) {
            return best;
        }
        for (double mult : kMults) {
            const double eff = s * mult;
            const int tw = std::max(6, static_cast<int>(std::lround(rod_gray_.width() * eff)));
            const int th = std::max(6, static_cast<int>(std::lround(rod_gray_.height() * eff)));
            if (c.width() < tw || c.height() < th) continue;
            const Image ft = resize(rod_gray_.view(), tw, th, eff < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
            const MatchResult mr = match_template_best(c.view(), ft.view(), MatchMethod::CCoeffNormed);
            if (mr.valid && mr.score > best) {
                best = mr.score;
                if (best >= kRodCcThreshold) {
                    return best;
                }
            }
        }
        return best;
    };

    double best = match_crop_fast(crop);
    if (best >= kRodCcThreshold) {
        return best;
    }
    const int pad = std::max(12, static_cast<int>(std::lround(32.0 * mapper.scale())));
    const Rect wide_roi = Rect{roi.x - pad, roi.y - pad, roi.w + 2 * pad, roi.h + 2 * pad}
                              .clamped(frame.width(), frame.height());
    if (wide_roi.w > roi.w || wide_roi.h > roi.h) {
        const Image wide_crop = to_gray8(frame.subview(wide_roi));
        if (wide_crop.width() >= tpl.width() && wide_crop.height() >= tpl.height()) {
            best = std::max(best, match_crop_fast(wide_crop));
        }
    }
    return best;
}

namespace {

int hud_luma_at(const ImageView& frame, int x, int y) {
    const int cx = std::clamp(x, 0, frame.width() - 1);
    const int cy = std::clamp(y, 0, frame.height() - 1);
    const auto* p = frame.ptr(cx, cy);
    return (p[0] * 114 + p[1] * 587 + p[2] * 299) / 1000;
}

int hud_sat_at(const ImageView& frame, int x, int y) {
    const int cx = std::clamp(x, 0, frame.width() - 1);
    const int cy = std::clamp(y, 0, frame.height() - 1);
    const auto* p = frame.ptr(cx, cy);
    return std::max({p[0], p[1], p[2]}) - std::min({p[0], p[1], p[2]});
}

// 校验右侧 tool_wheel 是否呈现空闲态实心米白圆钮（内亮低饱和、外圈明显更暗），抛竿/收线/弹窗/白屏下均不成立。
bool has_tool_wheel_cream_badge(const ImageView& frame, const CoordMapper& mapper) {
    const double scale = mapper.scale();
    const Point base = mapper.point("tool_wheel");
    const double r_in = 18.0 * scale;
    const double r_out = 54.0 * scale;
    constexpr int kRays = 16;
    const int dy_step = static_cast<int>(std::lround(16.0 * scale));
    for (int dy : {0, dy_step, -dy_step}) {
        const Point wheel{base.x, base.y + dy};
        if (wheel.x < static_cast<int>(r_out) || wheel.x >= frame.width() - static_cast<int>(r_out) ||
            wheel.y < static_cast<int>(r_out) || wheel.y >= frame.height() - static_cast<int>(r_out)) {
            continue;
        }
        std::array<int, kRays> win_vals{};
        std::array<int, kRays> wout_vals{};
        std::array<int, kRays> wsat_vals{};
        for (int i = 0; i < kRays; ++i) {
            const double ang = 2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(kRays);
            const double cx = std::cos(ang);
            const double cy = std::sin(ang);
            const int ix = wheel.x + static_cast<int>(std::lround(cx * r_in));
            const int iy = wheel.y + static_cast<int>(std::lround(cy * r_in));
            const int ox = wheel.x + static_cast<int>(std::lround(cx * r_out));
            const int oy = wheel.y + static_cast<int>(std::lround(cy * r_out));
            win_vals[static_cast<std::size_t>(i)] = hud_luma_at(frame, ix, iy);
            wsat_vals[static_cast<std::size_t>(i)] = hud_sat_at(frame, ix, iy);
            wout_vals[static_cast<std::size_t>(i)] = hud_luma_at(frame, ox, oy);
        }
        std::ranges::sort(win_vals);
        std::ranges::sort(wout_vals);
        std::ranges::sort(wsat_vals);
        const int win_med = win_vals[kRays / 2];
        const int wout_med = wout_vals[kRays / 2];
        const int wsat_med = wsat_vals[kRays / 2];
        if (win_med >= 175 && win_med >= wout_med + 25 && wsat_med <= 55) {
            // 防止庭院米白波点地砖误判为空闲态 tool_wheel 圆钮：
            // 真实 tool_wheel 内部必有深色工具图标笔画（r<=18 内至少 10% 像素比底色暗 >=40 且 luma<=175），
            // 且外缘米白圆环（r=30）亮度 >= 190；波点地砖内部平滑无图标（dark_frac≈0）。
            const double r_rim = 30.0 * scale;
            std::array<int, kRays> rim_vals{};
            for (int i = 0; i < kRays; ++i) {
                const double ang = 2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(kRays);
                const int rx = wheel.x + static_cast<int>(std::lround(std::cos(ang) * r_rim));
                const int ry = wheel.y + static_cast<int>(std::lround(std::sin(ang) * r_rim));
                rim_vals[static_cast<std::size_t>(i)] = hud_luma_at(frame, rx, ry);
            }
            std::ranges::sort(rim_vals);
            if (rim_vals[kRays / 2] < 190) {
                continue;
            }
            const int core_rad = std::max(6, static_cast<int>(std::lround(18.0 * scale)));
            const int core_step = std::max(1, static_cast<int>(std::lround(2.0 * scale)));
            int core_total = 0;
            int core_dark = 0;
            for (int py = -core_rad; py <= core_rad; py += core_step) {
                for (int px = -core_rad; px <= core_rad; px += core_step) {
                    if (px * px + py * py > core_rad * core_rad) continue;
                    const int lv = hud_luma_at(frame, wheel.x + px, wheel.y + py);
                    ++core_total;
                    if (lv <= win_med - 40 && lv <= 175) {
                        ++core_dark;
                    }
                }
            }
            if (core_total > 0 && core_dark * 10 >= core_total) {
                return true;
            }
        }
    }
    return false;
}

// 移动端抛竿主按钮（cast_button）几何兜底：识别「斜向 / 分节弯竿 + 顶部宽幅细鱼线 + 右下角空缺」轮廓，
// 免疫钓竿皮肤/配色差异、暗绿水面/树荫背景及轻微偏移，同时严格排斥斧头（\ 方向+2连通域）与空手/弹窗。
bool has_mobile_rod_cast_glyph(const ImageView& frame, const CoordMapper& mapper) {
    const double scale = mapper.scale();
    const Point center = mapper.point("cast_button");
    const int radius = std::max(24, static_cast<int>(std::lround(58.0 * scale)));
    const Rect roi = Rect{center.x - radius, center.y - radius, 2 * radius + 1, 2 * radius + 1}
                         .clamped(frame.width(), frame.height());
    if (roi.w < 32 || roi.h < 32) return false;

    constexpr int n = 64;
    const Image small = resize(frame.subview(roi), n, n, InterpMode::Area);
    if (small.empty()) return false;

    std::array<int, n * n> lumas{};
    Image mask(n, n, PixelFormat::Gray8);
    for (int y = 0; y < n; ++y) {
        for (int x = 0; x < n; ++x) {
            const auto* p = small.ptr(x, y);
            const int luma = (p[0] * 114 + p[1] * 587 + p[2] * 299) / 1000;
            lumas[static_cast<std::size_t>(y * n + x)] = luma;
            if (y >= 2 && y < n - 2 && x >= 2 && x < n - 2) {
                const int peak = std::max({p[0], p[1], p[2]});
                const int low = std::min({p[0], p[1], p[2]});
                if (low >= 155 && peak - low <= 55) {
                    mask.row(y)[x] = 255;
                }
            }
        }
    }
    std::nth_element(lumas.begin(), lumas.begin() + lumas.size() / 2, lumas.end());
    if (lumas[lumas.size() / 2] > 165) {
        return false;
    }

    Image fmask(n, n, PixelFormat::Gray8);
    int comp_count = 0;
    int total = 0;
    int bx0 = n, by0 = n, bx1 = 0, by1 = 0;
    for (int y = 2; y < n - 2; ++y) {
        for (int x = 2; x < n - 2; ++x) {
            if (!mask.row(y)[x]) continue;
            std::vector<Point> seen = {{x, y}};
            mask.row(y)[x] = 0;
            for (std::size_t i = 0; i < seen.size(); ++i) {
                const Point q = seen[i];
                for (Point d : std::array{Point{0, -1}, Point{0, 1}, Point{-1, 0}, Point{1, 0}}) {
                    const Point p{q.x + d.x, q.y + d.y};
                    if (!mask.row(p.y)[p.x]) continue;
                    mask.row(p.y)[p.x] = 0;
                    seen.push_back(p);
                }
            }
            if (seen.size() < 4) continue;
            ++comp_count;
            total += static_cast<int>(seen.size());
            for (Point p : seen) {
                fmask.row(p.y)[p.x] = 1;
                bx0 = std::min(bx0, p.x);
                by0 = std::min(by0, p.y);
                bx1 = std::max(bx1, p.x + 1);
                by1 = std::max(by1, p.y + 1);
            }
        }
    }
    if (comp_count < 3 || total < 100 || total > 680) return false;

    const int bw = bx1 - bx0;
    const int bh = by1 - by0;
    if (bw < 22 || bh < 22 || bw > 58 || bh > 58) return false;
    const double aspect = static_cast<double>(bw) / static_cast<double>(bh);
    const double fill = static_cast<double>(total) / static_cast<double>(bw * bh);
    if (aspect < 0.65 || aspect > 1.45 || fill < 0.07 || fill > 0.30) return false;

    const int my = by0 + bh / 2;
    const int mx = bx0 + bw / 2;
    const int top_end = by0 + std::max(1, static_cast<int>(std::lround(bh * 0.42)));
    int q_tl = 0, q_tr = 0, q_bl = 0, q_br = 0;
    int top_cnt = 0, top_min_x = n, top_max_x = -1;
    double sx = 0.0, sy = 0.0;
    for (int y = by0; y < by1; ++y) {
        const auto* row = fmask.row(y);
        for (int x = bx0; x < bx1; ++x) {
            if (!row[x]) continue;
            sx += static_cast<double>(x - bx0);
            sy += static_cast<double>(y - by0);
            if (y < my) {
                if (x < mx) ++q_tl;
                else ++q_tr;
            } else {
                if (x < mx) ++q_bl;
                else ++q_br;
            }
            if (y < top_end) {
                ++top_cnt;
                top_min_x = std::min(top_min_x, x);
                top_max_x = std::max(top_max_x, x);
            }
        }
    }
    if (q_tl < total * 0.08 || q_tr < total * 0.10 || q_bl < total * 0.25 || q_br > total * 0.12) {
        return false;
    }
    if (top_cnt == 0 || top_max_x < top_min_x) return false;
    const double top_span = static_cast<double>(top_max_x - top_min_x + 1) / static_cast<double>(bw);
    const double top_fill = static_cast<double>(top_cnt) / static_cast<double>(std::max(1, (top_end - by0) * bw));
    if (top_span < 0.70 || top_fill > 0.32) return false;

    const double mean_x = sx / static_cast<double>(total);
    const double mean_y = sy / static_cast<double>(total);
    double vx = 0.0, vy = 0.0, cov = 0.0;
    for (int y = by0; y < by1; ++y) {
        const auto* row = fmask.row(y);
        for (int x = bx0; x < bx1; ++x) {
            if (!row[x]) continue;
            const double dx = static_cast<double>(x - bx0) - mean_x;
            const double dy = static_cast<double>(y - by0) - mean_y;
            vx += dx * dx;
            vy += dy * dy;
            cov += dx * dy;
        }
    }
    const double denom = std::sqrt(vx * vy);
    if (denom <= 1e-6) return false;
    const double corr = cov / denom;
    return corr <= -0.20;
}

bool has_mobile_rod_hud_fallback(const ImageView& frame, const CoordMapper& mapper) {
    if (frame.empty() || (frame.channels() != 3 && frame.channels() != 4) ||
        frame.width() < 320 || frame.height() < 240) {
        return false;
    }
    return has_tool_wheel_cream_badge(frame, mapper) && has_mobile_rod_cast_glyph(frame, mapper);
}

bool is_hud_corner_bag_warm_bgr(int b, int g, int r) noexcept {
    return r > 165 && g > 115 && b < 120;
}

bool is_hud_corner_phone_warm_bgr(int b, int g, int r) noexcept {
    return r > 175 && g > 145 && b < 155;
}

double hud_corner_pixel_ratio(const ImageView& frame_bgr,
                              const Rect& roi,
                              bool (*pred)(int, int, int)) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return 0.0;
    const Rect r = roi.clamped(frame_bgr.width(), frame_bgr.height());
    if (r.empty()) return 0.0;
    const int ch = frame_bgr.channels();
    int hits = 0;
    int total = 0;
    for (int y = r.y; y < r.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = r.x; x < r.right(); ++x) {
            const std::uint8_t* px = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            if (pred(px[0], px[1], px[2])) ++hits;
            ++total;
        }
    }
    return (total > 0) ? (static_cast<double>(hits) / static_cast<double>(total)) : 0.0;
}

// 主世界顶角双图标（左上手机 + 右上背包）视觉判据：用于解耦 is_idle_hud 与 is_rod_equipped，
// 使主世界 HUD 可见但未装备钓竿（或钓竿被半透明遮罩遮挡）时 is_idle_hud && !is_rod_equipped 可为真。
bool has_main_world_corner_hud_visual(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const Rect phone_roi = detail::map_720(mapper, 42.0, 18.0, 44.0, 58.0);
    const Rect bag_roi = detail::map_720(mapper, 1186.0, 22.0, 60.0, 54.0);
    const double phone_warm = hud_corner_pixel_ratio(frame_bgr, phone_roi, &is_hud_corner_phone_warm_bgr);
    const double bag_warm = hud_corner_pixel_ratio(frame_bgr, bag_roi, &is_hud_corner_bag_warm_bgr);
    return phone_warm >= 0.07 && bag_warm >= 0.16;
}

} // namespace

bool TemplateHudProbe::is_idle_hud(const ImageView& frame, const CoordMapper& mapper) {
    if (!rod_gray_.empty() && rod_match_score(frame, mapper) >= kRodCcThreshold) {
        return true;
    }
    if (has_mobile_rod_hud_fallback(frame, mapper)) {
        return true;
    }
    // 钓鱼抛竿入水/等咬/咬钩期间左上手机与右上背包仍常驻显示，唯有右侧工具轮圆钮会隐藏；
    // 必须同时确认工具轮圆钮可见，避免钓鱼态被误判为空闲 HUD 锁死浮漂确认与安全收竿。
    return has_main_world_corner_hud_visual(frame, mapper) &&
           has_tool_wheel_cream_badge(frame, mapper);
}

bool TemplateHudProbe::is_rod_equipped(const ImageView& frame, const CoordMapper& mapper) {
    if (rod_gray_.empty()) {
        return true;
    }
    return rod_match_score(frame, mapper) >= kRodCcThreshold ||
           has_mobile_rod_hud_fallback(frame, mapper);
}

bool TaskContext::should_stop() const {
    if (touch != nullptr && touch->is_stopped()) {
        return true;
    }
    return is_stopping ? is_stopping() : false;
}

void TaskContext::emit_log(std::string_view msg) const {
    if (log) {
        log(msg);
    }
}

std::optional<std::string> extract_catch_name(const std::vector<std::string>& texts,
                                              bool dialogue_only,
                                              std::size_t min_cp_len) {
    if (min_cp_len < 1) min_cp_len = 1;
    std::vector<std::string> lines;
    for (const auto& t : texts) {
        std::string trimmed = trim_ascii_ws(t);
        if (!trimmed.empty()) {
            lines.push_back(std::move(trimmed));
        }
    }
    if (lines.empty()) {
        return std::nullopt;
    }

    // 1. 优先匹配 `[「『【《]([^」』】》\s]{1,12})[」』】》]`。
    std::string joined;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) joined.push_back(' ');
        joined += lines[i];
    }
    const auto cps = utf8_to_codepoints(joined);
    auto is_open_bracket = [](std::uint32_t c) {
        return c == 0x300Cu /* 「 */ || c == 0x300Eu /* 『 */ ||
               c == 0x3010u /* 【 */ || c == 0x300Au /* 《 */;
    };
    auto is_close_bracket = [](std::uint32_t c) {
        return c == 0x300Du /* 」 */ || c == 0x300Fu /* 』 */ ||
               c == 0x3011u /* 】 */ || c == 0x300Bu /* 》 */;
    };

    for (std::size_t i = 0; i < cps.size(); ++i) {
        if (!is_open_bracket(cps[i])) {
            continue;
        }
        std::vector<std::uint32_t> inner;
        bool valid_close = false;
        for (std::size_t j = i + 1; j < cps.size() && inner.size() <= 12; ++j) {
            if (is_close_bracket(cps[j])) {
                valid_close = !inner.empty();
                break;
            }
            if (is_space_cp(cps[j])) {
                break;
            }
            inner.push_back(cps[j]);
        }
        if (valid_close && inner.size() <= 12) {
            std::size_t cp_len = 0;
            bool has_cjk = false;
            const std::string cand = filter_name_chars(codepoints_to_utf8(inner), cp_len, has_cjk);
            // 跳过纯状态标记括号（如「【焕彩】花尾燕魟」中的【焕彩】），避免抢占真实鱼种名。
            if (cand == "焕彩" || cand == "焕彩个体") {
                continue;
            }
            if (cp_len >= min_cp_len && cp_len <= 10 && has_cjk && !has_harvest_ignore_substring(cand)) {
                return normalize_fish_name(cand);
            }
        }
    }

    // 2. 逐行剥离焕彩状态标签、前缀与数量后缀。
    auto strip_inline_radiant_tags = [](std::string s) {
        static constexpr std::string_view kTags[] = {
            "（焕彩个体）", "(焕彩个体)", "【焕彩个体】", "[焕彩个体]",
            "（焕彩）", "(焕彩)", "【焕彩】", "[焕彩]",
            "·焕彩", "•焕彩", "的焕彩个体", "焕彩个体",
        };
        for (std::string_view tag : kTags) {
            std::size_t pos = 0;
            while ((pos = s.find(tag, pos)) != std::string::npos) {
                s.erase(pos, tag.size());
            }
        }
        return s;
    };
    for (const std::string& raw : lines) {
        if (has_progress_ratio_pattern(raw)) {
            continue;
        }
        const std::string detagged = strip_inline_radiant_tags(raw);
        bool had_prefix = false;
        std::string cleaned = strip_leading_catch_prefix(detagged, had_prefix);
        if (dialogue_only && !had_prefix) {
            continue;
        }
        cleaned = strip_trailing_qty(cleaned);
        std::size_t cp_len = 0;
        bool has_cjk = false;
        cleaned = filter_name_chars(cleaned, cp_len, has_cjk);
        if (cp_len < min_cp_len || cp_len > 10 || !has_cjk) {
            continue;
        }
        if (has_harvest_ignore_substring(cleaned)) {
            continue;
        }
        return normalize_fish_name(cleaned);
    }
    return std::nullopt;
}

namespace {

// 收线弹窗里左侧 x≈36~37、宽≤21px 的碎片是图标边缘被 OCR 切下的单字；
// 真实鱼名起点 x≈54~65、宽 40~104px。整块 ROI 被读成单字则是弹窗已淡出。
// 历史日志实证："豪"(0.10) 与 "主刺盖鱼"(0.999) 同批出现，取错一个即报错名。
bool catch_ocr_hit_usable(const OcrHit& h, const Rect& roi) {
    if (h.score < 0.55) return false;
    if (roi.w > 0 && roi.h > 0) {
        if (h.box.w >= roi.w * 9 / 10 && h.box.h >= roi.h * 9 / 10) return false;
        if (h.box.x - roi.x <= 4) return false;
    }
    return true;
}

}  // namespace

std::optional<std::string> extract_catch_name(const std::vector<OcrHit>& hits,
                                              const Rect& roi,
                                              bool dialogue_only) {
    std::vector<std::string> texts;
    texts.reserve(hits.size());
    for (const auto& h : hits) {
        if (!catch_ocr_hit_usable(h, roi)) continue;
        texts.push_back(h.text);
    }
    if (texts.empty()) return std::nullopt;
    return extract_catch_name(texts, dialogue_only, /*min_cp_len=*/2);
}

// OCR 在繁体字上更容易认错，而鱼种名的字高度重合：不归一的话
// 「銀鯧」与「银鲳」会被当成两个鱼种计数，同一轮汇总里拆成两条。
namespace {

// 全部 8 种魟鱼（含扩展图鉴满天星黑白魟）× 8 类 ppocr 高频形近错字尾字白名单前缀归一化，零误改非魟鱼名。
constexpr std::string_view kStingrayStems[] = {
    "赤", "花尾燕", "豹纹", "鞭尾", "黑斑条尾", "蓝斑条尾", "多鳞沙粒", "满天星黑白",
};
constexpr std::string_view kStingrayConfusableTails[] = {
    "红", "虹", "缸", "杠", "扛", "肛", "江", "工",
};

constexpr std::pair<std::string_view, std::string_view> kOcrAliases[] = {
    // 鲀鱼类：繁简混用把「鲀」读成「豚」
    {"虎河豚", "虎河鲀"}, {"翻车豚", "翻车鲀"}, {"金球豚", "金球鲀"},
    {"箱豚", "箱鲀"}, {"斑腰单孔豚", "斑腰单孔鲀"}, {"真多棘鳞豚", "真多棘鳞鲀"},
    {"暗纹东方豚", "暗纹东方鲀"}, {"角扳机豚", "角扳机鲀"},
    {"潜水艇河豚", "潜水艇河鲀"},
    // 其余实测出现的错字/异体
    {"松球鱼", "松毬鱼"}, {"黑珍珠鳉", "黑珍珠鱂"}, {"红杉鱼", "红衫鱼"},
    {"玫瑰䰾", "玫瑰鿕"}, {"玫瑰鲃", "玫瑰鿕"},
};

}  // namespace

std::string normalize_fish_name(std::string_view raw) {
    const std::string trimmed = trim_ascii_ws(std::string(raw));
    if (trimmed.empty()) return {};
    // 统一复用 zh_text 繁简转换（合并上游 #726 与鱼类高频表），避免按字节替换错位。
    const std::string simplified = to_simplified(trimmed);
    for (std::string_view stem : kStingrayStems) {
        if (simplified.size() > stem.size() && simplified.compare(0, stem.size(), stem) == 0) {
            const std::string_view tail = std::string_view(simplified).substr(stem.size());
            for (std::string_view bad_tail : kStingrayConfusableTails) {
                if (tail == bad_tail) {
                    return std::string(stem) + "魟";
                }
            }
        }
    }
    for (const auto& [from, to] : kOcrAliases) {
        if (simplified == from) return std::string(to);
    }
    return simplified;
}

std::string format_harvest_summary(const std::map<std::string, int>& counts, int total_catches) {    if (counts.empty()) {
        return {};
    }
    std::vector<std::pair<std::string, int>> items(counts.begin(), counts.end());
    std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
        if (a.second != b.second) return a.second > b.second;
        return a.first < b.first;
    });
    std::ostringstream oss;
    int named_total = 0;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) oss << "、";
        oss << items[i].first << " ×" << items[i].second;
        named_total += items[i].second;
    }
    if (total_catches > named_total) {
        oss << "（未识别名称 ×" << (total_catches - named_total) << "）";
    }
    return oss.str();
}

AutoEatConfig AutoEatConfig::from_json(std::string_view json_text) {
    AutoEatConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;
    if (const auto* v = obj.find("max_eat_attempts"); v && v->is_number()) {
        cfg.max_eat_attempts = std::clamp(v->as_int(kMaxEatAttempts), 1, 5);
    }
    if (const auto* v = obj.find("food_bag_circuit_limit"); v && v->is_number()) {
        cfg.food_bag_circuit_limit = std::clamp(v->as_int(FoodBagBackoff::kDefaultLimit), 1, 10);
    }
    if (const auto* v = obj.find("slot_reappear_timeout_s"); v && v->is_number()) {
        cfg.slot_reappear_timeout_s = std::clamp(v->as_double(1.2), 0.0, 5.0);
    }
    return cfg;
}

AutoDialogueConfig AutoDialogueConfig::from_json(std::string_view json_text) {
    AutoDialogueConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;
    if (const auto* v = obj.find("pause_on_choice"); v && v->is_bool()) {
        cfg.pause_on_choice = v->as_bool();
    }
    if (const auto* v = obj.find("tap_while_typing"); v && v->is_bool()) {
        cfg.tap_while_typing = v->as_bool();
    }
    if (const auto* v = obj.find("skip_npc_menu"); v && v->is_bool()) {
        cfg.skip_npc_menu = v->as_bool();
    }
    if (const auto* v = obj.find("choice_blacklist"); v && v->is_string()) {
        cfg.choice_blacklist = v->as_string();
    }
    if (const auto* v = obj.find("max_steps"); v && v->is_number()) {
        cfg.max_steps = std::clamp(v->as_int(400), 1, 5000);
    }
    return cfg;
}

FixedFishingConfig FixedFishingConfig::from_json(std::string_view json_text) {
    FixedFishingConfig cfg{};
    cfg.auto_aim = true;                   // 契约 #19 默认开启鱼影瞄准
    cfg.require_fish_shadow = true;        // 默认仅见确认鱼影才抛竿，杜绝无鱼盲抛
    cfg.recenter_water_after_catch = true; // 默认钓后纯镜头平滑回正对准水面
    cfg.recenter_tol_norm = 0.045;         // 收紧默认死区至 ±0.045（约 ±58px@720p），防止逐竿漂移漏放
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;
    bool explicit_require_shadow = false;
    bool explicit_recenter_water = false;
    if (const auto* v = obj.find("max_casts"); v && v->is_number()) {
        cfg.max_casts = std::clamp(v->as_int(20), 1, 200);
    }
    if (const auto* v = obj.find("cast_hold_ms"); v && v->is_number()) {
        cfg.cast_hold_s = std::clamp(v->as_double() / 1000.0, 0.08, 1.5);
    }
    if (const auto* v = obj.find("bite_timeout_s"); v && v->is_number()) {
        cfg.bite_timeout_s = std::clamp(v->as_double(), 8.0, 40.0);
    }
    if (const auto* v = obj.find("reel_timeout_s"); v && v->is_number()) {
        cfg.reel_timeout_s = std::clamp(v->as_double(), 15.0, 120.0);
    }
    if (const auto* v = obj.find("auto_eat"); v && v->is_bool()) {
        cfg.auto_eat = v->as_bool();
    }
    if (const auto* v = obj.find("auto_claim_footprints"); v && v->is_bool()) {
        cfg.auto_claim_footprints = v->as_bool();
    }
    parse_footprints_schedule_json(obj, cfg.footprints_schedule);
    if (const auto* v = obj.find("custom_stop"); v && v->is_bool()) {
        cfg.custom_stop = v->as_bool();
    }
    auto parse_non_neg_double = [](const JsonValue* v) -> double {
        if (!v) return 0.0;
        if (v->is_number()) return std::max(0.0, v->as_double(0.0));
        if (v->is_string() && !v->as_string().empty()) {
            try { return std::max(0.0, std::stod(v->as_string())); } catch (...) { return 0.0; }
        }
        return 0.0;
    };
    if (const auto* v = obj.find("custom_target_catches")) {
        cfg.custom_target_catches = std::clamp(static_cast<int>(std::lround(parse_non_neg_double(v))), 0, 999);
    }
    if (const auto* v = obj.find("custom_max_duration_minutes")) {
        cfg.custom_max_duration_minutes = std::clamp(parse_non_neg_double(v), 0.0, 1440.0);
    }
    if (const auto* v = obj.find("ocr_catch_name"); v && v->is_bool()) {
        cfg.ocr_catch_name = v->as_bool();
    }
    if (const auto* v = obj.find("auto_radiant_screenshot"); v && v->is_bool()) {
        cfg.radiant_screenshot.enabled = v->as_bool();
    }
    if (const auto* v = obj.find("radiant_screenshot_dir"); v && v->is_string()) {
        cfg.radiant_screenshot.dir = v->as_string();
    }
    if (const auto* v = obj.find("radiant_screenshot_mask_uid"); v && v->is_bool()) {
        cfg.radiant_screenshot.mask_uid = v->as_bool();
    }
    if (const auto* v = obj.find("gentle_redline"); v && v->is_bool()) {
        cfg.gentle_redline = v->as_bool();
    }
    if (const auto* v = obj.find("use_knock_audio"); v && v->is_bool()) {
        cfg.use_knock_audio = v->as_bool();
    }
    if (const auto* v = obj.find("auto_aim"); v && v->is_bool()) {
        cfg.auto_aim = v->as_bool();
    }
    if (const auto* v = obj.find("require_fish_shadow"); v && v->is_bool()) {
        cfg.require_fish_shadow = v->as_bool();
        explicit_require_shadow = true;
    }
    if (const auto* v = obj.find("recenter_water_after_catch"); v && v->is_bool()) {
        cfg.recenter_water_after_catch = v->as_bool();
        explicit_recenter_water = true;
    }
    if (!cfg.auto_aim) {
        if (!explicit_require_shadow) {
            cfg.require_fish_shadow = false;
        }
        if (!explicit_recenter_water) {
            cfg.recenter_water_after_catch = false;
        }
    }
    if (const auto* v = obj.find("wait_fish_poll_s"); v && v->is_number()) {
        cfg.wait_fish_poll_s = std::clamp(v->as_double(0.25), 0.05, 2.0);
    }
    if (const auto* v = obj.find("recenter_tol_norm"); v && v->is_number()) {
        cfg.recenter_tol_norm = std::clamp(v->as_double(0.045), 0.02, 0.25);
    }
    if (const auto* v = obj.find("target_quality"); v && v->is_string() && !v->as_string().empty()) {
        cfg.target_quality = v->as_string();
    }
    if (const auto* v = obj.find("use_onnx"); v && v->is_bool()) {
        cfg.use_onnx = v->as_bool();
    }
    if (const auto* v = obj.find("cast_strategy"); v && v->is_string() && !v->as_string().empty()) {
        CastStrategy parsed_strategy = cfg.cast_strategy;
        if (try_parse_cast_strategy(v->as_string(), parsed_strategy, /*allow_normalize=*/true)) {
            cfg.cast_strategy = parsed_strategy;
        }
    }
    if (const auto* v = obj.find("max_eat_attempts"); v && v->is_number()) {
        cfg.max_eat_attempts = std::clamp(v->as_int(kMaxEatAttempts), 1, 5);
    }
    return cfg;
}

bool confirm_miracle_food_modal(TaskContext& ctx, const ImageView& initial_frame) {
    if (ctx.ocr == nullptr || ctx.mapper == nullptr || ctx.touch == nullptr || ctx.clock == nullptr) {
        return false;
    }
    Image owned;
    ImageView view = initial_frame;
    if (view.empty()) {
        if (ctx.frames == nullptr) return false;
        auto cap = ctx.frames->capture();
        if (!cap.ok()) return false;
        owned = std::move(cap.value);
        view = owned.view();
    }
    const Rect miracle_modal =
        ctx.mapper->map_roi(RoiSpec{Anchor::Center, -380.0, -160.0, 760.0, 380.0})
            .clamped(view.width(), view.height());
    const auto modal_hits = ctx.ocr->recognize(view, miracle_modal);
    const auto choice_hits = ctx.ocr->recognize(view, ctx.mapper->roi("overeat_choice"));
    std::vector<std::string> all_texts;
    all_texts.reserve(modal_hits.size() + choice_hits.size());
    std::optional<Point> confirm_pt;
    auto collect = [&](const std::vector<OcrHit>& hits) {
        for (const auto& h : hits) {
            all_texts.push_back(h.text);
            if (!confirm_pt.has_value() && is_miracle_confirm_button_text(h.text) && !h.box.empty()) {
                confirm_pt = h.box.center();
            }
        }
    };
    collect(choice_hits);
    collect(modal_hits);
    if (!is_miracle_food_confirm_texts(all_texts)) {
        return false;
    }
    const Point target =
        confirm_pt.value_or(ctx.mapper->map_point(PointSpec{Anchor::Center, 128.0, 96.0}));
    if (!ctx.touch->click(target.x, target.y)) {
        ctx.touch->release_all();
        ctx.clock->sleep_s(0.10);
        if (!ctx.should_stop()) {
            (void)ctx.touch->click(target.x, target.y);
        }
    }
    detail::emit_info(ctx, "检测到奇迹料理确认弹窗，已自动确认食用");
    ctx.clock->sleep_s(0.45);
    return true;
}

bool dismiss_overeat_confirm(TaskContext& ctx, const ImageView& initial_frame) {
    if (ctx.ocr == nullptr || ctx.mapper == nullptr || ctx.touch == nullptr || ctx.clock == nullptr) {
        return false;
    }
    Image owned;
    ImageView view = initial_frame;
    if (view.empty()) {
        if (ctx.frames == nullptr) return false;
        auto cap = ctx.frames->capture();
        if (!cap.ok()) return false;
        owned = std::move(cap.value);
        view = owned.view();
    }

    const auto choice_hits = ctx.ocr->recognize(view, ctx.mapper->roi("overeat_choice"));
    std::vector<std::string> choice_texts;
    std::optional<Point> cancel_pt;
    for (const auto& h : choice_hits) {
        choice_texts.push_back(h.text);
        if (!cancel_pt.has_value() && is_overeat_cancel_text(h.text) && !h.box.empty()) {
            cancel_pt = h.box.center();
        }
    }

    bool confirmed = is_overeat_continue_texts(choice_texts);
    if (!confirmed) {
        const auto bubble_hits = ctx.ocr->recognize(view, ctx.mapper->bottom_anchored_roi("bubble_interior", 0));
        std::vector<std::string> all_texts = choice_texts;
        for (const auto& h : bubble_hits) {
            all_texts.push_back(h.text);
            if (!cancel_pt.has_value() && is_overeat_cancel_text(h.text) && !h.box.empty()) {
                cancel_pt = h.box.center();
            }
        }
        confirmed = is_overeat_confirm_texts(all_texts);
        if (!confirmed) {
            const double sx = static_cast<double>(view.width()) / 1280.0;
            const double sy = static_cast<double>(view.height()) / 720.0;
            const Rect center_modal{
                static_cast<int>(std::lround(220.0 * sx)),
                static_cast<int>(std::lround(140.0 * sy)),
                static_cast<int>(std::lround(840.0 * sx)),
                static_cast<int>(std::lround(440.0 * sy)),
            };
            const auto modal_hits = ctx.ocr->recognize(view, center_modal);
            for (const auto& h : modal_hits) {
                all_texts.push_back(h.text);
                if (!cancel_pt.has_value() && is_overeat_cancel_text(h.text) && !h.box.empty()) {
                    cancel_pt = h.box.center();
                }
            }
            confirmed = is_overeat_confirm_texts(all_texts);
        }
    }
    if (!confirmed) {
        return false;
    }

    const Point target = cancel_pt.value_or(ctx.mapper->point("overeat_cancel"));
    bool cancel_clicked = ctx.touch->click(target.x, target.y);
    if (!cancel_clicked) {
        ctx.touch->release_all();
        ctx.clock->sleep_s(0.10);
        if (!ctx.should_stop()) {
            cancel_clicked = ctx.touch->click(target.x, target.y);
        }
    }
    if (!cancel_clicked) {
        detail::emit_warn(ctx, "点击过饱确认弹窗取消按钮 (" + std::to_string(target.x) + "," +
                                   std::to_string(target.y) + ") 失败");
    }
    // 等待旧吐司消退，禁止紧接着连按二次吃食。
    ctx.clock->sleep_s(kOvereatToastCooldownS);
    return true;
}

namespace {

// 对比点击进食前后食槽内切圆与饥饿数字中心区的像素变化，防止短时低体力吐司自然消退或 force_attempt 伪造成功。
bool has_eat_hud_feedback(const ImageView& before, const ImageView& after, const CoordMapper& mapper) {
    if (before.empty() || after.empty() ||
        before.width() != after.width() || before.height() != after.height() ||
        before.channels() < 3 || after.channels() < 3) {
        return false;
    }
    const int fw = before.width();
    const int fh = before.height();
    const int bc = before.channels();
    const int ac = after.channels();

    // 1. food_slot 内切圆（半径 0.46 * min(w,h)），覆盖食物本体与右下数量角标同时避开四角 3D 背景微动。
    const Rect slot = mapper.bottom_anchored_roi("food_slot", 0).clamped(fw, fh);
    if (slot.w >= 8 && slot.h >= 8) {
        const double cx = static_cast<double>(slot.x) + static_cast<double>(slot.w) * 0.5;
        const double cy = static_cast<double>(slot.y) + static_cast<double>(slot.h) * 0.5;
        const double r = 0.46 * static_cast<double>(std::min(slot.w, slot.h));
        const double r2 = r * r;
        int count = 0;
        int changed = 0;
        double diff_sum = 0.0;
        for (int y = slot.y; y < slot.bottom(); ++y) {
            const double dy = (static_cast<double>(y) + 0.5) - cy;
            const std::uint8_t* brow = before.row(y);
            const std::uint8_t* arow = after.row(y);
            for (int x = slot.x; x < slot.right(); ++x) {
                const double dx = (static_cast<double>(x) + 0.5) - cx;
                if (dx * dx + dy * dy > r2) continue;
                const std::uint8_t* bp = brow + static_cast<std::size_t>(x) * static_cast<std::size_t>(bc);
                const std::uint8_t* ap = arow + static_cast<std::size_t>(x) * static_cast<std::size_t>(ac);
                const int db = std::abs(static_cast<int>(bp[0]) - static_cast<int>(ap[0]));
                const int dg = std::abs(static_cast<int>(bp[1]) - static_cast<int>(ap[1]));
                const int dr = std::abs(static_cast<int>(bp[2]) - static_cast<int>(ap[2]));
                const int mx = std::max({db, dg, dr});
                diff_sum += static_cast<double>(db + dg + dr) / 3.0;
                if (mx >= 24) ++changed;
                ++count;
            }
        }
        if (count > 0) {
            const double mean_diff = diff_sum / static_cast<double>(count);
            const double changed_ratio = static_cast<double>(changed) / static_cast<double>(count);
            if (mean_diff >= 6.0 || changed_ratio >= 0.025) {
                return true;
            }
        }
    }

    // 2. hunger_zero 中心数字区（内缩 15% 避开边缘背景），捕捉非零体力数值或进度弧变化。
    const Rect hroi = mapper.bottom_anchored_roi("hunger_zero", 0).clamped(fw, fh);
    if (hroi.w >= 8 && hroi.h >= 8) {
        const int pad_x = std::max(1, (hroi.w * 15) / 100);
        const int pad_y = std::max(1, (hroi.h * 15) / 100);
        const int x0 = hroi.x + pad_x;
        const int y0 = hroi.y + pad_y;
        const int x1 = std::max(x0 + 1, hroi.right() - pad_x);
        const int y1 = std::max(y0 + 1, hroi.bottom() - pad_y);
        int count = 0;
        int changed = 0;
        double diff_sum = 0.0;
        for (int y = y0; y < y1; ++y) {
            const std::uint8_t* brow = before.row(y);
            const std::uint8_t* arow = after.row(y);
            for (int x = x0; x < x1; ++x) {
                const std::uint8_t* bp = brow + static_cast<std::size_t>(x) * static_cast<std::size_t>(bc);
                const std::uint8_t* ap = arow + static_cast<std::size_t>(x) * static_cast<std::size_t>(ac);
                const int db = std::abs(static_cast<int>(bp[0]) - static_cast<int>(ap[0]));
                const int dg = std::abs(static_cast<int>(bp[1]) - static_cast<int>(ap[1]));
                const int dr = std::abs(static_cast<int>(bp[2]) - static_cast<int>(ap[2]));
                const int mx = std::max({db, dg, dr});
                diff_sum += static_cast<double>(db + dg + dr) / 3.0;
                if (mx >= 28) ++changed;
                ++count;
            }
        }
        if (count > 0) {
            const double mean_diff = diff_sum / static_cast<double>(count);
            const double changed_ratio = static_cast<double>(changed) / static_cast<double>(count);
            // 兼容非零体力一位数变两位数（如 4->14/24）的小面积笔画变化，同时保持静止画面零误判。
            if (mean_diff >= 6.0 || (changed >= 12 && changed_ratio >= 0.020)) {
                return true;
            }
        }
    }

    return false;
}

} // namespace

AutoEatResult run_auto_eat(TaskContext& ctx, const AutoEatConfig& cfg, bool force_attempt) {
    AutoEatResult res{};
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr ||
        ctx.mapper == nullptr || ctx.food == nullptr) {
        res.outcome = EatOutcome::CaptureFailed;
        res.message = "TaskContext 缺少必要依赖";
        return res;
    }

    constexpr double kPreEatReleaseSettleS = 0.08;
    constexpr double kClickRetryGapS = 0.15;
    constexpr double kFailedAttemptGapS = 0.20;
    constexpr double kFirstPollCapS = 0.15;
    constexpr double kForceNoIndicatorSettleCapS = 2.5;
    constexpr double kBagCloseWaitS = 3.6;
    constexpr double kBagClosePollS = 0.25;
    constexpr double kBagStablePostS = 0.15;
    constexpr double kSlotWaitPollS = 0.15;

    auto& backoff = ctx.food->bag_backoff();
    backoff.set_limit(std::clamp(cfg.food_bag_circuit_limit, 1, 10));
    if (backoff.paused()) {
        res.outcome = EatOutcome::CircuitBroken;
        res.food_bag_circuit_broken = true;
        res.stop_reason_code = detail::eat_stop_reason_code(detail::EatStopReason::BagCircuitBroken);
        res.message = "连续 " + std::to_string(backoff.limit()) +
                      " 次进食误开便携餐食包，已暂停自动进食，请检查快捷食物槽配置后手动恢复";
        detail::emit_warn(ctx, res.message);
        return res;
    }

    // 单轮进食窗口内共享一个 FoodBagGuard：无论关闭尝试 1 次还是 2 次，对 backoff 仅计 1 次误开。
    FoodBagGuard bag_guard{};
    auto close_misopened_bag = [&](const FoodBagHit& initial_hit, Image& out_settled) -> bool {
        if (!initial_hit.is_any_bag_open()) {
            return true;
        }
        // 解耦单次关窗尝试计数与单轮误开计费：每次关窗都拥有完整的 2 次 X 点击配额，
        // 同时 opening_credited_ 保持单轮只向 backoff 计 1 次误开。
        bag_guard.begin_close_sequence();
        res.food_bag_misopened = true;
        if (bag_guard.consume_opening_credit()) {
            const bool tripped = backoff.record_opening();
            if (tripped) {
                detail::emit_warn(ctx, "连续 " + std::to_string(backoff.limit()) +
                                           " 次进食误开便携餐食包，已触发熔断暂停自动进食，请手动进食并检查快捷食物槽设置");
            }
        }
        FoodBagHit cur_hit = initial_hit;
        bool alt_close_tried = false;
        bool back_key_tried = false;
        const double close_deadline = ctx.clock->now_s() + kBagCloseWaitS;
        while (!ctx.should_stop()) {
            const double now_t = ctx.clock->now_s();
            if (bag_guard.should_attempt_close(cur_hit.is_any_bag_open(), now_t)) {
                ctx.touch->release_all();
                const Point close_pt = cur_hit.close_pt;
                const bool sent = ctx.touch->click(close_pt.x, close_pt.y);
                const std::string kind_desc =
                    cur_hit.is_regular_bag_entry()
                        ? "普通背包（含左下便携餐食包入口）"
                        : "便携餐食包";
                detail::emit_warn(ctx, "检测到误开" + kind_desc + "，第 " +
                                           std::to_string(bag_guard.close_attempts()) +
                                           " 次点击右上关闭 X (" + std::to_string(close_pt.x) + "," +
                                           std::to_string(close_pt.y) + ") " +
                                           std::string(sent ? "已发送" : "失败") + "，等待界面恢复");
            } else if (!alt_close_tried && bag_guard.close_attempts() >= FoodBagGuard::kMaxCloseAttempts &&
                       cur_hit.is_any_bag_open()) {
                alt_close_tried = true;
                ctx.touch->release_all();
                const Point alt_pt = ctx.mapper->map_point({Anchor::TopRight, -66.0, 35.0});
                const bool alt_sent = ctx.touch->click(alt_pt.x, alt_pt.y);
                detail::emit_warn(ctx, "便携餐食包两次点击默认 X 未关闭，尝试高位 X (" +
                                           std::to_string(alt_pt.x) + "," + std::to_string(alt_pt.y) +
                                           ") 纠偏 " + std::string(alt_sent ? "已发送" : "失败"));
            } else if (!back_key_tried && alt_close_tried && cur_hit.is_any_bag_open()) {
                back_key_tried = true;
                ctx.touch->release_all();
                const bool back_sent = ctx.touch->click_key(4);
                detail::emit_warn(ctx, "便携餐食包高位 X 纠偏后仍未关闭，尝试系统 BACK 键兜底 " +
                                           std::string(back_sent ? "已发送" : "未支持/失败"));
            }
            const double rem = close_deadline - ctx.clock->now_s();
            if (rem <= 0.0) {
                break;
            }
            ctx.clock->sleep_s(std::min(kBagClosePollS, rem));
            if (ctx.should_stop()) {
                return false;
            }
            auto rechk = ctx.frames->capture();
            if (!rechk.ok()) {
                return false;
            }
            cur_hit = ctx.food->detect_food_bag_open(rechk.value.view(), *ctx.mapper);
            if (!cur_hit.is_any_bag_open()) {
                // 关闭背包后短等界面动画稳定，再重新抓帧交给上层判态。
                ctx.clock->sleep_s(kBagStablePostS);
                if (!ctx.should_stop()) {
                    if (auto settled = ctx.frames->capture(); settled.ok()) {
                        out_settled = std::move(settled.value);
                        return !ctx.food->detect_food_bag_open(out_settled.view(), *ctx.mapper).is_any_bag_open();
                    }
                }
                out_settled = std::move(rechk.value);
                return true;
            }
        }
        detail::emit_warn(ctx, "便携餐食包关闭后未确认回到大世界界面，放弃本轮补点");
        return false;
    };

    const int max_attempts = std::clamp(cfg.max_eat_attempts, 1, 5);
    bool prev_attempt_unverified = false;
    bool any_verified_progress = false;
    bool last_click_failed = false;
    bool had_confirmed_zero = false;
    std::string trigger_source = force_attempt ? "强制补食" : "";
    Image last_eat_frame;
    FoodStatus last_eat_st{};

    for (int attempt = 0; attempt < max_attempts; ++attempt) {
        if (ctx.should_stop()) {
            res.outcome = EatOutcome::Stopped;
            res.message = "已手动停止补食";
            return res;
        }
        if (backoff.paused()) {
            res.outcome = EatOutcome::CircuitBroken;
            res.food_bag_circuit_broken = true;
            res.stop_reason_code = detail::eat_stop_reason_code(detail::EatStopReason::BagCircuitBroken);
            res.message = "连续 " + std::to_string(backoff.limit()) +
                          " 次进食误开便携餐食包，已触发熔断暂停自动进食";
            return res;
        }
        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            res.outcome = EatOutcome::CaptureFailed;
            res.message = cap.error;
            return res;
        }

        // 若进入本轮前屏幕已停留于便携餐食包/普通背包，先安全关闭并等待界面稳定再判态。
        if (const FoodBagHit pre_bag = ctx.food->detect_food_bag_open(cap.value.view(), *ctx.mapper);
            pre_bag.is_any_bag_open()) {
            Image settled;
            const bool closed = close_misopened_bag(pre_bag, settled);
            if (ctx.should_stop()) {
                res.outcome = EatOutcome::Stopped;
                res.message = "已手动停止补食";
                return res;
            }
            if (backoff.paused()) {
                res.outcome = EatOutcome::CircuitBroken;
                res.food_bag_circuit_broken = true;
                res.stop_reason_code = detail::eat_stop_reason_code(detail::EatStopReason::BagCircuitBroken);
                res.message = "连续 " + std::to_string(backoff.limit()) +
                              " 次进食误开便携餐食包，已触发熔断暂停自动进食";
                return res;
            }
            if (!closed || settled.empty()) {
                res.outcome = EatOutcome::CircuitBroken;
                res.stop_reason_code = detail::eat_stop_reason_code(detail::EatStopReason::BagCloseUnconfirmed);
                res.message = "误开便携餐食包未能安全关闭，触发熔断";
                detail::emit_warn(ctx, res.message);
                return res;
            }
            cap.value = std::move(settled);
        }

        FoodStatus st = ctx.food->inspect(cap.value.view(), *ctx.mapper);
        // PR #1025：已确认归零后在首次点击前/未验证重试阶段若默认阈值漏检鱼塘暗水面发暗的 "0"，用 pre_eat 复核兜底。
        if (!st.hunger_zero && !any_verified_progress && had_confirmed_zero) {
            bool recheck_geom = false;
            const double recheck_score =
                ctx.food->recheck_hunger_zero(cap.value.view(), *ctx.mapper, &recheck_geom);
            if (recheck_score >= FoodVision::kZeroMaskCcThreshold) {
                st.zero_score = recheck_score;
                st.zero_geometry_ok = recheck_geom;
                st.hunger_zero = true;
                st.food_slot_visible = true;
                st.hud_visible = true;
                if (ctx.food->has_empty_template()) {
                    st.empty_score = ctx.food->match_empty_slot(cap.value.view(), *ctx.mapper);
                    st.food_configured = (st.empty_score < FoodVision::kEmptySlotGrayCcThreshold);
                } else {
                    st.food_configured = true;
                }
            }
        }
        if (st.hunger_zero) {
            had_confirmed_zero = true;
            trigger_source = "体力归零";
        } else if (st.low_stamina_toast && trigger_source.empty()) {
            trigger_source = "力气不足提示";
        }
        last_eat_frame = cap.value.clone();
        last_eat_st = st;

        // 移动端实机特性：挥斧/挥工具期间快捷食物槽动态隐藏（无 food_ui_blocked 弹窗）。
        // 仅凭低体力吐司或重试态发现槽位短暂隐藏时，先短暂等待其重现，绝不误判为食物耗尽或误开背包。
        const bool slot_hidden_now =
            (st.low_stamina_toast && !st.food_slot_visible) ||
            ((force_attempt || prev_attempt_unverified) && !st.hunger_zero && !st.low_stamina_toast &&
             !ctx.food->is_quick_food_slot_visible(cap.value.view(), *ctx.mapper));
        if (slot_hidden_now) {
            const double wait_cap_s =
                cfg.defer_when_slot_hidden ? std::clamp(cfg.slot_reappear_timeout_s, 0.0, 5.0)
                                           : std::clamp(std::min(cfg.slot_reappear_timeout_s, 0.35), 0.0, 5.0);
            const double slot_deadline = ctx.clock->now_s() + wait_cap_s;
            bool slot_restored = false;
            while (ctx.clock->now_s() < slot_deadline && !ctx.should_stop()) {
                const double rem = slot_deadline - ctx.clock->now_s();
                ctx.clock->sleep_s(std::min(kSlotWaitPollS, std::max(0.0, rem)));
                if (ctx.should_stop()) {
                    res.outcome = EatOutcome::Stopped;
                    res.message = "已手动停止补食";
                    return res;
                }
                auto wait_cap = ctx.frames->capture();
                if (!wait_cap.ok()) {
                    res.outcome = EatOutcome::CaptureFailed;
                    res.message = wait_cap.error;
                    return res;
                }
                if (const FoodBagHit wait_bag =
                        ctx.food->detect_food_bag_open(wait_cap.value.view(), *ctx.mapper);
                    wait_bag.is_any_bag_open()) {
                    Image settled;
                    if (!close_misopened_bag(wait_bag, settled) || backoff.paused()) {
                        res.outcome = EatOutcome::CircuitBroken;
                        res.food_bag_circuit_broken = backoff.paused();
                        res.stop_reason_code = detail::eat_stop_reason_code(
                            backoff.paused() ? detail::EatStopReason::BagCircuitBroken
                                             : detail::EatStopReason::BagCloseUnconfirmed);
                        res.message = backoff.paused()
                                          ? "连续 " + std::to_string(backoff.limit()) +
                                                " 次进食误开便携餐食包，已触发熔断暂停自动进食"
                                          : "误开便携餐食包未能安全关闭，触发熔断";
                        return res;
                    }
                    cap.value = std::move(settled);
                    st = ctx.food->inspect(cap.value.view(), *ctx.mapper);
                    slot_restored = st.food_slot_visible ||
                                    ctx.food->is_quick_food_slot_visible(cap.value.view(), *ctx.mapper);
                    if (slot_restored) break;
                    continue;
                }
                const FoodStatus wait_st = ctx.food->inspect(wait_cap.value.view(), *ctx.mapper);
                if (wait_st.food_slot_visible ||
                    ctx.food->is_quick_food_slot_visible(wait_cap.value.view(), *ctx.mapper)) {
                    cap.value = std::move(wait_cap.value);
                    st = wait_st;
                    slot_restored = true;
                    break;
                }
            }
            if (!slot_restored) {
                if (cfg.defer_when_slot_hidden) {
                    if (res.attempts == 0) {
                        res.slot_hidden_deferred = true;
                        res.outcome = EatOutcome::NotNeeded;
                        res.message = "挥斧/工具动作期间快捷食物槽短暂隐藏，暂缓本轮进食";
                        detail::emit_info(ctx, res.message);
                        return res;
                    }
                    if (any_verified_progress) {
                        (void)backoff.observe_recovery(true);
                        res.outcome = EatOutcome::AteRestored;
                        res.message = "体力已恢复";
                        return res;
                    }
                    res.slot_hidden_deferred = true;
                    res.outcome = EatOutcome::CircuitBroken;
                    res.message = "快捷食物槽持续隐藏未能复核，本轮暂缓补点";
                    detail::emit_warn(ctx, res.message);
                    return res;
                }
                detail::emit_info(ctx, "快捷食物槽暗盘轮廓受亮背景影响未检出，按实际低体力需求继续尝试点击进食");
            }
        }

        const bool need_eat = st.hunger_zero || st.low_stamina_toast ||
                              (force_attempt && attempt == 0) || prev_attempt_unverified;
        if (!need_eat) {
            if (res.attempts == 0) {
                res.outcome = EatOutcome::NotNeeded;
                res.message = "当前体力充足，无需补食";
            } else if (any_verified_progress) {
                (void)backoff.observe_recovery(true);
                res.outcome = EatOutcome::AteRestored;
                res.message = "体力已恢复";
            } else {
                res.outcome = EatOutcome::CircuitBroken;
                res.message = "自动补食未观测到生效证据，触发熔断";
                detail::emit_warn(ctx, res.message);
            }
            return res;
        }
        if ((st.hunger_zero || st.low_stamina_toast) && st.food_slot_visible && !st.food_configured) {
            res.outcome = EatOutcome::NoFoodConfigured;
            res.stop_reason_code = detail::eat_stop_reason_code(
                res.attempts > 0 ? detail::EatStopReason::FoodExhausted
                                 : detail::EatStopReason::FoodNotConfigured);
            res.message = "快捷食物槽为空，停止自动吃食";
            detail::emit_warn(ctx, res.message);
            return res;
        }
        if (ctx.food->has_empty_template() &&
            (!cfg.defer_when_slot_hidden ||
             ((force_attempt || prev_attempt_unverified) && !st.hunger_zero && !st.low_stamina_toast &&
              ctx.food->is_quick_food_slot_visible(cap.value.view(), *ctx.mapper)))) {
            if (ctx.food->match_empty_slot(cap.value.view(), *ctx.mapper) >=
                FoodVision::kEmptySlotGrayCcThreshold) {
                res.outcome = EatOutcome::NoFoodConfigured;
                res.stop_reason_code = detail::eat_stop_reason_code(
                    res.attempts > 0 ? detail::EatStopReason::FoodExhausted
                                     : detail::EatStopReason::FoodNotConfigured);
                res.message = "快捷食物槽为空，停止自动吃食";
                detail::emit_warn(ctx, res.message);
                return res;
            }
        }

        // 点击进食前强制释放全部残指并短等 80ms，使用干净短按避免误长按打开便携餐食包。
        const int active_before = ctx.touch->active_count();
        ctx.touch->release_all();
        if (active_before > 0) {
            detail::emit_info(ctx, "补食前检测到 " + std::to_string(active_before) +
                                       " 个残留触点，已强制释放并等待输入清零");
        }
        ctx.clock->sleep_s(kPreEatReleaseSettleS);
        if (ctx.should_stop()) {
            res.outcome = EatOutcome::Stopped;
            res.message = "已手动停止补食";
            return res;
        }

        const Point eat_pt = ctx.mapper->bottom_anchored_point("eat_button");
        ++res.attempts;
        const std::string pt_tag = "(" + std::to_string(eat_pt.x) + "," + std::to_string(eat_pt.y) + ")";
        constexpr int kEatTapHoldMs = 55;
        bool click_ok = ctx.touch->click_short(eat_pt.x, eat_pt.y, kEatTapHoldMs);
        if (!click_ok) {
            detail::emit_warn(ctx, "自动补食第 " + std::to_string(res.attempts) + "/" +
                                       std::to_string(max_attempts) + " 次点击 " + pt_tag +
                                       " 失败，释放残指后短暂补点一次");
            ctx.touch->release_all();
            ctx.clock->sleep_s(kClickRetryGapS);
            if (ctx.should_stop()) {
                res.outcome = EatOutcome::Stopped;
                res.message = "已手动停止补食";
                return res;
            }
            click_ok = ctx.touch->click_short(eat_pt.x, eat_pt.y, kEatTapHoldMs);
        }
        if (!click_ok) {
            last_click_failed = true;
            prev_attempt_unverified = true;
            detail::emit_warn(ctx, "自动补食第 " + std::to_string(res.attempts) + "/" +
                                       std::to_string(max_attempts) + " 次补点 " + pt_tag +
                                       " 仍失败，跳过结算等待");
            if (attempt + 1 < max_attempts) {
                ctx.clock->sleep_s(kFailedAttemptGapS);
            }
            continue;
        }
        last_click_failed = false;
        detail::emit_info(ctx, "触发自动补食（第 " + std::to_string(res.attempts) + "/" +
                                   std::to_string(max_attempts) + " 次，eat_button=" + pt_tag + "）……");

        const bool has_pre_indicator = st.hunger_zero || st.low_stamina_toast;
        const double settle_window = has_pre_indicator
                                         ? cfg.settle_timeout_s
                                         : std::min(cfg.settle_timeout_s, kForceNoIndicatorSettleCapS);
        const double deadline = ctx.clock->now_s() + settle_window;
        bool hunger_cleared_once = false;
        bool hud_feedback_observed = false;
        bool bag_opened_this_attempt = false;
        bool first_poll = true;
        while (ctx.clock->now_s() < deadline) {
            if (ctx.should_stop()) {
                res.outcome = EatOutcome::Stopped;
                res.message = "已手动停止补食";
                return res;
            }
            const double poll_step =
                first_poll ? std::min(cfg.poll_interval_s, kFirstPollCapS) : cfg.poll_interval_s;
            first_poll = false;
            ctx.clock->sleep_s(poll_step);
            auto after = ctx.frames->capture();
            if (!after.ok()) {
                res.outcome = EatOutcome::CaptureFailed;
                res.message = after.error;
                return res;
            }
            // #545/#582 必须先于食槽像素差分检测是否误开便携餐食包/普通背包，防止背包界面伪造食槽变化。
            if (const FoodBagHit after_bag =
                    ctx.food->detect_food_bag_open(after.value.view(), *ctx.mapper);
                after_bag.is_any_bag_open()) {
                hunger_cleared_once = false;
                hud_feedback_observed = false;
                bag_opened_this_attempt = true;
                Image settled;
                const bool closed = close_misopened_bag(after_bag, settled);
                if (ctx.should_stop()) {
                    res.outcome = EatOutcome::Stopped;
                    res.message = "已手动停止补食";
                    return res;
                }
                if (backoff.paused()) {
                    res.outcome = EatOutcome::CircuitBroken;
                    res.food_bag_circuit_broken = true;
                    res.stop_reason_code = detail::eat_stop_reason_code(detail::EatStopReason::BagCircuitBroken);
                    res.message = "连续 " + std::to_string(backoff.limit()) +
                                  " 次进食误开便携餐食包，已触发熔断暂停自动进食";
                    return res;
                }
                if (!closed) {
                    res.outcome = EatOutcome::CircuitBroken;
                    res.stop_reason_code = detail::eat_stop_reason_code(detail::EatStopReason::BagCloseUnconfirmed);
                    res.message = "误开便携餐食包未能安全关闭，触发熔断";
                    detail::emit_warn(ctx, res.message);
                    return res;
                }
                break;
            }
            if (confirm_miracle_food_modal(ctx, after.value.view())) {
                hud_feedback_observed = true;
                any_verified_progress = true;
                continue;
            }
            if (dismiss_overeat_confirm(ctx, after.value.view())) {
                res.outcome = EatOutcome::OvereatDismissed;
                res.overeat_cancelled = true;
                res.message = "命中过饱/重复食用确认弹窗，已取消并停止连按";
                detail::emit_info(ctx, res.message);
                return res;
            }
            const FoodStatus after_st = ctx.food->inspect(after.value.view(), *ctx.mapper);
            if (st.hunger_zero && !after_st.hunger_zero) {
                hunger_cleared_once = true;
                any_verified_progress = true;
            }
            if (!hud_feedback_observed) {
                const bool slot_changed =
                    has_eat_hud_feedback(cap.value.view(), after.value.view(), *ctx.mapper);
                const bool became_empty =
                    ctx.food->has_empty_template() &&
                    ctx.food->is_quick_food_slot_visible(after.value.view(), *ctx.mapper) &&
                    ctx.food->match_empty_slot(after.value.view(), *ctx.mapper) >=
                        FoodVision::kEmptySlotGrayCcThreshold;
                if (slot_changed || became_empty) {
                    hud_feedback_observed = true;
                    any_verified_progress = true;
                }
            }
            const bool verified_restored = hunger_cleared_once || hud_feedback_observed;
            if (!after_st.hunger_zero && !after_st.low_stamina_toast && verified_restored) {
                (void)backoff.observe_recovery(true);
                res.outcome = EatOutcome::AteRestored;
                res.message = "自动补食成功，体力已恢复";
                detail::emit_ok(ctx, res.message);
                return res;
            }
        }
        if (bag_opened_this_attempt) {
            prev_attempt_unverified = true;
            continue;
        }
        // 若饥饿图标已恢复，或非零体力路径（low_stamina_toast / force_attempt）已观测到明确的食槽/体力数字变化、
        // 仅旧「体力不足」提示尚未消退时，绝不再次点击吃食触发过饱确认弹窗；等待旧吐司自然消退后即确认恢复。
        if (hunger_cleared_once || hud_feedback_observed) {
            const double fade_deadline = ctx.clock->now_s() + 2.2;
            bool hunger_still_zero = st.hunger_zero && !hunger_cleared_once;
            while (ctx.clock->now_s() < fade_deadline && !ctx.should_stop()) {
                ctx.clock->sleep_s(0.30);
                if (auto after2 = ctx.frames->capture(); after2.ok()) {
                    if (dismiss_overeat_confirm(ctx, after2.value.view())) {
                        res.outcome = EatOutcome::OvereatDismissed;
                        res.overeat_cancelled = true;
                        res.message = "命中过饱/重复食用确认弹窗，已取消并停止连按";
                        detail::emit_info(ctx, res.message);
                        return res;
                    }
                    const FoodStatus st2 = ctx.food->inspect(after2.value.view(), *ctx.mapper);
                    hunger_still_zero = st2.hunger_zero;
                    if (!st2.hunger_zero && !st2.low_stamina_toast) break;
                }
            }
            if (ctx.should_stop()) {
                res.outcome = EatOutcome::Stopped;
                res.message = "已手动停止补食";
                return res;
            }
            if (hunger_cleared_once || !hunger_still_zero) {
                (void)backoff.observe_recovery(true);
                res.outcome = EatOutcome::AteRestored;
                res.message = "自动补食成功，体力已恢复";
                detail::emit_ok(ctx, res.message);
                return res;
            }
        }
        prev_attempt_unverified = true;
        if (!hud_feedback_observed) {
            detail::emit_warn(ctx, "自动补食第 " + std::to_string(res.attempts) + "/" +
                                       std::to_string(max_attempts) + " 次点击 " + pt_tag +
                                       " 后未观测到食槽或体力变化，疑似点击未生效");
        }
    }

    detail::EatFailureDiagContext diag{};
    diag.trigger_source = trigger_source.empty() ? "体力归零/力气不足" : trigger_source;
    diag.eat_clicks_sent = res.attempts;
    diag.active_contacts = ctx.touch->active_count();
    diag.retry_count = res.attempts;
    diag.max_retries = max_attempts;
    diag.slot_visible = last_eat_st.food_slot_visible;
    diag.food_configured = last_eat_st.food_configured;
    diag.hunger_zero = last_eat_st.hunger_zero;
    diag.food_bag_open = last_eat_st.food_bag_open || res.food_bag_misopened;
    if (!last_eat_frame.empty()) {
        const ImageView fv = last_eat_frame.view();
        if (const auto cue = blocking_popup_cue(fv, *ctx.mapper); cue.has_value()) {
            diag.popup_cue = std::string(*cue);
        }
        diag.map_overlay = is_map_overlay_frame(fv);
        diag.dialogue_active =
            (ctx.dialogue != nullptr && ctx.dialogue->detect(fv, *ctx.mapper).has_value()) ||
            DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper);
        diag.cast_active =
            BiteDetector::detect_cast_button_gold_ring(fv, *ctx.mapper) ||
            (ctx.bite != nullptr && ctx.bite->detect(fv, *ctx.mapper).has_value());
        diag.has_hud_probe = (ctx.hud_probe != nullptr);
        diag.hud_idle = diag.has_hud_probe && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper);
    }

    res.outcome = EatOutcome::CircuitBroken;
    res.stop_reason_code = detail::eat_stop_reason_code(
        last_click_failed
            ? detail::EatStopReason::ClickFailed
            : (res.food_bag_misopened ? detail::EatStopReason::BagMisopened
                                      : detail::EatStopReason::Unconfirmed));
    res.message = std::string(last_click_failed
                                  ? "连续点击进食按钮均注入失败，触发熔断"
                                  : "连续尝试吃食达到上限仍未恢复体力或未观测到生效反馈，触发熔断") +
                  "（" + detail::format_eat_failure_summary(diag, "安全停止") + "）";
    detail::emit_warn(ctx, res.message);
    return res;
}

namespace {

struct AutoDialogueBroadcastScan {
    bool has_broadcast_kw = false;
    bool has_forbid = false;
};

// 独立自动对话内的每日星光/鹊可播报关键词与付费禁词双态识别（顶边覆盖 y=445 主播名牌「鹊可」至底部 y=675）。
AutoDialogueBroadcastScan scan_auto_dialogue_broadcast(TaskContext& ctx, const ImageView& fv) {
    AutoDialogueBroadcastScan out{};
    if (!ctx.ocr || !ctx.mapper || fv.empty() || ctx.should_stop()) {
        return out;
    }
    const Rect bcast_roi = detail::map_720(*ctx.mapper, 220.0, 445.0, 840.0, 230.0);
    const auto hits = detail::ocr_roi(ctx, fv, bcast_roi);
    if (hits.empty()) {
        return out;
    }
    std::vector<std::string> texts;
    texts.reserve(hits.size());
    for (const auto& h : hits) {
        if (!h.text.empty()) {
            texts.push_back(h.text);
        }
    }
    if (contains_any_keyword(texts, blocking_overlay_forbid_keywords())) {
        out.has_forbid = true;
        return out;
    }
    out.has_broadcast_kw = detail::find_ocr_any(hits, {
        "每日星光播报", "星光播报", "每日播报", "嗒啦",
        "鹊可", "实习主播", "超短波趣闻", "奇迹花车", "今日趣闻", "播报完毕",
    }).has_value();
    return out;
}

} // namespace

AutoDialogueResult run_auto_dialogue(TaskContext& ctx, const AutoDialogueConfig& cfg) {
    AutoDialogueResult res{};
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr ||
        ctx.mapper == nullptr || ctx.dialogue == nullptr) {
        res.reason = DialogueStopReason::CaptureFailed;
        res.message = "TaskContext 缺少必要依赖";
        return res;
    }

    int clear_streak = 0;
    int pure_dark_bcast_clicks = 0;
    int cream_miss_streak = 0;
    int pure_cream_fallback_clicks = 0;
    double last_fallback_tap_s = -1e9;
    BubbleInkSignature last_cream_fallback_sig{};
    DialogueReboundGuard rebound_guard{};
    std::vector<Rect> prev_choice_boxes;
    int choice_empty_ocr_streak = 0;
    const auto choice_blacklist =
        build_dialogue_choice_blacklist(cfg.skip_npc_menu, cfg.choice_blacklist);
    const Point cont_pt = ctx.mapper->point("dialogue_continue");
    detail::emit_info(ctx, "开始自动推进对话（最大步数=" + std::to_string(cfg.max_steps) +
                               "，遇选项暂停=" + std::string(cfg.pause_on_choice ? "是" : "否") + "）");
    for (int step = 0; step < cfg.max_steps; ++step) {
        if (ctx.should_stop()) {
            res.reason = DialogueStopReason::Stopped;
            res.message = "已手动停止对话推进";
            return res;
        }
        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            res.reason = DialogueStopReason::CaptureFailed;
            res.message = cap.error;
            return res;
        }

        const ImageView fv = cap.value.view();
        const double now = ctx.clock->now_s();
        const auto hit = ctx.dialogue->detect(fv, *ctx.mapper);
        if (!hit.has_value()) {
            prev_choice_boxes.clear();
            choice_empty_ocr_streak = 0;
            const bool has_cream = DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper);
            // 若奶油气泡仍在且命中的是三点波浪，视为演出等待而非对话结束。
            if (has_cream && ctx.dialogue->has_waiting_dots(fv, *ctx.mapper)) {
                clear_streak = 0;
                cream_miss_streak = 0;
                rebound_guard.on_waiting_dots(
                    now, DialogueDetector::compute_bubble_ink_signature(fv, *ctx.mapper));
                ++res.waiting_dots_polls;
                const double wait_s = std::max(cfg.clear_confirm_delay_s,
                                               base_frame_interval_s(ActivityPhase::Dialogue));
                ctx.clock->sleep_s(wait_s);
                continue;
            }
            // 奶油气泡仍在且出现选项胶囊（即使 quote 模板漏检）：优先保护选项暂停与黑名单，绝不盲点推进。
            if (has_cream) {
                const auto raw_pills = DialogueDetector::find_choice_pills(fv, *ctx.mapper);
                if (!raw_pills.empty()) {
                    if (cfg.pause_on_choice) {
                        res.reason = DialogueStopReason::PausedOnChoice;
                        res.message = "检测到对话选项胶囊，已暂停等待玩家选择";
                        return res;
                    }
                    if (!choice_blacklist.empty() && ctx.ocr != nullptr) {
                        const Rect menu_roi = dialogue_choice_menu_roi(
                            raw_pills, ctx.mapper->roi("dialogue_choice"), fv.width(), fv.height());
                        const auto ocr_hits = detail::ocr_roi(ctx, fv, menu_roi);
                        std::vector<std::string> texts;
                        texts.reserve(ocr_hits.size());
                        for (const auto& h : ocr_hits) {
                            if (!h.text.empty()) texts.push_back(h.text);
                        }
                        if (const auto blocked = match_dialogue_choice_blacklist(texts, choice_blacklist);
                            blocked.has_value()) {
                            res.reason = DialogueStopReason::PausedOnChoice;
                            res.message = "检测到敏感/功能对话选项（命中「" + *blocked + "」），已暂停自动选择等待手动操作";
                            detail::emit_warn(ctx, res.message);
                            return res;
                        }
                    }
                }
            }
            // 每日星光/鹊可播报（暗色播报框或播报词）：推进 dialogue_continue 而不递增 clear_streak；
            // 一旦底部区域命中付费/充值/退出等禁词（has_forbid），硬阻断全部纯视觉兜底点击（暗色框与奶油底色均 0 点击）。
            const AutoDialogueBroadcastScan bcast_scan = scan_auto_dialogue_broadcast(ctx, fv);
            const bool has_bcast_kw = bcast_scan.has_broadcast_kw;
            const bool idle_hud = (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper));
            const bool has_dark_bcast = !has_cream && !idle_hud && DialogueDetector::has_dark_broadcast_box(fv, *ctx.mapper);
            if (!bcast_scan.has_forbid && (has_bcast_kw || (has_dark_bcast && pure_dark_bcast_clicks < 3))) {
                clear_streak = 0;
                cream_miss_streak = 0;
                rebound_guard.on_bubble_visible(now);
                if (has_bcast_kw) {
                    pure_dark_bcast_clicks = 0;
                    pure_cream_fallback_clicks = 0;
                }
                if (!rebound_guard.in_close_rebound_window(now) && (now - last_fallback_tap_s) >= 0.35) {
                    const BubbleInkSignature sig = DialogueDetector::compute_bubble_ink_signature(fv, *ctx.mapper);
                    if (ctx.touch->click(cont_pt.x, cont_pt.y)) {
                        last_fallback_tap_s = ctx.clock->now_s();
                        rebound_guard.on_advanced(DialogueKind::Teardrop, last_fallback_tap_s, sig);
                        ++res.taps;
                        if (!has_bcast_kw) {
                            ++pure_dark_bcast_clicks;
                        }
                    }
                }
                const double delay = std::max(cfg.step_delay_s,
                                              base_frame_interval_s(ActivityPhase::Dialogue));
                ctx.clock->sleep_s(delay);
                continue;
            }
            // 防瞬时 quote 模板漏检误退守卫：奶油气泡体仍在且未命中付费/退出禁词时前 2 帧短暂等待不计 clear_streak，
            // 持续漏检则做有界（最多 3 次无变化熔断）推进，文本推进则刷新预算。
            if (!bcast_scan.has_forbid && has_cream) {
                const BubbleInkSignature sig = DialogueDetector::compute_bubble_ink_signature(fv, *ctx.mapper);
                if (last_cream_fallback_sig.valid &&
                    DialogueDetector::bubble_ink_changed(last_cream_fallback_sig, sig)) {
                    pure_cream_fallback_clicks = 0;
                }
                ++cream_miss_streak;
                if (cream_miss_streak <= 2) {
                    clear_streak = 0;
                    rebound_guard.on_bubble_visible(now);
                    ctx.clock->sleep_s(std::max(cfg.clear_confirm_delay_s, 0.12));
                    continue;
                }
                if (pure_cream_fallback_clicks < 3) {
                    clear_streak = 0;
                    rebound_guard.on_bubble_visible(now);
                    if (!rebound_guard.in_close_rebound_window(now) && (now - last_fallback_tap_s) >= 0.35) {
                        if (ctx.touch->click(cont_pt.x, cont_pt.y)) {
                            last_fallback_tap_s = ctx.clock->now_s();
                            last_cream_fallback_sig = sig;
                            rebound_guard.on_advanced(DialogueKind::Teardrop, last_fallback_tap_s, sig);
                            ++res.taps;
                            ++pure_cream_fallback_clicks;
                        }
                    }
                    const double delay = std::max(cfg.step_delay_s,
                                                  base_frame_interval_s(ActivityPhase::Dialogue));
                    ctx.clock->sleep_s(delay);
                    continue;
                }
            } else {
                cream_miss_streak = 0;
                pure_cream_fallback_clicks = 0;
                if (!has_dark_bcast || bcast_scan.has_forbid) {
                    pure_dark_bcast_clicks = 0;
                }
                last_cream_fallback_sig = {};
            }
            rebound_guard.on_bubble_absent(now);
            ++clear_streak;
            if (clear_streak >= cfg.clear_confirm_frames) {
                res.reason = DialogueStopReason::Completed;
                res.message = "对话气泡已消失，推进完成";
                return res;
            }
            ctx.clock->sleep_s(cfg.clear_confirm_delay_s);
            continue;
        }

        clear_streak = 0;
        cream_miss_streak = 0;
        pure_cream_fallback_clicks = 0;
        pure_dark_bcast_clicks = 0;
        last_cream_fallback_sig = {};
        rebound_guard.on_bubble_visible(now);
        const BubbleInkSignature sig = DialogueDetector::compute_bubble_ink_signature(fv, *ctx.mapper);
        if (hit->kind == DialogueKind::Choice) {
            if (cfg.pause_on_choice) {
                res.reason = DialogueStopReason::PausedOnChoice;
                res.message = "检测到对话选项胶囊，已暂停等待玩家选择";
                return res;
            }
            // 选项胶囊先确认连续两帧几何稳定后再跑黑名单 OCR 与点击，防滑入首帧 OCR 为空绕过黑名单。
            const auto& boxes = hit->choice_boxes;
            if (!boxes.empty() && !dialogue_choice_boxes_settled(prev_choice_boxes, boxes)) {
                prev_choice_boxes = boxes;
                choice_empty_ocr_streak = 0;
                ctx.clock->sleep_s(0.08);
                continue;
            }
            // #224/#300 防误点敏感/功能对话选项黑名单：命中即暂停交由玩家选择。
            if (!choice_blacklist.empty() && ctx.ocr != nullptr) {
                const Rect menu_roi = dialogue_choice_menu_roi(
                    boxes, ctx.mapper->roi("dialogue_choice"), fv.width(), fv.height());
                const auto ocr_hits = detail::ocr_roi(ctx, fv, menu_roi);
                std::vector<std::string> texts;
                texts.reserve(ocr_hits.size());
                for (const auto& h : ocr_hits) {
                    if (!h.text.empty()) texts.push_back(h.text);
                }
                if (texts.empty() && choice_empty_ocr_streak < 1) {
                    // 胶囊先出、文字晚 1 帧淡入时补等 1 拍再判，防空白 OCR 误放行。
                    ++choice_empty_ocr_streak;
                    ctx.clock->sleep_s(0.08);
                    continue;
                }
                choice_empty_ocr_streak = 0;
                if (const auto blocked = match_dialogue_choice_blacklist(texts, choice_blacklist);
                    blocked.has_value()) {
                    res.reason = DialogueStopReason::PausedOnChoice;
                    res.message = "检测到敏感/功能对话选项（命中「" + *blocked + "」），已暂停自动选择等待手动操作";
                    detail::emit_warn(ctx, res.message);
                    return res;
                }
            }
            if (!rebound_guard.should_block_advance(DialogueKind::Choice, now, sig)) {
                // 未开启 pause_on_choice 且未命中黑名单时优先点击排序第一的胶囊（金色任务优先于炭黑）。
                const Point pill_pt = hit->box.center();
                (void)ctx.touch->click(pill_pt.x, pill_pt.y);
                rebound_guard.on_advanced(DialogueKind::Choice, ctx.clock->now_s(), sig);
                prev_choice_boxes.clear();
                choice_empty_ocr_streak = 0;
                ++res.taps;
            }
        } else if (hit->kind == DialogueKind::Teardrop ||
                   (hit->kind == DialogueKind::Typing && cfg.tap_while_typing)) {
            prev_choice_boxes.clear();
            choice_empty_ocr_streak = 0;
            if (!rebound_guard.should_block_advance(hit->kind, now, sig)) {
                (void)ctx.touch->click(cont_pt.x, cont_pt.y);
                rebound_guard.on_advanced(hit->kind, ctx.clock->now_s(), sig);
                ++res.taps;
            }
        } else {
            prev_choice_boxes.clear();
            choice_empty_ocr_streak = 0;
        }

        const double delay = std::max(cfg.step_delay_s,
                                      base_frame_interval_s(ActivityPhase::Dialogue));
        ctx.clock->sleep_s(delay);
    }

    res.reason = DialogueStopReason::MaxStepsReached;
    res.message = "已达到最大对话推进步数";
    return res;
}

} // namespace petit
