#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>

#include "petit/nav/white_line_navigator.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                                  \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::cerr << "[FAIL] " << __LINE__ << ": " << (msg) << "\n";                  \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

struct LightingProfile {
    const char* name;
    double scale_b;
    double scale_g;
    double scale_r;
};

// 生成含「草地 + 暗棕路缘 + 白线 + 路边花丛」的四时段合成场景（720P 缩略 480x270）
petit::Image make_flower_bed_scene(const LightingProfile& lp, int shift_y = 0) {
    constexpr int w = 480;
    constexpr int h = 270;
    petit::Image img(w, h, 3, 0);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < w; ++x) {
            // 基准白天草地 BGR=(82, 148, 72) + 轻微棋盘纹理供 VO 特征匹配
            const int tex = (((x + y + shift_y) / 12) % 2 == 0) ? 6 : -6;
            double b = 82.0 + tex;
            double g = 148.0 + tex;
            double r = 72.0 + tex;

            // 竖直道路中心 x=240：路缘带宽 ±12px，白线芯 ±3px
            const int dx = std::abs(x - 240);
            if (y >= 45 && y <= 245) {
                if (dx <= 3) {
                    b = 235.0; g = 238.0; r = 240.0;
                } else if (dx <= 12) {
                    b = 70.0; g = 82.0; r = 98.0;
                }
            }
            // 两侧彩色花丛干扰（x=212, x=268）
            if (((x - 212) * (x - 212) + ((y + shift_y) % 24 - 12) * ((y + shift_y) % 24 - 12)) <= 20) {
                b = 210.0; g = 110.0; r = 195.0; // 紫花
            }
            if (((x - 268) * (x - 268) + ((y + shift_y) % 24 - 12) * ((y + shift_y) % 24 - 12)) <= 20) {
                b = 85.0; g = 220.0; r = 235.0; // 黄花
            }

            row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(b * lp.scale_b)), 0, 255));
            row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(g * lp.scale_g)), 0, 255));
            row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(r * lp.scale_r)), 0, 255));
        }
    }
    return img;
}

void test_all_four_time_of_day_ridge_detection() {
    const LightingProfile profiles[4] = {
        {"早晨(暖金)", 0.78, 0.96, 1.12},
        {"白天(标准)", 1.00, 1.00, 1.00},
        {"黄昏(橙红)", 0.62, 0.78, 1.15},
        {"晚上(冷蓝)", 0.68, 0.50, 0.42},
    };

    for (const auto& lp : profiles) {
        const auto img = make_flower_bed_scene(lp);
        const auto mask = petit::nav::extract_adaptive_white_line_ridge(img.view());
        CHECK(!mask.empty(), std::string(lp.name) + ": ridge mask should not be empty");

        int on_line = 0;
        int off_line = 0;
        for (int y = 55; y <= 235; ++y) {
            const std::uint8_t* row = mask.row(y);
            for (int x = 180; x <= 300; ++x) {
                if (row[x] == 0) continue;
                if (std::abs(x - 240) <= 5) {
                    ++on_line;
                } else {
                    ++off_line;
                }
            }
        }
        CHECK(on_line >= 400, std::string(lp.name) + ": white line recall too low (" + std::to_string(on_line) + ")");
        CHECK(off_line * 4 <= on_line, std::string(lp.name) + ": flower false positives too high (" + std::to_string(off_line) + " vs " + std::to_string(on_line) + ")");
    }
}

void test_sliding_window_stall_guard_night_and_day() {
    const LightingProfile night{"晚上(冷蓝)", 0.68, 0.50, 0.42};
    petit::nav::StallGuardConfig cfg{};
    cfg.min_window_s = 1.5;
    cfg.stall_confirm_s = 2.0;
    cfg.min_disp_px_720 = 4.0;
    cfg.max_recovery_attempts = 1;

    petit::nav::SlidingWindowStallGuard guard(cfg);
    const auto f0 = make_flower_bed_scene(night, 0);
    const auto f_moved = make_flower_bed_scene(night, 18);

    // 1. 夜晚持续移动不应误报受阻
    CHECK(guard.update(f0.view(), 0.0, 1.0) == petit::nav::StallCheckResult::Ok, "t=0 anchor");
    CHECK(guard.update(f_moved.view(), 1.6, 1.0) == petit::nav::StallCheckResult::Ok, "night moving should stay Ok");

    // 2. 真静止超过 stall_confirm_s 先触发 NeedRecovery，再触发 ConfirmedStalled
    guard.reset();
    CHECK(guard.update(f0.view(), 10.0, 1.0) == petit::nav::StallCheckResult::Ok, "reset anchor");
    CHECK(guard.update(f0.view(), 11.6, 1.0) == petit::nav::StallCheckResult::Ok, "before confirm");
    CHECK(guard.update(f0.view(), 12.2, 1.0) == petit::nav::StallCheckResult::NeedRecovery, "first stall triggers recovery");
    CHECK(guard.update(f0.view(), 14.5, 1.0) == petit::nav::StallCheckResult::ConfirmedStalled, "second stall confirms");
}

} // namespace

int main() {
    test_all_four_time_of_day_ridge_detection();
    test_sliding_window_stall_guard_night_and_day();
    if (g_failures == 0) {
        std::cout << "test_white_line_navigator passed!\n";
        return 0;
    }
    return 1;
}
