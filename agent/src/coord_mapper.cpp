#include "petit/coord_mapper.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <sstream>
#include <vector>

#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/resource_resolver.hpp"

namespace petit {

namespace {

std::string_view trim_view(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return s;
}

bool parse_int_strict(std::string_view s, int& out) {
    s = trim_view(s);
    if (s.empty()) {
        return false;
    }
    int val = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
    if (ec != std::errc{} || ptr != s.data() + s.size()) {
        return false;
    }
    out = val;
    return true;
}

} // namespace

CoordMapper::CoordMapper(int frame_width, int frame_height, Insets safe_insets)
    : frame_width_(std::max(1, frame_width)),
      frame_height_(std::max(1, frame_height)),
      safe_insets_(safe_insets) {
    reset_defaults();
    recompute_safe_rect();
}

void CoordMapper::reset_defaults() {
    ref_height_ = kDefaultRefHeight;
    profile_ref_height_ = kDefaultRefHeight;
    points_.clear();
    rois_.clear();
    custom_cast_stick_center_ = false;
    custom_cast_button_ = false;

    // 默认点位：18 个共享契约 v0.2 点位（基于 2026-12-07 虚拟屏 1280x720 实机测绘）+ 内部别名 blocking_dismiss。
    points_["cast_button"] = {Anchor::BottomRight, -144.0, -174.0};      // (1136, 546) 手机端主工具/抛竿大圆钮 (1044,454,184,184)
    // #712 196 点 720P/1080P 实测抛竿瞄准单指摇杆真实中心 (1132, 526) @ 720P / (1698, 789) @ 1080P。
    points_["cast_stick_center"] = {Anchor::BottomRight, -148.0, -194.0};
    points_["eat_button"] = {Anchor::BottomRight, -115.0, -463.0};       // (1165, 257) 手机端快捷食物叉勺圆钮 (1118,210,94,94)
    points_["dialogue_continue"] = {Anchor::BottomCenter, 0.0, -100.0};  // (640, 620)
    points_["tool_wheel"] = {Anchor::BottomRight, -115.0, -360.0};       // (1165, 360) 手机端右侧工具切换圆钮 (1117,312,96,96)
    points_["wheel_rod"] = {Anchor::TopRight, -242.0, 63.0};             // (1038, 63) 手机端右侧微弧工具栏「钓竿」胶囊
    points_["overeat_cancel"] = {Anchor::CenterRight, -482.0, 130.0};    // (798, 490) 手机端第 2/3 条选项胶囊区
    // v0.2 新增 12 个点位（共享契约 #19）。
    points_["joystick_center"] = {Anchor::BottomLeft, 266.0, -197.0};    // (266, 523) 手机端固定摇杆中心 (158,415,216,216)
    points_["camera_drag_center"] = {Anchor::CenterRight, -620.0, -70.0};// (660, 290) 手机端安全视角拖拽起点（避开左摇杆与右动作键）
    points_["interact_button"] = {Anchor::CenterRight, -482.0, 60.0};    // (798, 420) 手机端交互胶囊 (678,388,241,63)
    points_["jump_button"] = {Anchor::BottomRight, -288.0, -309.0};      // (992, 411) 手机端实测发光跳跃圆钮 (924,343,136,136)
    points_["sprint_button"] = {Anchor::BottomRight, -320.0, -145.0};    // (960, 575) 手机端奔跑冲刺圆钮（长按>=3s锁定常亮奔跑）
    points_["phone_button"] = {Anchor::TopLeft, 62.0, 34.0};             // (62, 34) 手机端图标内且避开展开后的关闭 X (53..107,43..95)
    points_["close_button"] = {Anchor::TopRight, -68.0, 46.0};           // (1212, 46) 手机端实测右上角关闭 X
    points_["title_start_button"] = {Anchor::BottomCenter, 0.0, -130.0}; // (640, 590)
    points_["reward_dismiss"] = {Anchor::BottomCenter, 0.0, -45.0};      // (640, 675)
    points_["rhythm_key_a"] = {Anchor::BottomCenter, -180.0, -110.0};    // (460, 610)
    points_["rhythm_key_w"] = {Anchor::BottomCenter, 0.0, -110.0};       // (640, 610)
    points_["rhythm_key_d"] = {Anchor::BottomCenter, 180.0, -110.0};     // (820, 610)
    // 内部兼容点位（与 reward_dismiss 同坐标）。
    points_["blocking_dismiss"] = {Anchor::BottomCenter, 0.0, -45.0};    // (640, 675)

    // 默认 ROI：33 个共享契约 v0.2 ROI（#5 原 17 个 + #19 新增 16 个）+ 3 个内部辅助 ROI。
    rois_["bite_search"] = {Anchor::Center, -560.0, -320.0, 1120.0, 620.0};          // (80, 40, 1120, 620)
    rois_["red_line"] = {Anchor::Center, -560.0, -260.0, 1120.0, 480.0};             // (80, 100, 1120, 480)
    rois_["fish_detect"] = {Anchor::Center, -608.0, -268.0, 1216.0, 493.0};          // (32, 92, 1216, 493)
    rois_["rod_action"] = {Anchor::BottomRight, -172.0, -416.0, 114.0, 112.0};       // (1108, 304, 114, 112) 浅米不透明持竿钮（抛竿/等咬钩时消失）
    rois_["hunger_zero"] = {Anchor::BottomRight, -202.0, -486.0, 46.0, 46.0};        // (1078, 234, 46, 46) 食物圆弧左侧体力数字
    rois_["food_slot"] = {Anchor::BottomRight, -162.0, -510.0, 94.0, 94.0};          // (1118, 210, 94, 94) 快捷食物圆钮
    rois_["low_stamina_strip"] = {Anchor::TopCenter, -55.0, 192.0, 110.0, 38.0};     // (585, 192, 110, 38) 手机实测深灰胶囊 [374,184,532,54]
    rois_["low_stamina_toast"] = {Anchor::TopCenter, -270.0, 180.0, 540.0, 62.0};    // (370, 180, 540, 62) 手机实测低体力文字胶囊区
    rois_["center_toast"] = {Anchor::TopCenter, -380.0, 110.0, 760.0, 250.0};        // (260, 110, 760, 250)
    rois_["bubble_interior"] = {Anchor::BottomCenter, -280.0, -185.0, 560.0, 145.0}; // (360, 535, 560, 145)
    rois_["bubble_quote"] = {Anchor::BottomCenter, 286.0, -240.0, 68.0, 50.0};       // (926, 480, 68, 50) 手机实测 (942,495,31,21)
    rois_["dialogue_choice"] = {Anchor::CenterRight, -610.0, -232.0, 430.0, 382.0};  // (670, 128, 430, 382) 避开右上 HUD/右下动作钮与中心吐司，覆盖手机选项条
    rois_["dialogue_dots"] = {Anchor::BottomCenter, -35.0, -58.0, 70.0, 33.0};       // (605, 662, 70, 33)
    rois_["dialogue_arrow"] = {Anchor::BottomCenter, -25.0, -38.0, 50.0, 36.0};      // (615, 682, 50, 36)
    rois_["dialogue_text"] = {Anchor::BottomCenter, -315.0, -200.0, 625.0, 145.0};   // (325, 520, 625, 145) 覆盖手机 3 行文字并集 (340,536,430,112)
    rois_["catch_toast"] = {Anchor::CenterLeft, 55.0, 20.0, 220.0, 68.0};            // (55, 380, 220, 68)
    rois_["overeat_choice"] = {Anchor::CenterRight, -630.0, -100.0, 560.0, 280.0};   // (650, 260, 560, 280)
    // v0.2 新增 16 个 ROI（共享契约 #19）。
    rois_["title_btn"] = {Anchor::BottomCenter, -160.0, -175.0, 320.0, 95.0};        // (480, 545, 320, 95)
    rois_["top_right_hud"] = {Anchor::TopRight, -450.0, 0.0, 450.0, 120.0};          // (830, 0, 450, 120) 完整覆盖星海唤舟 [858,70] 与星球建设
    rois_["phone_dock"] = {Anchor::BottomLeft, 100.0, -155.0, 470.0, 140.0};         // (100, 565, 470, 140) 兼容 PC 与手机底部 Dock
    rois_["phone_apps"] = {Anchor::TopLeft, 90.0, 140.0, 505.0, 450.0};              // (90, 140, 505, 450) 含手机端第 4 列 App (x≈518)
    rois_["center_dialog"] = {Anchor::Center, -320.0, -180.0, 640.0, 380.0};         // (320, 180, 640, 380)
    rois_["reward_prompt"] = {Anchor::BottomCenter, -220.0, -160.0, 440.0, 150.0};   // (420, 560, 440, 150)
    rois_["reward_title"] = {Anchor::TopCenter, -160.0, 110.0, 320.0, 95.0};         // (480, 110, 320, 95)
    rois_["close_x"] = {Anchor::TopRight, -130.0, 0.0, 130.0, 100.0};                // (1150, 0, 130, 100)
    rois_["catch_search"] = {Anchor::Center, -400.0, -260.0, 800.0, 460.0};          // (240, 100, 800, 460)
    rois_["pickup_prompt"] = {Anchor::CenterRight, -630.0, -120.0, 500.0, 320.0};    // (650, 240, 500, 320) 覆盖手机交互胶囊 (678,388,241,63)
    rois_["item_tag"] = {Anchor::Center, -320.0, -210.0, 640.0, 410.0};              // (320, 150, 640, 410)
    rois_["jump_prompt"] = {Anchor::BottomRight, -356.0, -377.0, 136.0, 136.0};      // (924, 343, 136, 136) 手机端金色双环跳跃按钮框
    rois_["cook_skip"] = {Anchor::TopRight, -200.0, 10.0, 180.0, 80.0};              // (1080, 10, 180, 80)
    rois_["rhythm_banner"] = {Anchor::TopCenter, -140.0, 176.0, 280.0, 58.0};        // (500, 176, 280, 58)
    rois_["rhythm_host"] = {Anchor::Center, -70.0, -30.0, 140.0, 180.0};             // (570, 330, 140, 180)
    rois_["beacon_search"] = {Anchor::Center, -620.0, -320.0, 1240.0, 610.0};        // (20, 40, 1240, 610)
    // 内部辅助 ROI。
    rois_["dialogue_dots_geom"] = {Anchor::BottomCenter, -30.0, -54.0, 62.0, 22.0};  // (610, 666, 62, 22)
    rois_["blocking_prompt"] = {Anchor::BottomCenter, -280.0, -100.0, 560.0, 95.0};  // (360, 620, 560, 95)
    rois_["blocking_modal"] = {Anchor::Center, -360.0, -220.0, 720.0, 420.0};        // (280, 140, 720, 420)
}

void CoordMapper::update_frame_geometry(int frame_width, int frame_height, Insets safe_insets) {
    frame_width_ = std::max(1, frame_width);
    frame_height_ = std::max(1, frame_height);
    safe_insets_ = safe_insets;
    recompute_safe_rect();
}

void CoordMapper::recompute_safe_rect() {
    const int left = std::clamp(safe_insets_.left, 0, frame_width_ - 1);
    const int top = std::clamp(safe_insets_.top, 0, frame_height_ - 1);
    const int right = std::clamp(safe_insets_.right, 0, std::max(0, frame_width_ - left - 1));
    const int bottom = std::clamp(safe_insets_.bottom, 0, std::max(0, frame_height_ - top - 1));
    const int sw = std::max(1, frame_width_ - left - right);
    const int sh = std::max(1, frame_height_ - top - bottom);
    safe_rect_ = {left, top, sw, sh};
    const double rh = (ref_height_ > 1.0) ? ref_height_ : kDefaultRefHeight;
    scale_ = static_cast<double>(sh) / rh;
}

std::pair<double, double> CoordMapper::anchor_origin(Anchor anchor) const {
    const double lx = static_cast<double>(safe_rect_.x);
    const double cx = static_cast<double>(safe_rect_.x) + static_cast<double>(safe_rect_.w) * 0.5;
    const double rx = static_cast<double>(safe_rect_.right());
    const double ty = static_cast<double>(safe_rect_.y);
    const double cy = static_cast<double>(safe_rect_.y) + static_cast<double>(safe_rect_.h) * 0.5;
    const double by = static_cast<double>(safe_rect_.bottom());

    switch (anchor) {
    case Anchor::TopLeft: return {lx, ty};
    case Anchor::TopCenter: return {cx, ty};
    case Anchor::TopRight: return {rx, ty};
    case Anchor::CenterLeft: return {lx, cy};
    case Anchor::Center: return {cx, cy};
    case Anchor::CenterRight: return {rx, cy};
    case Anchor::BottomLeft: return {lx, by};
    case Anchor::BottomCenter: return {cx, by};
    case Anchor::BottomRight: return {rx, by};
    }
    return {cx, cy};
}

Result<Insets> CoordMapper::parse_safe_insets(std::string_view text) {
    text = trim_view(text);
    if (text.empty()) {
        return Result<Insets>::success(Insets{});
    }
    int vals[4] = {0, 0, 0, 0};
    std::size_t start = 0;
    for (int i = 0; i < 4; ++i) {
        const std::size_t comma = (i < 3) ? text.find(',', start) : std::string_view::npos;
        if (i < 3 && comma == std::string_view::npos) {
            return Result<Insets>::failure("PETIT_SAFE_INSETS 字段不足 4 项: " + std::string(text));
        }
        const std::string_view part = (i < 3) ? text.substr(start, comma - start) : text.substr(start);
        if (!parse_int_strict(part, vals[i]) || vals[i] < 0) {
            return Result<Insets>::failure("PETIT_SAFE_INSETS 包含非法非负整数: " + std::string(part));
        }
        start = (comma == std::string_view::npos) ? text.size() : (comma + 1);
    }
    return Result<Insets>::success(Insets{vals[0], vals[1], vals[2], vals[3]});
}

Insets CoordMapper::scale_safe_insets(Insets raw, int frame_width, int frame_height, int ref_short_side) {
    if (ref_short_side <= 0 || frame_width <= 0 || frame_height <= 0) {
        return raw;
    }
    const int frame_short = std::min(frame_width, frame_height);
    if (frame_short <= 0 || frame_short == ref_short_side) {
        return raw;
    }
    const double ratio = static_cast<double>(frame_short) / static_cast<double>(ref_short_side);
    auto scale_edge = [ratio](int edge) -> int {
        if (edge <= 0) return 0;
        return std::max(0, static_cast<int>(std::lround(static_cast<double>(edge) * ratio)));
    };
    return Insets{
        scale_edge(raw.left),
        scale_edge(raw.top),
        scale_edge(raw.right),
        scale_edge(raw.bottom),
    };
}

bool CoordMapper::has_visible_central_content(const ImageView& frame_bgr) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return false;
    }
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    if (fw < 16 || fh < 16) {
        return false;
    }
    // 采样中央核心区 x∈[25%..75%], y∈[18%..82%]（恒落在真实画面内，天然避开任何合法左右黑边与上下条）。
    const int x0 = std::clamp(fw * 25 / 100, 0, fw - 1);
    const int x1 = std::clamp(fw * 75 / 100, x0 + 1, fw);
    const int y0 = std::clamp(fh * 18 / 100, 0, fh - 1);
    const int y1 = std::clamp(fh * 82 / 100, y0 + 1, fh);
    const int x_step = std::max(1, (x1 - x0) / 24);
    const int y_step = std::max(1, (y1 - y0) / 16);
    const int ch = frame_bgr.channels();
    int total = 0;
    int visible = 0;
    for (int y = y0; y < y1; y += y_step) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = x0; x < x1; x += x_step) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            const std::uint8_t mx = std::max({p[0], p[1], p[2]});
            if (mx > 24u) {
                ++visible;
            }
            ++total;
        }
    }
    return total > 0 && (visible * 100 >= total * 5);
}

Insets CoordMapper::detect_pillarbox_insets(const ImageView& frame_bgr, Insets base) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return base;
    }
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    if (fw < 36 || fh < 36) {
        return base;
    }
    const double aspect = static_cast<double>(fw) / static_cast<double>(fh);
    const bool is_ultrawide_landscape = (fw >= 64 && aspect > 1.80);
    // 竖屏内嵌横屏（如前台 720x1584 / 720x1280 尚未旋屏时的上下黑边 letterbox）同样需要剥离纯黑上下边。
    const bool is_portrait_container = (fh >= 64 && static_cast<double>(fh) / static_cast<double>(fw) >= 1.20);
    if (!is_ultrawide_landscape && !is_portrait_container) {
        return base;
    }
    // 全黑/近黑启动幕或虚拟屏 blankIfVacant 刷黑帧绝不能当黑边处理，必须原样保留 base 安全区。
    if (!has_visible_central_content(frame_bgr)) {
        return base;
    }

    const int ch = frame_bgr.channels();
    if (is_portrait_container) {
        const int min_content_h = std::max(36, static_cast<int>(std::lround(static_cast<double>(fw) * 0.40)));
        if (fh <= min_content_h + 16) {
            return base;
        }
        const int max_bar = std::max(0, fh - min_content_h);
        // 采样 x∈[14%..86%]，避开左右侧曲面/悬浮贴边控件。
        const int x0 = std::clamp(fw * 14 / 100, 0, fw - 1);
        const int x1 = std::clamp(fw * 86 / 100, x0 + 1, fw);
        const int x_step = std::max(1, (x1 - x0) / 96);
        std::vector<std::uint8_t> row_max;
        row_max.reserve(static_cast<std::size_t>((x1 - x0) / x_step + 2));

        auto is_black_letterbox_row = [&](int y) -> bool {
            row_max.clear();
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = x0; x < x1; x += x_step) {
                const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
                row_max.push_back(std::max({p[0], p[1], p[2]}));
            }
            if (row_max.empty()) return false;
            const std::size_t idx95 = std::min(row_max.size() - 1u, (row_max.size() * 95u) / 100u);
            std::nth_element(row_max.begin(), row_max.begin() + static_cast<std::ptrdiff_t>(idx95), row_max.end());
            return row_max[idx95] <= 16u;
        };

        int det_top = 0;
        while (det_top < max_bar && is_black_letterbox_row(det_top)) {
            ++det_top;
        }
        int det_bottom = 0;
        while (det_bottom < max_bar - det_top && is_black_letterbox_row(fh - 1 - det_bottom)) {
            ++det_bottom;
        }
        if (det_top < 8 && det_bottom < 8) {
            return base;
        }
        const int eff_top = std::max(base.top, det_top);
        const int eff_bottom = std::max(base.bottom, det_bottom);
        const int eff_w = std::max(1, fw - base.left - base.right);
        const int eff_h = fh - eff_top - eff_bottom;
        if (eff_h < min_content_h) {
            return base;
        }
        // 仅当裁剪后内容区明确呈横屏视口（宽/高 ∈ [1.15, 2.50]）时才认定为竖屏内嵌横屏，
        // 避免把仅含顶部状态栏/底部导航栏黑条的普通竖屏界面误判为 letterbox。
        const double content_aspect = static_cast<double>(eff_w) / static_cast<double>(eff_h);
        if (content_aspect < 1.15 || content_aspect > 2.50) {
            return base;
        }
        return Insets{base.left, eff_top, base.right, eff_bottom};
    }

    const int target_16_9_w = static_cast<int>(std::lround(static_cast<double>(fh) * (16.0 / 9.0)));
    const int max_bar = std::clamp((fw - target_16_9_w) / 2 + 24, 0, fw / 3);
    if (max_bar < 8) {
        return base;
    }

    // 采样 y∈[14%..86%]，自动跳过右上角虚拟屏悬浮关闭 ×（如 1600x720 下 (1536,61)）与顶部性能条。
    const int y0 = std::clamp(fh * 14 / 100, 0, fh - 1);
    const int y1 = std::clamp(fh * 86 / 100, y0 + 1, fh);
    const int y_step = std::max(1, (y1 - y0) / 96);
    std::vector<std::uint8_t> col_max;
    col_max.reserve(static_cast<std::size_t>((y1 - y0) / y_step + 2));

    auto is_black_pillar_col = [&](int x) -> bool {
        col_max.clear();
        for (int y = y0; y < y1; y += y_step) {
            const std::uint8_t* p = frame_bgr.row(y) + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            col_max.push_back(std::max({p[0], p[1], p[2]}));
        }
        if (col_max.empty()) return false;
        const std::size_t idx95 = std::min(col_max.size() - 1u, (col_max.size() * 95u) / 100u);
        std::nth_element(col_max.begin(), col_max.begin() + static_cast<std::ptrdiff_t>(idx95), col_max.end());
        return col_max[idx95] <= 16u;
    };

    int det_left = 0;
    while (det_left < max_bar && is_black_pillar_col(det_left)) {
        ++det_left;
    }
    int det_right = 0;
    while (det_right < max_bar && is_black_pillar_col(fw - 1 - det_right)) {
        ++det_right;
    }
    if (det_left < 8 && det_right < 8) {
        return base;
    }
    const int eff_left = std::max(base.left, det_left);
    const int eff_right = std::max(base.right, det_right);
    if (fw - eff_left - eff_right < static_cast<int>(std::lround(static_cast<double>(fh) * 1.50))) {
        return base;
    }
    return Insets{eff_left, base.top, eff_right, base.bottom};
}

std::optional<Anchor> CoordMapper::parse_anchor(std::string_view name) {
    if (name == "top_left") return Anchor::TopLeft;
    if (name == "top_center") return Anchor::TopCenter;
    if (name == "top_right") return Anchor::TopRight;
    if (name == "center_left") return Anchor::CenterLeft;
    if (name == "center") return Anchor::Center;
    if (name == "center_right") return Anchor::CenterRight;
    if (name == "bottom_left") return Anchor::BottomLeft;
    if (name == "bottom_center") return Anchor::BottomCenter;
    if (name == "bottom_right") return Anchor::BottomRight;
    return std::nullopt;
}

const char* CoordMapper::anchor_to_string(Anchor anchor) {
    switch (anchor) {
    case Anchor::TopLeft: return "top_left";
    case Anchor::TopCenter: return "top_center";
    case Anchor::TopRight: return "top_right";
    case Anchor::CenterLeft: return "center_left";
    case Anchor::Center: return "center";
    case Anchor::CenterRight: return "center_right";
    case Anchor::BottomLeft: return "bottom_left";
    case Anchor::BottomCenter: return "bottom_center";
    case Anchor::BottomRight: return "bottom_right";
    }
    return "center";
}

double CoordMapper::vertical_scale() const {
    const double denom = 1280.0 * static_cast<double>(std::max(1, safe_rect_.h));
    const double raw = (kDefaultRefHeight * static_cast<double>(safe_rect_.w)) / denom;
    // Unity MatchHeight 仅在画面窄于 16:9（如 16:10 / 4:3）时压缩底部 UI 高度，16:9 及超宽屏手机保持 1.0。
    if (!std::isfinite(raw) || raw >= 1.0 - 1e-4) {
        return 1.0;
    }
    return std::clamp(raw, 0.5, 1.0);
}

Rect CoordMapper::scale_bottom_anchored_roi(const Rect& roi,
                                            int bottom_edge_y,
                                            int frame_h,
                                            double vertical_scale,
                                            int pad_y) {
    if (roi.empty()) {
        return roi;
    }
    const int pad = std::max(0, pad_y);
    const double v_in = std::isfinite(vertical_scale) ? vertical_scale : 1.0;
    if (std::abs(v_in - 1.0) < 1e-6 && pad == 0) {
        return roi;
    }
    if (frame_h <= 0) {
        return {};
    }
    const double v = std::clamp(v_in, 0.5, 1.5);
    const double by = static_cast<double>(bottom_edge_y);
    const int y0 = std::clamp(
        static_cast<int>(std::lround(by - (by - static_cast<double>(roi.y)) * v)) - pad,
        0,
        std::max(0, frame_h - 1));
    const int y1 = std::clamp(
        static_cast<int>(std::lround(by - (by - static_cast<double>(roi.bottom())) * v)) + pad,
        y0 + 1,
        std::max(1, frame_h));
    return {roi.x, y0, roi.w, y1 - y0};
}

Result<bool> CoordMapper::apply_profile_json(std::string_view json_text) {
    auto parsed = parse_json(json_text);
    if (!parsed.ok()) {
        return Result<bool>::failure("解析校准 profile JSON 失败: " + parsed.error);
    }
    const JsonValue& root = parsed.value;
    if (!root.is_object()) {
        return Result<bool>::failure("校准 profile 根节点必须为 JSON 对象");
    }

    // 在副本上完成全部解析与校验，成功后再原子提交，避免半残 JSON 污染 profile_ref_height_/points_/rois_。
    CoordMapper candidate = *this;

    // 内部统一保持 ref_height_=720.0（即 mapper.scale() = safe_rect_.h / 720.0，1080p 下恒为 1.5），
    // 使全仓所有 *_720 * mapper.scale() 物理与视觉阈值严格线性放大；若加载了 1080p 等高分 profile，
    // 按 720.0 / file_ref_h 将其点位与 ROI 精确折算进 720p 归一化表，在目标分辨率下逐像素无损还原。
    double file_ref_h = kDefaultRefHeight;
    if (const auto* rh = root.find("refHeight"); rh != nullptr && rh->is_number() && rh->as_double() > 1.0) {
        file_ref_h = rh->as_double();
        candidate.profile_ref_height_ = file_ref_h;
    } else if (const auto* rh2 = root.find("ref_height");
               rh2 != nullptr && rh2->is_number() && rh2->as_double() > 1.0) {
        file_ref_h = rh2->as_double();
        candidate.profile_ref_height_ = file_ref_h;
    }
    const double norm = kDefaultRefHeight / file_ref_h;

    if (const auto* pts = root.find("points"); pts != nullptr) {
        if (!pts->is_object()) {
            return Result<bool>::failure("profile.points 必须为对象");
        }
        for (const auto& [slot, item] : pts->as_object()) {
            if (!item.is_object()) {
                return Result<bool>::failure("profile.points." + slot + " 必须为对象");
            }
            const auto* anc_v = item.find("anchor");
            const auto* dx_v = item.find("dx");
            const auto* dy_v = item.find("dy");
            if (!anc_v || !anc_v->is_string() || !dx_v || !dx_v->is_number() || !dy_v || !dy_v->is_number()) {
                return Result<bool>::failure("profile.points." + slot + " 缺少 anchor/dx/dy 字段");
            }
            const auto anc = parse_anchor(anc_v->as_string());
            if (!anc.has_value()) {
                return Result<bool>::failure("profile.points." + slot + " 未知 anchor: " + anc_v->as_string());
            }
            const PointSpec spec{*anc, dx_v->as_double() * norm, dy_v->as_double() * norm};
            candidate.points_[slot] = spec;
            if (slot == "cast_stick_center") {
                candidate.custom_cast_stick_center_ = true;
            } else if (slot == "cast_button") {
                const bool is_legacy_preset =
                    (spec.anchor == Anchor::BottomRight) &&
                    (std::abs(spec.dx - (-144.0)) <= 1.5) &&
                    (std::abs(spec.dy - (-174.0)) <= 1.5);
                if (!is_legacy_preset) {
                    candidate.custom_cast_button_ = true;
                }
            }
        }
    }

    if (const auto* rs = root.find("rois"); rs != nullptr) {
        if (!rs->is_object()) {
            return Result<bool>::failure("profile.rois 必须为对象");
        }
        for (const auto& [slot, item] : rs->as_object()) {
            if (!item.is_object()) {
                return Result<bool>::failure("profile.rois." + slot + " 必须为对象");
            }
            const auto* anc_v = item.find("anchor");
            const auto* xv = item.find("x");
            const auto* yv = item.find("y");
            const auto* wv = item.find("w");
            const auto* hv = item.find("h");
            if (!anc_v || !anc_v->is_string() || !xv || !xv->is_number() || !yv || !yv->is_number() ||
                !wv || !wv->is_number() || !hv || !hv->is_number()) {
                return Result<bool>::failure("profile.rois." + slot + " 缺少 anchor/x/y/w/h 字段");
            }
            const auto anc = parse_anchor(anc_v->as_string());
            if (!anc.has_value()) {
                return Result<bool>::failure("profile.rois." + slot + " 未知 anchor: " + anc_v->as_string());
            }
            const RoiSpec spec{
                *anc,
                xv->as_double() * norm,
                yv->as_double() * norm,
                wv->as_double() * norm,
                hv->as_double() * norm,
            };
            // 旧版默认 preset 中 dialogue_choice 跨入右上 HUD/右下动作钮，top_right_hud 左界截断「星海唤舟」；
            // 仅当完全匹配遗留默认槽位值时保留新版安全默认值，用户显式自定义校准仍正常覆盖。
            const bool is_legacy_dialogue_choice =
                (slot == "dialogue_choice") &&
                (spec.anchor == Anchor::CenterRight) &&
                (std::abs(spec.x - (-630.0)) <= 1.5) &&
                (std::abs(spec.y - (-280.0)) <= 1.5) &&
                (std::abs(spec.w - 560.0) <= 1.5) &&
                (std::abs(spec.h - 500.0) <= 1.5);
            const bool is_legacy_top_right_hud =
                (slot == "top_right_hud") &&
                (spec.anchor == Anchor::TopRight) &&
                (std::abs(spec.x - (-420.0)) <= 1.5) &&
                (std::abs(spec.y - 0.0) <= 1.5) &&
                (std::abs(spec.w - 420.0) <= 1.5) &&
                (std::abs(spec.h - 120.0) <= 1.5);
            if (!is_legacy_dialogue_choice && !is_legacy_top_right_hud) {
                candidate.rois_[slot] = spec;
            }
        }
    }

    *this = std::move(candidate);
    return Result<bool>::success(true);
}

Result<bool> CoordMapper::apply_profile_file(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return Result<bool>::failure("无法打开校准 profile: " + path.string());
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    auto res = apply_profile_json(oss.str());
    if (!res.ok()) {
        return Result<bool>::failure(res.error + " (" + path.string() + ")");
    }
    return res;
}

Result<std::vector<std::filesystem::path>> CoordMapper::load_profiles(const ResourceResolver& resolver) {
    std::vector<std::filesystem::path> loaded;
    const auto candidates = resolver.profile_layer_paths(frame_width_, frame_height_);
    for (const auto& path : candidates) {
        auto res = apply_profile_file(path);
        if (!res.ok()) {
            return Result<std::vector<std::filesystem::path>>::failure(res.error);
        }
        loaded.push_back(path);
    }
    return Result<std::vector<std::filesystem::path>>::success(std::move(loaded));
}

Point CoordMapper::map_point(const PointSpec& spec) const {
    const auto [ax, ay] = anchor_origin(spec.anchor);
    const int px = static_cast<int>(std::lround(ax + spec.dx * scale_));
    const int py = static_cast<int>(std::lround(ay + spec.dy * scale_));
    return {
        std::clamp(px, 0, frame_width_),
        std::clamp(py, 0, frame_height_),
    };
}

Rect CoordMapper::map_roi(const RoiSpec& spec) const {
    const auto [ax, ay] = anchor_origin(spec.anchor);
    const int x = static_cast<int>(std::lround(ax + spec.x * scale_));
    const int y = static_cast<int>(std::lround(ay + spec.y * scale_));
    const int w = static_cast<int>(std::lround(spec.w * scale_));
    const int h = static_cast<int>(std::lround(spec.h * scale_));
    return Rect{x, y, w, h}.clamped(frame_width_, frame_height_);
}

Point CoordMapper::point(std::string_view slot) const {
    const auto it = points_.find(slot);
    if (it == points_.end()) {
        return {};
    }
    return map_point(it->second);
}

Point CoordMapper::cast_stick_center() const {
    if (custom_cast_stick_center_) {
        return point("cast_stick_center");
    }
    if (custom_cast_button_) {
        return point("cast_button");
    }
    return point("cast_stick_center");
}

Point CoordMapper::bottom_anchored_point(std::string_view slot) const {
    const auto it = points_.find(slot);
    if (it == points_.end()) {
        return {};
    }
    const PointSpec& spec = it->second;
    const Point base = map_point(spec);
    const double v = vertical_scale();
    if (std::abs(v - 1.0) < 1e-6) {
        return base;
    }
    const bool is_bottom_anchor =
        (spec.anchor == Anchor::BottomLeft || spec.anchor == Anchor::BottomCenter ||
         spec.anchor == Anchor::BottomRight);
    if (!is_bottom_anchor) {
        return base;
    }
    const double by = static_cast<double>(safe_rect_.bottom());
    const int scaled_y = static_cast<int>(std::lround(by - (by - static_cast<double>(base.y)) * v));
    return {
        base.x,
        std::clamp(scaled_y, 0, frame_height_),
    };
}

Rect CoordMapper::roi(std::string_view slot) const {
    const auto it = rois_.find(slot);
    if (it == rois_.end()) {
        return {};
    }
    return map_roi(it->second);
}

Rect CoordMapper::bottom_anchored_roi(std::string_view slot, int pad_y_720) const {
    const Rect base = roi(slot);
    if (base.empty()) {
        return base;
    }
    const double v = vertical_scale();
    // 16:9 及超宽屏直接返回原精确 ROI，避免额外 pad 破坏既有契约。
    if (std::abs(v - 1.0) < 1e-6) {
        return base;
    }
    const int pad_px = (pad_y_720 > 0)
                           ? std::max(1, static_cast<int>(std::lround(static_cast<double>(pad_y_720) * scale_)))
                           : 0;
    return scale_bottom_anchored_roi(base, safe_rect_.bottom(), frame_height_, v, pad_px);
}

bool CoordMapper::has_point(std::string_view slot) const {
    return points_.find(slot) != points_.end();
}

bool CoordMapper::has_roi(std::string_view slot) const {
    return rois_.find(slot) != rois_.end();
}

void CoordMapper::set_point_spec(std::string slot, PointSpec spec) {
    if (slot == "cast_stick_center") {
        custom_cast_stick_center_ = true;
    } else if (slot == "cast_button") {
        const bool is_legacy_preset =
            (spec.anchor == Anchor::BottomRight) &&
            (std::abs(spec.dx - (-144.0)) <= 1.5) &&
            (std::abs(spec.dy - (-174.0)) <= 1.5);
        custom_cast_button_ = !is_legacy_preset;
    }
    points_.insert_or_assign(std::move(slot), spec);
}

void CoordMapper::set_roi_spec(std::string slot, RoiSpec spec) {
    rois_.insert_or_assign(std::move(slot), spec);
}

bool ViewportGeometrySettler::observe_frame(const ImageView& frame_bgr,
                                            CoordMapper& mapper,
                                            bool* out_size_changed,
                                            bool* out_scale_changed) {
    if (out_size_changed != nullptr) *out_size_changed = false;
    if (out_scale_changed != nullptr) *out_scale_changed = false;
    if (frame_bgr.empty() || frame_bgr.width() <= 0 || frame_bgr.height() <= 0) {
        return false;
    }
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    const bool size_changed = (mapper.frame_width() != fw || mapper.frame_height() != fh);
    const bool is_portrait = (fh > fw);

    // 帧宽高或横竖屏方向发生变化（例如竖屏启动页旋转进入横屏游戏）时，必须立即解除旧定标锁定并重定标。
    if (size_changed) {
        settled = false;
    }

    const bool visible = CoordMapper::has_visible_central_content(frame_bgr);
    const Insets scaled = CoordMapper::scale_safe_insets(base_safe_insets, fw, fh, ref_short_side);
    const Insets eff = visible ? CoordMapper::detect_pillarbox_insets(frame_bgr, scaled) : scaled;

    // 已稳定且尺寸未变时：忽略全黑过场与细微边缘波动；仅当内容区黑边发生显著跃迁（>=24px）时触发重定标。
    if (settled && !size_changed) {
        if (!visible) {
            return false;
        }
        const Insets cur = mapper.safe_insets();
        const int max_delta = std::max({
            std::abs(eff.left - cur.left),
            std::abs(eff.top - cur.top),
            std::abs(eff.right - cur.right),
            std::abs(eff.bottom - cur.bottom),
        });
        if (max_delta < 24) {
            return false;
        }
    }

    // 仅在横屏有效可见帧到达后才锁定 settled；竖屏首帧保持未锁定，防止旋转进横屏前提前注销帧观察器。
    if (visible && !is_portrait) {
        settled = true;
    }

    const bool insets_changed = !(mapper.safe_insets() == eff);
    if (!size_changed && !insets_changed) {
        return false;
    }
    const double prev_scale = mapper.scale();
    mapper.update_frame_geometry(fw, fh, eff);
    const bool scale_changed = std::abs(mapper.scale() - prev_scale) > 1e-6;
    if (out_size_changed != nullptr) *out_size_changed = size_changed;
    if (out_scale_changed != nullptr) *out_scale_changed = scale_changed;
    return true;
}

} // namespace petit
