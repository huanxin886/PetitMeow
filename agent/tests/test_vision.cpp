#include "test_framework.hpp"

#include <cmath>
#include <memory>
#include <vector>

#include "petit/bite_detector.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/food_vision.hpp"
#include "petit/illuminant.hpp"
#include "petit/image.hpp"
#include "petit/perception/onnx/fish_fusion.hpp"
#include "petit/redline_detector.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"

namespace {

// 构造带高对比结构纹理的 21x22 金色鱼钩合成模板，确保 0.5x 下采样后仍有强相关性。
petit::Image make_synthetic_bite_icon(double brightness_scale = 1.0) {
    petit::Image tpl(21, 22, 3);
    auto sc = [&](int v) -> std::uint8_t {
        return static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(v * brightness_scale)), 0, 255));
    };
    // 暗褐色描边圆底 + 亮金高光鱼钩轮廓。
    tpl.fill_bgr(sc(30), sc(45), sc(60));
    for (int y = 2; y < 20; ++y) {
        for (int x = 2; x < 19; ++x) {
            const int dx = x - 10;
            const int dy = y - 11;
            const int r2 = dx * dx + dy * dy;
            if (r2 <= 64 && r2 >= 16) {
                tpl.set_bgr(x, y, sc(30), sc(200), sc(252)); // 亮金环
            } else if (r2 < 16) {
                tpl.set_bgr(x, y, sc(20), sc(30), sc(45));   // 深色中心孔
            }
        }
    }
    // 顶部感叹号竖杠 + 内部亮白高光，消除旋转对称。
    tpl.fill_rect_bgr({8, 3, 5, 9}, sc(80), sc(230), sc(255));
    tpl.fill_rect_bgr({9, 14, 3, 3}, sc(15), sc(20), sc(30));
    return tpl;
}

void blit_bgr(petit::Image& dst, const petit::Image& src, int ox, int oy) {
    for (int y = 0; y < src.height(); ++y) {
        for (int x = 0; x < src.width(); ++x) {
            const std::uint8_t* p = src.ptr(x, y);
            dst.set_bgr(ox + x, oy + y, p[0], p[1], p[2]);
        }
    }
}

void draw_line_bgr(petit::Image& img, int x1, int y1, int x2, int y2, int half_thick,
                   std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    const int steps = std::max(std::abs(x2 - x1), std::abs(y2 - y1)) * 2 + 1;
    for (int i = 0; i <= steps; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(steps);
        const int cx = static_cast<int>(std::lround(x1 + (x2 - x1) * t));
        const int cy = static_cast<int>(std::lround(y1 + (y2 - y1) * t));
        for (int dy = -half_thick; dy <= half_thick; ++dy) {
            for (int dx = -half_thick; dx <= half_thick; ++dx) {
                img.set_bgr(cx + dx, cy + dy, b, g, r);
            }
        }
    }
}

class MockFishEngine final : public petit::IFishInferenceEngine {
public:
    petit::RawYoloTensor output;
    bool loaded = true;

    bool is_loaded() const override { return loaded; }
    petit::Result<petit::RawYoloTensor> run(const std::vector<float>& /*in*/, int /*w*/, int /*h*/) override {
        return petit::Result<petit::RawYoloTensor>::success(output);
    }
};

} // namespace

PETIT_TEST(IlluminantSunnyNoonSandSunsetAndCache) {
    // 晴天中性/青蓝海面：非强日落。
    petit::Image sunny(320, 180, 3);
    sunny.fill_bgr(190, 170, 120);
    const auto est_sunny = petit::estimate_scene_illuminant(sunny.view());
    EXPECT_FALSE(est_sunny.is_strong_sunset);

    // 正午金沙：R/B >= 1.5 且 R-B >= 42，但 G 也很高 (R-G=25, R/G=1.14) -> 不能误判为强日落。
    petit::Image noon_sand(320, 180, 3);
    noon_sand.fill_bgr(110, 185, 210);
    const auto est_sand = petit::estimate_scene_illuminant(noon_sand.view());
    EXPECT_FALSE(est_sand.is_strong_sunset);

    // 真·橘红强日落 (R=220, G=140, B=85 -> R/B=2.59, R-B=135, R-G=80)。
    petit::Image sunset(320, 180, 3);
    sunset.fill_bgr(85, 140, 220);
    const auto est_sunset = petit::estimate_scene_illuminant(sunset.view());
    EXPECT_TRUE(est_sunset.is_strong_sunset);
    EXPECT_EQ(est_sunset.cast, petit::IlluminantCast::WarmSunset);

    // 2.0s 缓存行为验证。
    petit::IlluminantCache cache(2.0);
    const auto& c1 = cache.get(sunny.view(), 10.0);
    EXPECT_FALSE(c1.is_strong_sunset);
    EXPECT_EQ(cache.compute_count(), 1);
    const auto& c2 = cache.get(sunset.view(), 11.5); // 未到 2.0s，返回缓存
    EXPECT_FALSE(c2.is_strong_sunset);
    EXPECT_EQ(cache.compute_count(), 1);
    const auto& c3 = cache.get(sunset.view(), 12.1); // 超过 2.0s，重新计算
    EXPECT_TRUE(c3.is_strong_sunset);
    EXPECT_EQ(cache.compute_count(), 2);
}

PETIT_TEST(BiteDetectorBrightDimAndFullBeachNoFullResFallback) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image tpl = make_synthetic_bite_icon(1.0);
    petit::BiteDetector det;
    EXPECT_TRUE(det.set_template(tpl, 1.0));

    // 1. 常规青蓝海面 + 亮金咬钩图标。
    petit::Image sea(1280, 720, 3);
    sea.fill_bgr(160, 120, 50);
    blit_bgr(sea, tpl, 600, 320);
    petit::BiteDetectStats st1{};
    const auto hit1 = det.detect(sea.view(), mapper, &st1);
    EXPECT_TRUE(hit1.has_value());
    EXPECT_FALSE(st1.used_dim_mode);
    EXPECT_FALSE(st1.used_pyramid_fallback);
    EXPECT_FALSE(st1.used_full_frame_full_res);
    EXPECT_TRUE(hit1->cc_score >= 0.90);
    EXPECT_TRUE(hit1->sq_score >= 0.90);
    EXPECT_TRUE(std::abs(hit1->box.x - 600) <= 2 && std::abs(hit1->box.y - 320) <= 2);

    // 2. 暗夜/冷海 + 暗金渐入咬钩图标 (brightness=0.76 -> R≈191 < 200, G≈152, R-B≈168)。
    petit::Image night(1280, 720, 3);
    night.fill_bgr(65, 45, 25);
    const petit::Image dim_icon = make_synthetic_bite_icon(0.76);
    blit_bgr(night, dim_icon, 520, 280);
    petit::BiteDetectStats st2{};
    const auto hit2 = det.detect(night.view(), mapper, &st2);
    EXPECT_TRUE(hit2.has_value());
    EXPECT_TRUE(st2.used_dim_mode);
    EXPECT_FALSE(st2.used_full_frame_full_res);
    EXPECT_TRUE(hit2->from_dim_mode);

    // 3. 满屏亮金日落沙滩（无咬钩）：严禁全图全分辨率回退！
    petit::Image beach(1280, 720, 3);
    beach.fill_bgr(70, 195, 245); // R>=200, G>=150, R-B=175, G-B=125 -> 100% 亮金铺屏
    petit::BiteDetectStats st3{};
    const auto hit3 = det.detect(beach.view(), mapper, &st3);
    EXPECT_FALSE(hit3.has_value());
    EXPECT_TRUE(st3.used_pyramid_fallback);
    EXPECT_FALSE(st3.used_full_frame_full_res);
    EXPECT_EQ(st3.searched_area_px, 0);

    // 4. 满屏亮金沙滩 + 真咬钩图标：必须走 0.5x 金字塔局部精搜找回且绝不全图全分辨率扫描。
    blit_bgr(beach, tpl, 740, 360);
    petit::BiteDetectStats st4{};
    const auto hit4 = det.detect(beach.view(), mapper, &st4);
    EXPECT_TRUE(hit4.has_value());
    EXPECT_TRUE(st4.used_pyramid_fallback);
    EXPECT_FALSE(st4.used_full_frame_full_res);
    EXPECT_TRUE(hit4->from_pyramid);
    EXPECT_TRUE(st4.searched_area_px < 1120 * 620 / 4);
    EXPECT_TRUE(std::abs(hit4->box.x - 740) <= 3 && std::abs(hit4->box.y - 360) <= 3);
}

PETIT_TEST(RedLineDetectorPinkNonSunsetSunsetThickRejectAndLock) {
    petit::CoordMapper mapper(1280, 720);
    petit::IlluminantEstimate normal_illum{};
    normal_illum.is_strong_sunset = false;
    petit::IlluminantEstimate sunset_illum{};
    sunset_illum.is_strong_sunset = true;

    // 1. 非日落青水抗锯齿粉红细线 (BGR=(155, 110, 180) -> H≈161, S≈99, V=180)。
    petit::Image pink_frame(1280, 720, 3);
    pink_frame.fill_bgr(170, 145, 65);
    draw_line_bgr(pink_frame, 420, 220, 620, 340, 1, 155, 110, 180);
    const auto h_pink_normal = petit::RedLineDetector::detect(pink_frame.view(), mapper, normal_illum);
    EXPECT_TRUE(h_pink_normal.has_value());
    EXPECT_TRUE(h_pink_normal->length >= 80.0);
    // 强日落模式下该低饱和粉红线应被抑制（避免橘粉反光误报）。
    const auto h_pink_sunset = petit::RedLineDetector::detect(pink_frame.view(), mapper, sunset_illum);
    EXPECT_FALSE(h_pink_sunset.has_value());

    // 2. 强日落纯亮红细线 (BGR=(20, 20, 235) -> H=0, S=233, V=235)。
    petit::Image sunset_frame(1280, 720, 3);
    sunset_frame.fill_bgr(75, 130, 210);
    draw_line_bgr(sunset_frame, 500, 180, 560, 380, 1, 20, 20, 235);
    const auto h_sun = petit::RedLineDetector::detect(sunset_frame.view(), mapper, sunset_illum);
    EXPECT_TRUE(h_sun.has_value());
    EXPECT_TRUE(h_sun->strong_sunset_mode);

    // 3. 粗红块 (160x32) 必须被厚度/侧翼净空拒识。
    petit::Image thick_frame(1280, 720, 3);
    thick_frame.fill_bgr(150, 130, 60);
    thick_frame.fill_rect_bgr({400, 260, 160, 32}, 15, 15, 240);
    EXPECT_FALSE(petit::RedLineDetector::detect(thick_frame.view(), mapper, normal_illum).has_value());

    // 4. RoundLineLock：两帧兼容锁定 -> 锁定区命中 -> 红线移出后回退全 ROI 并重置。
    petit::RoundLineLock lock(mapper.roi("red_line"), 1.0);
    auto r1 = petit::RedLineDetector::detect(sunset_frame.view(), mapper, sunset_illum, &lock);
    EXPECT_TRUE(r1.has_value());
    EXPECT_FALSE(lock.region().has_value());
    auto r2 = petit::RedLineDetector::detect(sunset_frame.view(), mapper, sunset_illum, &lock);
    EXPECT_TRUE(r2.has_value());
    EXPECT_TRUE(lock.region().has_value());
    auto r3 = petit::RedLineDetector::detect(sunset_frame.view(), mapper, sunset_illum, &lock);
    EXPECT_TRUE(r3.has_value());
    EXPECT_TRUE(r3->from_lock_region);

    petit::Image moved_frame(1280, 720, 3);
    moved_frame.fill_bgr(75, 130, 210);
    draw_line_bgr(moved_frame, 900, 190, 960, 390, 1, 20, 20, 235);
    auto r4 = petit::RedLineDetector::detect(moved_frame.view(), mapper, sunset_illum, &lock);
    EXPECT_TRUE(r4.has_value());
    EXPECT_FALSE(r4->from_lock_region); // 回退全 ROI 检出
    EXPECT_FALSE(lock.region().has_value());
}

PETIT_TEST(RedLinePulserTimingAndClearDebounce) {
    petit::RedLinePulser pulser(petit::capability_for_backend(petit::BackendMode::Shizuku));
    EXPECT_EQ(pulser.update(false, 0.0), petit::PulseAction::HoldContinuous);
    EXPECT_FALSE(pulser.should_be_released_for_capture());

    // 初见红线首帧立即松键卸除尖峰张力，经过 60ms 初始释放延迟后进入同步电脑端的「一收一顿」脉冲点拉。
    EXPECT_EQ(pulser.update(true, 1.000), petit::PulseAction::ReleaseAndWait);
    EXPECT_TRUE(pulser.should_be_released_for_capture());
    EXPECT_EQ(pulser.red_event_count(), 1);

    EXPECT_EQ(pulser.update(true, 1.040), petit::PulseAction::ReleaseAndWait);
    EXPECT_EQ(pulser.update(true, 1.065), petit::PulseAction::PulseTapNow);
    pulser.mark_pulse_finished(1.220); // 155ms 稳拉完成 -> 进入 45ms 松线间隙
    EXPECT_EQ(pulser.update(true, 1.245), petit::PulseAction::ReleaseAndWait);
    EXPECT_EQ(pulser.update(true, 1.270), petit::PulseAction::PulseTapNow);
    pulser.mark_pulse_finished(1.425);
    EXPECT_EQ(pulser.red_event_count(), 1);

    // 连续 2 帧无红线才确认清除；首帧仍处于确认期，保持松键防抖。
    EXPECT_EQ(pulser.update(false, 4.100), petit::PulseAction::ReleaseAndWait);
    EXPECT_TRUE(pulser.should_be_released_for_capture());
    EXPECT_EQ(pulser.update(false, 4.200), petit::PulseAction::HoldContinuous);
    EXPECT_FALSE(pulser.should_be_released_for_capture());

    // 无红线时恒按住全速收线。
    EXPECT_EQ(pulser.update(false, 4.680), petit::PulseAction::HoldContinuous);
    EXPECT_EQ(pulser.update(false, 9.000), petit::PulseAction::HoldContinuous);
    EXPECT_FALSE(pulser.should_be_released_for_capture());

    // 间隔超过 0.35s 再次见红，计为新的一次红线事件。
    EXPECT_EQ(pulser.update(true, 9.050), petit::PulseAction::ReleaseAndWait);
    EXPECT_EQ(pulser.red_event_count(), 2);
}

PETIT_TEST(FoodVisionHollowZeroSolidRejectToastAndKeywords) {
    petit::CoordMapper mapper(1280, 720);
    petit::FoodVision fv;

    // 构造 15x20 橙色空心 "0" 模板（12x16 环，边厚 2px -> 面积 12*16 - 8*12 = 96px ∈ [45, 135]）。
    petit::Image zero_tpl(15, 20, 1, 0);
    for (int y = 2; y < 18; ++y) {
        for (int x = 1; x < 13; ++x) {
            const bool border = (x < 3 || x >= 11 || y < 4 || y >= 16);
            if (border) {
                zero_tpl.row(y)[x] = 255;
            }
        }
    }
    fv.set_zero_mask_template(zero_tpl);

    // 构造空槽占位模板 (33x30 灰度交叉叉勺)。
    petit::Image empty_tpl(33, 30, 1, 60);
    for (int i = 4; i < 26; ++i) {
        empty_tpl.row(i)[i] = 235;
        empty_tpl.row(i)[30 - i] = 235;
    }
    fv.set_empty_slot_template(empty_tpl);

    // 1. 合法橙色空心 "0" + 非空食物槽 (BGR=(20, 140, 245) -> H≈16, S≈234, V=245)。
    petit::Image f_zero(1280, 720, 3);
    f_zero.fill_bgr(40, 50, 60);
    const auto hroi = mapper.roi("hunger_zero");
    for (int y = 0; y < zero_tpl.height(); ++y) {
        for (int x = 0; x < zero_tpl.width(); ++x) {
            if (zero_tpl.row(y)[x] != 0) {
                f_zero.set_bgr(hroi.x + 10 + x, hroi.y + 6 + y, 20, 140, 245);
            }
        }
    }
    const auto st1 = fv.inspect(f_zero.view(), mapper);
    EXPECT_TRUE(st1.hud_visible);
    EXPECT_TRUE(st1.hunger_zero);
    EXPECT_TRUE(st1.zero_geometry_ok);
    EXPECT_TRUE(st1.food_configured);
    EXPECT_TRUE(st1.zero_score >= 0.95);

    // 2. 放入空槽占位图 -> food_configured=false。
    const auto sroi = mapper.roi("food_slot");
    for (int y = 0; y < empty_tpl.height(); ++y) {
        for (int x = 0; x < empty_tpl.width(); ++x) {
            const std::uint8_t g = empty_tpl.row(y)[x];
            f_zero.set_bgr(sroi.x + 8 + x, sroi.y + 8 + y, g, g, g);
        }
    }
    const auto st2 = fv.inspect(f_zero.view(), mapper);
    EXPECT_TRUE(st2.hunger_zero);
    EXPECT_FALSE(st2.food_configured);

    // 3. 橙色实心块 (9x12 = 108px ∈ [45,190]) -> 中心非空心必须拒识！
    petit::Image f_solid(1280, 720, 3);
    f_solid.fill_bgr(40, 50, 60);
    f_solid.fill_rect_bgr({hroi.x + 10, hroi.y + 8, 9, 12}, 20, 140, 245);
    bool geom_ok = true;
    EXPECT_NEAR(fv.match_hunger_zero(f_solid.view(), mapper, &geom_ok), 0.0, 1e-9);
    EXPECT_FALSE(geom_ok);

    // 3b. 移动端加粗橙色空心 "0" (14x19 环形 156px ∈ (135,190]) -> 必须放行！
    petit::Image f_mobile_zero(1280, 720, 3);
    f_mobile_zero.fill_bgr(40, 50, 60);
    for (int y = 0; y < 19; ++y) {
        for (int x = 0; x < 14; ++x) {
            const bool ring = (y < 4 || y >= 15 || x < 3 || x >= 11);
            if (ring) {
                f_mobile_zero.set_bgr(hroi.x + 12 + x, hroi.y + 8 + y, 20, 140, 245);
            }
        }
    }
    petit::FoodVision fv_geom_only;
    bool mobile_geom_ok = false;
    EXPECT_TRUE(fv_geom_only.match_hunger_zero(f_mobile_zero.view(), mapper, &mobile_geom_ok) >= 0.80);
    EXPECT_TRUE(mobile_geom_ok);

    // 4. 低体力暗条 + 模板检测。
    petit::Image toast_tpl(40, 18, 1, 50);
    for (int y = 5; y < 13; ++y) {
        for (int x = 4; x < 36; x += 4) {
            toast_tpl.row(y)[x] = 240;
            toast_tpl.row(y)[x + 1] = 240;
        }
    }
    fv.set_no_stamina_template(toast_tpl);
    petit::Image f_toast(1280, 720, 3);
    f_toast.fill_bgr(180, 180, 180);
    f_toast.fill_rect_bgr(mapper.roi("low_stamina_strip"), 50, 50, 52);
    const auto troi = mapper.roi("low_stamina_toast");
    for (int y = 0; y < toast_tpl.height(); ++y) {
        for (int x = 0; x < toast_tpl.width(); ++x) {
            const std::uint8_t g = toast_tpl.row(y)[x];
            f_toast.set_bgr(troi.x + 40 + x, troi.y + 20 + y, g, g, g);
        }
    }
    const auto st_toast = fv.inspect(f_toast.view(), mapper);
    EXPECT_TRUE(st_toast.low_stamina_toast);
    EXPECT_TRUE(st_toast.toast_score >= 0.95);

    // 5. 关键词判定。
    EXPECT_TRUE(petit::is_no_stamina_texts({"没有力气时无法使用工具"}));
    EXPECT_TRUE(petit::is_bag_full_texts({"背包已满，无法继续"}));
    EXPECT_TRUE(petit::is_reject_cast_texts({"请离水面近一点"}));
    EXPECT_TRUE(petit::is_overeat_confirm_texts({"现在似乎还不是很饿，需要吃饭吗？"}));
    EXPECT_TRUE(petit::overeat_confirm_keywords().size() >= std::size_t{14});
    EXPECT_FALSE(petit::is_bag_full_texts({"今天天气真好"}));
}

PETIT_TEST(DialogueDetectorCreamQuoteChoiceDotsAndTeardrop) {
    petit::CoordMapper mapper(1280, 720);
    petit::DialogueDetector dd;

    // 带 Alpha 掩膜的 bubble_quote 合成模板。
    petit::Image quote_tpl(20, 14, 4, 0);
    for (int y = 2; y < 12; ++y) {
        for (int x = 2; x < 18; ++x) {
            const bool glyph = (x < 8 || x >= 12);
            quote_tpl.set_bgra(x, y, glyph ? 80 : 210, glyph ? 160 : 230, glyph ? 240 : 235, 255);
        }
    }
    dd.set_quote_template(quote_tpl, "bubble_quote.png");

    // 泪滴模板。
    petit::Image arrow_tpl(16, 12, 4, 0);
    for (int y = 1; y < 11; ++y) {
        for (int x = 2; x < 14; ++x) {
            const bool inside = std::abs(x - 8) <= (10 - y) / 2;
            arrow_tpl.set_bgra(x, y, inside ? 60 : 212, inside ? 190 : 234, inside ? 245 : 236, 255);
        }
    }
    dd.add_arrow_template(arrow_tpl, "continue_gold.png");

    auto make_bubble_frame = [&]() {
        petit::Image img(1280, 720, 3);
        img.fill_bgr(100, 120, 90);
        // 奶油底色 BGR=[212, 234, 236]（真实气泡下沿延伸至 y≈695，覆盖三点等待区 [666,688)）+ 深棕墨迹。
        img.fill_rect_bgr({350, 528, 580, 168}, 212, 234, 236);
        img.fill_rect_bgr({420, 575, 180, 14}, 60, 75, 95);
        const auto qroi = mapper.roi("bubble_quote");
        for (int y = 0; y < quote_tpl.height(); ++y) {
            for (int x = 0; x < quote_tpl.width(); ++x) {
                const std::uint8_t* p = quote_tpl.ptr(x, y);
                if (p[3] > 0) {
                    img.set_bgr(qroi.x + 8 + x, qroi.y + 8 + y, p[0], p[1], p[2]);
                }
            }
        }
        return img;
    };

    // 1. 纯奶油气泡 + 墨迹 + quote -> Typing。
    petit::Image f_typing = make_bubble_frame();
    const auto h1 = dd.detect(f_typing.view(), mapper);
    EXPECT_TRUE(h1.has_value());
    EXPECT_EQ(h1->kind, petit::DialogueKind::Typing);

    // 2. 泪滴继续图标 -> Teardrop。
    petit::Image f_arrow = make_bubble_frame();
    const auto aroi = mapper.roi("dialogue_arrow");
    for (int y = 0; y < arrow_tpl.height(); ++y) {
        for (int x = 0; x < arrow_tpl.width(); ++x) {
            const std::uint8_t* p = arrow_tpl.ptr(x, y);
            if (p[3] > 0) {
                f_arrow.set_bgr(aroi.x + 12 + x, aroi.y + 8 + y, p[0], p[1], p[2]);
            }
        }
    }
    const auto h2 = dd.detect(f_arrow.view(), mapper);
    EXPECT_TRUE(h2.has_value());
    EXPECT_EQ(h2->kind, petit::DialogueKind::Teardrop);

    // 3. 三点等待波浪 ○ ○ ○ -> 返回 nullopt 暂停！
    petit::Image f_dots = make_bubble_frame();
    f_dots.fill_rect_bgr({614, 670, 10, 10}, 120, 130, 140);
    f_dots.fill_rect_bgr({636, 671, 10, 10}, 120, 130, 140);
    f_dots.fill_rect_bgr({658, 670, 10, 10}, 120, 130, 140);
    EXPECT_TRUE(dd.has_waiting_dots(f_dots.view(), mapper));
    EXPECT_FALSE(dd.detect(f_dots.view(), mapper).has_value());

    // 4. 金色任务胶囊 + 炭黑胶囊 -> Choice 且金色优先于炭黑。
    petit::Image f_choice = make_bubble_frame();
    // 炭黑胶囊（位置更靠上 y=200）。
    f_choice.fill_rect_bgr({880, 200, 140, 44}, 42, 46, 53);
    f_choice.fill_rect_bgr({900, 214, 60, 12}, 235, 235, 235);
    // 金色任务胶囊（位置靠下 y=320，优先级更高）。
    f_choice.fill_rect_bgr({880, 320, 140, 44}, 106, 211, 244);
    f_choice.fill_rect_bgr({900, 334, 60, 12}, 40, 40, 45);
    const auto h4 = dd.detect(f_choice.view(), mapper);
    EXPECT_TRUE(h4.has_value());
    EXPECT_EQ(h4->kind, petit::DialogueKind::Choice);
    EXPECT_EQ(h4->choice_boxes.size(), std::size_t{2});
    EXPECT_EQ(h4->box.y, 320);
}

PETIT_TEST(DialogueDetector16x10VerticalScalePremulAndPillsDots) {
    petit::CoordMapper mapper(1152, 720);
    EXPECT_NEAR(mapper.vertical_scale(), 0.9, 1e-9);
    petit::DialogueDetector dd;

    // 构造 31x21 双引号 BGRA 模板：透明区填入洋红毒色 (255,0,255,0)，验证纵向预乘缩放不渗色。
    petit::Image quote_tpl(31, 21, 4, 0);
    petit::Image quote_clean(31, 21, 3, 0);
    quote_clean.fill_bgr(212, 234, 236);
    for (int y = 0; y < 21; ++y) {
        for (int x = 0; x < 31; ++x) {
            quote_tpl.set_bgra(x, y, 255, 0, 255, 0);
            const bool top_bulb = (y >= 2 && y < 12) && ((x >= 3 && x < 14) || (x >= 17 && x < 28));
            const bool tail = (y >= 12 && y < 19) && ((x >= 8 && x < 14) || (x >= 22 && x < 28));
            if (top_bulb || tail) {
                std::uint8_t b = 212, g = 234, r = 236;
                const bool gold_body =
                    ((y >= 4 && y < 10) && ((x >= 5 && x < 12) || (x >= 19 && x < 26))) ||
                    ((y >= 12 && y < 17) && ((x >= 9 && x < 13) || (x >= 23 && x < 27)));
                const bool dark_accent = (y >= 5 && y < 9) && ((x >= 6 && x < 9) || (x >= 20 && x < 23));
                if (dark_accent) {
                    b = 50; g = 70; r = 90;
                } else if (gold_body) {
                    b = 65; g = 165; r = 245;
                }
                quote_tpl.set_bgra(x, y, b, g, r, 255);
                quote_clean.set_bgr(x, y, b, g, r);
            }
        }
    }
    dd.set_quote_template(quote_tpl, "bubble_quote.png");

    // 构造 16x12 泪滴模板（透明区填亮绿毒色 (0,255,0,0)）。
    petit::Image arrow_tpl(16, 12, 4, 0);
    petit::Image arrow_clean(16, 12, 3, 0);
    arrow_clean.fill_bgr(212, 234, 236);
    for (int y = 0; y < 12; ++y) {
        for (int x = 0; x < 16; ++x) {
            arrow_tpl.set_bgra(x, y, 0, 255, 0, 0);
            if (x >= 1 && x < 15 && y >= 1 && y < 11) {
                const bool inside = std::abs(x - 8) <= (10 - y) / 2;
                const std::uint8_t b = inside ? 60 : 212;
                const std::uint8_t g = inside ? 190 : 234;
                const std::uint8_t r = inside ? 245 : 236;
                arrow_tpl.set_bgra(x, y, b, g, r, 255);
                arrow_clean.set_bgr(x, y, b, g, r);
            }
        }
    }
    dd.add_arrow_template(arrow_tpl, "continue_gold.png");

    const petit::Image quote_16_10 = petit::resize(quote_clean.view(), 31, 19, petit::InterpMode::Area);
    const petit::Image arrow_16_10 = petit::resize(arrow_clean.view(), 16, 11, petit::InterpMode::Area);

    auto make_16_10_bubble = [&]() {
        petit::Image img(1152, 720, 3);
        img.fill_bgr(100, 120, 90);
        // 16:10 底部气泡区域下移并纵向压缩，覆盖 bottom_anchored_roi("bubble_interior") 与三点等待区。
        img.fill_rect_bgr({290, 548, 572, 170}, 212, 234, 236);
        img.fill_rect_bgr({340, 590, 180, 14}, 60, 75, 95);
        // 放置在 y=522..541（越出 16:9 未缩放 bubble_quote 下界 530，但位于 16:10 bottom_anchored_roi [500,553) 内）。
        const auto qroi = mapper.bottom_anchored_roi("bubble_quote", 4);
        blit_bgr(img, quote_16_10, qroi.x + 12, 522);
        return img;
    };

    // 1. 16:10 奶油气泡 + 预乘纵向缩放引号 -> Typing，且返回底边锚定 box。
    petit::Image f_typing = make_16_10_bubble();
    EXPECT_TRUE(petit::DialogueDetector::has_cream_bubble_body(f_typing.view(), mapper));
    const auto h_typing = dd.detect(f_typing.view(), mapper);
    EXPECT_TRUE(h_typing.has_value());
    EXPECT_EQ(h_typing->kind, petit::DialogueKind::Typing);
    EXPECT_EQ(h_typing->box, mapper.bottom_anchored_roi("bubble_interior", 0));

    // 2. 16:10 泪滴续播图标 -> Teardrop。
    petit::Image f_arrow = make_16_10_bubble();
    const auto aroi = mapper.bottom_anchored_roi("dialogue_arrow", 4);
    blit_bgr(f_arrow, arrow_16_10, aroi.x + 14, aroi.y + 16);
    const auto h_arrow = dd.detect(f_arrow.view(), mapper);
    EXPECT_TRUE(h_arrow.has_value());
    EXPECT_EQ(h_arrow->kind, petit::DialogueKind::Teardrop);
    EXPECT_EQ(h_arrow->label, std::string("continue_gold.png"));

    // 3a. 16:10 等待三点几何检测（高度 7px < 未缩放门限 8px，但在 16:10 下 min_dh=7 命中并暂停）。
    petit::Image f_dots = make_16_10_bubble();
    f_dots.fill_rect_bgr({550, 678, 10, 7}, 120, 130, 140);
    f_dots.fill_rect_bgr({572, 679, 10, 7}, 120, 130, 140);
    f_dots.fill_rect_bgr({594, 678, 10, 7}, 120, 130, 140);
    EXPECT_TRUE(dd.has_waiting_dots(f_dots.view(), mapper));
    EXPECT_FALSE(dd.detect(f_dots.view(), mapper).has_value());

    // 3b. 16:10 等待三点模板分支（单连通波浪条不触发几何 3 点，验证预乘模板纵向匹配）。
    petit::DialogueDetector dd_dots;
    petit::Image dots_tpl(44, 14, 4, 0);
    petit::Image dots_clean(44, 14, 3, 0);
    dots_clean.fill_bgr(212, 234, 236);
    for (int y = 0; y < 14; ++y) {
        for (int x = 0; x < 44; ++x) {
            dots_tpl.set_bgra(x, y, 255, 0, 255, 0);
            if (x >= 2 && x < 42 && y >= 2 && y < 12) {
                const bool bar = (x >= 6 && x < 38 && y >= 5 && y < 9);
                const std::uint8_t b = bar ? 95 : 212;
                const std::uint8_t g = bar ? 110 : 234;
                const std::uint8_t r = bar ? 125 : 236;
                dots_tpl.set_bgra(x, y, b, g, r, 255);
                dots_clean.set_bgr(x, y, b, g, r);
            }
        }
    }
    dd_dots.add_dots_template(dots_tpl, "continue_dots.png");
    petit::Image f_dots_tpl = make_16_10_bubble();
    const petit::Image dots_16_10 = petit::resize(dots_clean.view(), 44, 13, petit::InterpMode::Area);
    const auto droi = mapper.bottom_anchored_roi("dialogue_dots", 4);
    blit_bgr(f_dots_tpl, dots_16_10, droi.x + 10, droi.y + 12);
    EXPECT_TRUE(dd_dots.has_waiting_dots(f_dots_tpl.view(), mapper));

    // 4. 16:10 压缩高度选项胶囊（28px < 16:9 下限 30px，但在 16:10 min_h=27 下命中且金色优先）。
    petit::Image f_choice = make_16_10_bubble();
    f_choice.fill_rect_bgr({700, 200, 140, 28}, 42, 46, 53);
    f_choice.fill_rect_bgr({720, 208, 60, 10}, 235, 235, 235);
    f_choice.fill_rect_bgr({700, 320, 140, 28}, 106, 211, 244);
    f_choice.fill_rect_bgr({720, 328, 60, 10}, 40, 40, 45);
    const auto h_choice = dd.detect(f_choice.view(), mapper);
    EXPECT_TRUE(h_choice.has_value());
    EXPECT_EQ(h_choice->kind, petit::DialogueKind::Choice);
    EXPECT_EQ(h_choice->choice_boxes.size(), std::size_t{2});
    EXPECT_EQ(h_choice->box.y, 320);

    // 5. 16:10 高分平板 (2560x1600, scale=1600/720, v=0.9) 双线性放大预乘路径验证。
    petit::CoordMapper mapper_hi(2560, 1600);
    petit::Image f_hi(2560, 1600, 3);
    f_hi.fill_bgr(100, 120, 90);
    f_hi.fill_rect_bgr({640, 1220, 1280, 370}, 212, 234, 236);
    f_hi.fill_rect_bgr({760, 1320, 360, 28}, 60, 75, 95);
    const petit::Image quote_hi = petit::resize(quote_clean.view(), 69, 42, petit::InterpMode::Bilinear);
    const auto qroi_hi = mapper_hi.bottom_anchored_roi("bubble_quote", 4);
    blit_bgr(f_hi, quote_hi, qroi_hi.x + 24, qroi_hi.y + 30);
    const auto h_hi = dd.detect(f_hi.view(), mapper_hi);
    EXPECT_TRUE(h_hi.has_value());
    EXPECT_EQ(h_hi->kind, petit::DialogueKind::Typing);
    EXPECT_EQ(h_hi->box, mapper_hi.bottom_anchored_roi("bubble_interior", 0));
}

PETIT_TEST(FishOnnxLetterboxDecodeNmsAndNoBgLock) {
    // 1. Letterbox 1280x720 -> 640x640，灰值 114，BGR->RGB /255.0。
    petit::Image src(1280, 720, 3);
    src.fill_bgr(51, 102, 204); // B=0.2, G=0.4, R=0.8
    petit::LetterboxInfo info{};
    const auto blob = petit::preprocess_fish_letterbox(src.view(), 640, info);
    EXPECT_EQ(blob.size(), std::size_t{3 * 640 * 640});
    EXPECT_NEAR(info.scale, 0.5, 1e-9);
    EXPECT_EQ(info.resized_w, 640);
    EXPECT_EQ(info.resized_h, 360);
    EXPECT_EQ(info.pad_x, 0);
    EXPECT_EQ(info.pad_y, 140);

    const std::size_t plane = 640u * 640u;
    // 顶部 padding 像素应为 114/255.0。
    EXPECT_NEAR(blob[0], 114.0 / 255.0, 1e-4);
    // 内容区 (x=10, y=150) 应已交换为 RGB。
    const std::size_t mid = 150u * 640u + 10u;
    EXPECT_NEAR(blob[mid], 204.0 / 255.0, 1e-4);             // R
    EXPECT_NEAR(blob[plane + mid], 102.0 / 255.0, 1e-4);     // G
    EXPECT_NEAR(blob[2u * plane + mid], 51.0 / 255.0, 1e-4); // B

    // 2. End-to-end (1, N, 6) 解码。
    petit::RawYoloTensor e2e{1, 3, 6, {
        100.0f, 240.0f, 160.0f, 280.0f, 0.82f, 0.0f, // 有效鱼 -> (200,200)-(320,280)
        200.0f, 250.0f, 240.0f, 290.0f, 0.90f, 1.0f, // 非鱼类 cls=1 -> 丢弃
        300.0f, 250.0f, 340.0f, 290.0f, 0.25f, 0.0f, // 低置信度 -> 丢弃
    }};
    const auto d_e2e = petit::decode_yolo_fish_output(e2e, info, 0.38, 0.45, 0);
    EXPECT_EQ(d_e2e.size(), std::size_t{1});
    EXPECT_NEAR(d_e2e[0].x1, 200.0, 1e-4);
    EXPECT_NEAR(d_e2e[0].y1, 200.0, 1e-4);
    EXPECT_NEAR(d_e2e[0].x2, 320.0, 1e-4);
    EXPECT_NEAR(d_e2e[0].y2, 280.0, 1e-4);

    // 3. 标准 Ultralytics (1, 4+C, N) 含重叠框 NMS（保留高分框）。
    petit::RawYoloTensor ultra{1, 6, 3, {
        // cx
        200.0f, 204.0f, 420.0f,
        // cy
        300.0f, 302.0f, 310.0f,
        // bw
        40.0f,  40.0f,  30.0f,
        // bh
        30.0f,  30.0f,  24.0f,
        // cls 0 (fish)
        0.91f,  0.75f,  0.66f,
        // cls 1 (other)
        0.05f,  0.10f,  0.10f,
    }};
    const auto d_ultra = petit::decode_yolo_fish_output(ultra, info, 0.38, 0.45, 0);
    EXPECT_EQ(d_ultra.size(), std::size_t{2});
    EXPECT_NEAR(d_ultra[0].score, 0.91, 1e-4);
    EXPECT_NEAR(d_ultra[1].score, 0.66, 1e-4);

    // 3b. 转置 Ultralytics 输出 (1, N, 4+C)（注意 4+C != 6，例如 3 类即 7 列）。
    petit::RawYoloTensor ultra_t{1, 2, 7, {
        200.0f, 300.0f, 40.0f, 30.0f, 0.88f, 0.05f, 0.02f,
        202.0f, 301.0f, 40.0f, 30.0f, 0.70f, 0.05f, 0.02f, // 高 IoU 被 NMS 抑制
    }};
    const auto d_ultra_t = petit::decode_yolo_fish_output(ultra_t, info, 0.38, 0.45, 0);
    EXPECT_EQ(d_ultra_t.size(), std::size_t{1});
    EXPECT_NEAR(d_ultra_t[0].score, 0.88, 1e-4);

    // 4. 优雅降级（无引擎）与不锁死 B-G>=12 暖光/翡翠海场景。
    petit::CoordMapper mapper(1280, 720);
    petit::FishDetector empty_det;
    EXPECT_FALSE(empty_det.available());
    EXPECT_TRUE(empty_det.detect(src.view(), mapper).empty());

    auto mock_eng = std::make_shared<MockFishEngine>();
    mock_eng->output = e2e;
    petit::FishDetector det(mock_eng);
    // 翡翠/暖黄水面 (B=80 < G=180, B-G=-100)，绝不能因 B-G<12 被误杀。
    petit::Image emerald_sea(1280, 720, 3);
    emerald_sea.fill_bgr(80, 180, 150);
    const auto dets = det.detect(emerald_sea.view(), mapper);
    EXPECT_EQ(dets.size(), std::size_t{1});
}

PETIT_TEST(DialogueDetectorHasDarkBroadcastBoxAndExcludesBlackSplash) {
    petit::CoordMapper mapper(1280, 720);

    // 1. 正样本：主世界草地背景 + 底部半透明暗色播报条 (220,535,840,130) + 高对比浅白播报文字。
    petit::Image broadcast_frame(1280, 720, 3);
    broadcast_frame.fill_bgr(72, 138, 86);
    broadcast_frame.fill_rect_bgr({220, 535, 840, 130}, 32, 36, 42);
    broadcast_frame.fill_rect_bgr({280, 562, 260, 18}, 238, 240, 245);
    broadcast_frame.fill_rect_bgr({280, 598, 420, 16}, 225, 228, 232);
    EXPECT_TRUE(petit::DialogueDetector::has_dark_broadcast_box(broadcast_frame.view(), mapper));

    // 2. 负样本 A：纯黑加载屏（哪怕底部也有白字「加载中」）绝不可误判为播报框。
    petit::Image black_loading(1280, 720, 3);
    black_loading.fill_bgr(4, 4, 4);
    black_loading.fill_rect_bgr({460, 580, 320, 18}, 235, 235, 235);
    EXPECT_FALSE(petit::DialogueDetector::has_dark_broadcast_box(black_loading.view(), mapper));

    // 3. 负样本 B：普通奶油色对话气泡与纯暗灰无字背景均不得命中。
    petit::Image cream_dlg(1280, 720, 3);
    cream_dlg.fill_bgr(72, 138, 86);
    cream_dlg.fill_rect_bgr({350, 528, 580, 168}, 212, 234, 236);
    cream_dlg.fill_rect_bgr({420, 575, 160, 14}, 60, 75, 95);
    EXPECT_FALSE(petit::DialogueDetector::has_dark_broadcast_box(cream_dlg.view(), mapper));

    petit::Image blank_dark(1280, 720, 3);
    blank_dark.fill_bgr(40, 40, 40);
    EXPECT_FALSE(petit::DialogueDetector::has_dark_broadcast_box(blank_dark.view(), mapper));

    // 4. 负样本 C：普通开阔深蓝海面 + 浅沙滩不误报。
    petit::Image beach(1280, 720, 3);
    beach.fill_bgr(170, 200, 215);
    beach.fill_rect_bgr({0, 0, 500, 720}, 195, 125, 18);
    EXPECT_FALSE(petit::DialogueDetector::has_dark_broadcast_box(beach.view(), mapper));

    // 5. 负样本 D：夜间深灰地面 + 左下白色摇杆圆环 (266,523) + 右下白色冲刺钮 (962,587) 绝不误报！
    petit::Image night_hud(1280, 720, 3);
    night_hud.fill_bgr(55, 62, 74);                       // 偏暗夜空/远景（不触发纯黑加载排除）
    night_hud.fill_rect_bgr({0, 360, 1280, 360}, 38, 42, 46); // 下半屏连续夜间暗灰地面
    // 绘制左下固定摇杆白圈（x: 158..374, y: 415..631）与右下 sprint_button 白圆（x: 920..1004, y: 545..629）。
    for (int y = 415; y < 631; ++y) {
        for (int x = 158; x < 374; ++x) {
            const int d2 = (x - 266) * (x - 266) + (y - 523) * (y - 523);
            if (d2 >= 72 * 72 && d2 <= 90 * 90) {
                night_hud.set_bgr(x, y, 238, 240, 244);
            }
        }
    }
    for (int y = 545; y < 629; ++y) {
        for (int x = 920; x < 1004; ++x) {
            const int d2 = (x - 962) * (x - 962) + (y - 587) * (y - 587);
            if (d2 <= 34 * 34) {
                night_hud.set_bgr(x, y, 240, 242, 245);
            }
        }
    }
    EXPECT_FALSE(petit::DialogueDetector::has_dark_broadcast_box(night_hud.view(), mapper));

    // 6. 负样本 E：连续夜间暗色地面即使中央出现白石/白浪反光，因顶部无亮度跃变也必须拒识！
    night_hud.fill_rect_bgr({540, 580, 180, 20}, 235, 238, 242);
    EXPECT_FALSE(petit::DialogueDetector::has_dark_broadcast_box(night_hud.view(), mapper));
}

namespace {

void draw_annulus_bgr(petit::Image& img,
                      int cx,
                      int cy,
                      double r_min,
                      double r_max,
                      std::uint8_t b,
                      std::uint8_t g,
                      std::uint8_t r,
                      bool right_half_only = false) {
    const int rad = static_cast<int>(std::ceil(r_max)) + 1;
    const int y0 = std::max(0, cy - rad);
    const int y1 = std::min(img.height() - 1, cy + rad);
    const int x0 = std::max(0, right_half_only ? cx : (cx - rad));
    const int x1 = std::min(img.width() - 1, cx + rad);
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            const double d = std::hypot(static_cast<double>(x - cx), static_cast<double>(y - cy));
            if (d >= r_min && d <= r_max) {
                img.set_bgr(x, y, b, g, r);
            }
        }
    }
}

void draw_disk_bgr(petit::Image& img,
                   int cx,
                   int cy,
                   double r_max,
                   std::uint8_t b,
                   std::uint8_t g,
                   std::uint8_t r) {
    draw_annulus_bgr(img, cx, cy, 0.0, r_max, b, g, r, false);
}

} // namespace

PETIT_TEST(CastButtonDimAndOuterWaveDetect) {
    // 1. 复现实机暗光双环咬钩帧 1080p_t0088s（内环 BGR=(75,164,174) R=174<182，外波 BGR=(78,144,137)），
    //    覆盖 720p / 1080p / 16:10 (vertical_scale=0.9) / 20:9 及自定义 overrides.cast_button。
    struct Case {
        int w;
        int h;
        bool custom_override;
        bool use_bottom_anchor_16x10;
    };
    const std::vector<Case> cases = {
        {1280, 720, false, false},
        {1920, 1080, false, false},
        {2560, 1600, false, false},
        {2560, 1600, false, true},
        {2400, 1080, false, false},
        {1280, 720, true, false},
    };
    for (const auto& tc : cases) {
        petit::CoordMapper mapper(tc.w, tc.h);
        if (tc.custom_override) {
            mapper.set_point_spec("cast_button", {petit::Anchor::BottomRight, -210.0, -240.0});
        }
        const double s = mapper.scale();
        const petit::Point center = tc.use_bottom_anchor_16x10
                                        ? mapper.bottom_anchored_point("cast_stick_center")
                                        : mapper.cast_stick_center();
        petit::Image frame(tc.w, tc.h, 3);
        frame.fill_bgr(86, 63, 11);
        draw_annulus_bgr(frame, center.x, center.y, 57.0 * s, 75.0 * s, 75, 164, 174);
        draw_annulus_bgr(frame, center.x, center.y, 99.0 * s, 108.0 * s, 78, 144, 137);

        EXPECT_TRUE(petit::BiteDetector::detect_cast_button_gold_ring(frame.view(), mapper));
        EXPECT_TRUE(petit::BiteDetector::cast_button_gold_ring_ratio(frame.view(), mapper) >= 0.90);

        petit::CastButtonWatcher watcher;
        const auto res = watcher.step(frame.view(), mapper, 10.0);
        EXPECT_TRUE(watcher.lut_pixel_count() <= 290);
        EXPECT_TRUE(res.triggered);
        EXPECT_EQ(res.tier, petit::CastButtonWatchTier::Tier1Instant);
        EXPECT_TRUE(res.ring_ratio >= 0.90);
        EXPECT_TRUE(res.wave_ratio >= 0.80);
        EXPECT_EQ(res.ring_quadrants, 4);
    }

    // 2. 仅外扩暗黄波（无内金环）：基线稳定后连续 2 帧由 Tier2Confirmed 捕获。
    {
        petit::CoordMapper mapper(1280, 720);
        const petit::Point c = mapper.cast_stick_center();
        petit::Image calm(1280, 720, 3);
        calm.fill_bgr(86, 63, 11);
        petit::Image wave_only = calm.clone();
        draw_annulus_bgr(wave_only, c.x, c.y, 97.0, 108.0, 78, 144, 137);

        petit::CastButtonWatcher watcher;
        EXPECT_FALSE(watcher.step(calm.view(), mapper, 0.00).triggered);
        EXPECT_FALSE(watcher.step(calm.view(), mapper, 0.05).triggered);
        EXPECT_FALSE(watcher.step(calm.view(), mapper, 0.14).triggered);
        EXPECT_TRUE(watcher.baseline_ready());

        const auto w1 = watcher.step(wave_only.view(), mapper, 0.17);
        EXPECT_FALSE(w1.triggered);
        EXPECT_EQ(w1.tier, petit::CastButtonWatchTier::Tier2Pending);
        EXPECT_TRUE(w1.wave_ratio >= 0.80);

        const auto w2 = watcher.step(wave_only.view(), mapper, 0.20);
        EXPECT_TRUE(w2.triggered);
        EXPECT_EQ(w2.tier, petit::CastButtonWatchTier::Tier2Confirmed);
        EXPECT_EQ(w2.wave_quadrants, 4);
    }

    // 3. 无 bobber_hint 门控防单像素反光误拉起：孤立 1~2px 噪点不触发，真实咬钩簇 >=3 正常触发且 <2000 px。
    {
        petit::CoordMapper mapper(1280, 720);
        petit::Image glint(1280, 720, 3);
        glint.fill_bgr(165, 130, 60);
        glint.set_bgr(610, 318, 25, 210, 252); // 恰好落在 58x28 网格点上的孤立单像素反光
        const auto g_glint = petit::evaluate_bite_gate(glint.view(), mapper);
        EXPECT_FALSE(g_glint.bobber_triggered);
        EXPECT_FALSE(g_glint.triggered);
        EXPECT_TRUE(g_glint.sampled_pixels < 2000);
    }
}

PETIT_TEST(CastButtonFalsePositiveGuards) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Point c = mapper.cast_stick_center();
    petit::Image calm(1280, 720, 3);
    calm.fill_bgr(86, 63, 11);

    // 1. 抛竿后 0~100ms 单帧中等亮度瞬态闪变：降入 Tier2Pending，第 2 帧回稳绝不误提。
    {
        petit::CastButtonWatcher watcher;
        petit::Image flash = calm.clone();
        // 绘制约 62% 环段（< 0.72 过渡窗满环门槛，4 象限均有落点）。
        for (int i = 0; i < 32; ++i) {
            if (i % 5 == 0 || i % 5 == 1) continue; // ~60% 覆盖
            const double ang = (2.0 * 3.14159265358979323846 * i) / 32.0;
            const int px = static_cast<int>(std::lround(c.x + 72.0 * std::cos(ang)));
            const int py = static_cast<int>(std::lround(c.y + 72.0 * std::sin(ang)));
            flash.fill_rect_bgr({px - 3, py - 3, 7, 7}, 75, 185, 210);
        }
        EXPECT_FALSE(watcher.step(calm.view(), mapper, 0.00).triggered);
        const auto r1 = watcher.step(flash.view(), mapper, 0.04);
        EXPECT_FALSE(r1.triggered);
        EXPECT_EQ(r1.tier, petit::CastButtonWatchTier::Tier2Pending);
        const auto r2 = watcher.step(calm.view(), mapper, 0.08);
        EXPECT_FALSE(r2.triggered);
        EXPECT_EQ(r2.tier, petit::CastButtonWatchTier::None);
    }

    // 2. 白色浪花全环与单侧两象限强光斑：白浪被色度排除，局部两象限光斑被 >=3 象限一致性排除。
    {
        petit::CastButtonWatcher watcher;
        EXPECT_FALSE(watcher.step(calm.view(), mapper, 0.00).triggered);
        EXPECT_FALSE(watcher.step(calm.view(), mapper, 0.05).triggered);
        EXPECT_FALSE(watcher.step(calm.view(), mapper, 0.14).triggered);

        petit::Image white_surf = calm.clone();
        draw_annulus_bgr(white_surf, c.x, c.y, 60.0, 86.0, 235, 232, 225);
        const auto rw = watcher.step(white_surf.view(), mapper, 0.18);
        EXPECT_FALSE(rw.triggered);
        EXPECT_NEAR(rw.ring_ratio, 0.0, 1e-6);

        petit::Image half_sun = calm.clone();
        draw_annulus_bgr(half_sun, c.x, c.y, 65.0, 82.0, 60, 220, 250, /*right_half_only=*/true);
        for (int k = 0; k < 4; ++k) {
            const auto rh = watcher.step(half_sun.view(), mapper, 0.22 + k * 0.033);
            EXPECT_FALSE(rh.triggered);
            EXPECT_TRUE(rh.ring_quadrants <= 2);
        }
    }

    // 3. 静态高饱和金色沙滩背景（内盘深青遮挡，外圈与环境环全金黄）：全程 0 误触发；叠加上真黄环跃迁后立刻命中！
    {
        petit::Image beach(1280, 720, 3);
        beach.fill_bgr(75, 165, 185); // 满足暖黄但属静态背景
        draw_disk_bgr(beach, c.x, c.y, 48.0, 90, 82, 45); // 按钮深青内盘遮挡沙滩 -> inner_gold = 0

        petit::CastButtonWatcher watcher;
        for (int k = 0; k < 8; ++k) {
            const auto rb = watcher.step(beach.view(), mapper, k * 0.035);
            EXPECT_FALSE(rb.triggered);
        }
        EXPECT_TRUE(watcher.baseline_ready());

        petit::Image beach_bite = beach.clone();
        draw_annulus_bgr(beach_bite, c.x, c.y, 64.0, 82.0, 75, 228, 252); // ΔR=+67, ΔG=+63 真实金环跃迁
        const auto rhit = watcher.step(beach_bite.view(), mapper, 0.35);
        EXPECT_TRUE(rhit.triggered);
        EXPECT_EQ(rhit.tier, petit::CastButtonWatchTier::Tier1Instant);
        EXPECT_TRUE(rhit.delta_warm_ratio >= 0.90);
    }

    // 4. 收线态白色渔轮核心 (r <= 32) 与实心满屏金黄均拒绝触发。
    {
        petit::CastButtonWatcher watcher;
        EXPECT_FALSE(watcher.step(calm.view(), mapper, 0.00).triggered);
        EXPECT_FALSE(watcher.step(calm.view(), mapper, 0.05).triggered);
        EXPECT_FALSE(watcher.step(calm.view(), mapper, 0.14).triggered);

        petit::Image spool_frame = calm.clone();
        draw_disk_bgr(spool_frame, c.x, c.y, 32.0, 236, 236, 236);
        draw_annulus_bgr(spool_frame, c.x, c.y, 64.0, 82.0, 75, 225, 250);
        const auto rs = watcher.step(spool_frame.view(), mapper, 0.18);
        EXPECT_FALSE(rs.triggered);
        EXPECT_TRUE(rs.rejected_by_spool);

        petit::Image solid_gold(1280, 720, 3);
        solid_gold.fill_bgr(75, 225, 250);
        const auto rg = watcher.step(solid_gold.view(), mapper, 0.22);
        EXPECT_FALSE(rg.triggered);
        EXPECT_TRUE(rg.rejected_by_inner);
    }

    // 5. 非闭合 3 象限暖金残弧（缺失第 4 象限）与单侧金色反光块：绝不可误触发咬钩（必须是完整闭合金色像素圈）。
    {
        petit::CastButtonWatcher watcher;
        EXPECT_FALSE(watcher.step(calm.view(), mapper, 0.00).triggered);
        EXPECT_FALSE(watcher.step(calm.view(), mapper, 0.05).triggered);
        EXPECT_FALSE(watcher.step(calm.view(), mapper, 0.14).triggered);
        EXPECT_TRUE(watcher.baseline_ready());

        petit::Image three_quad_arc = calm.clone();
        // 仅画前 24/32（0..270° 三个象限），第 4 象限全空 -> 75% 像素占比但不是完整闭环
        for (int i = 0; i < 24; ++i) {
            const double ang = (2.0 * 3.14159265358979323846 * i) / 32.0;
            const int px = static_cast<int>(std::lround(c.x + 72.0 * std::cos(ang)));
            const int py = static_cast<int>(std::lround(c.y + 72.0 * std::sin(ang)));
            three_quad_arc.fill_rect_bgr({px - 4, py - 4, 9, 9}, 75, 225, 250);
        }
        EXPECT_FALSE(petit::BiteDetector::detect_cast_button_gold_ring(three_quad_arc.view(), mapper));
        for (int k = 0; k < 4; ++k) {
            const auto r3 = watcher.step(three_quad_arc.view(), mapper, 0.20 + k * 0.033);
            EXPECT_FALSE(r3.triggered);
            EXPECT_EQ(r3.ring_quadrants, 3);
        }
    }
}

PETIT_TEST(WaitBiteDeadlineAndIdleProbeBudget) {
    struct RecClock final : public petit::IClock {
        double t = 0.0;
        std::vector<double> sleeps;
        double now_s() const override { return t; }
        void sleep_s(double s) override {
            if (s > 0.0) {
                sleeps.push_back(s);
                t += s;
            }
        }
    };
    struct DummyTouch final : public petit::ITouchBackend {
        int downs = 0;
        bool touch_down(int, int, int, int) override { ++downs; return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };
    struct CountingHud final : public petit::IHudProbe {
        int calls = 0;
        bool is_idle_hud(const petit::ImageView& f, const petit::CoordMapper&) override {
            ++calls;
            return !f.empty() && f.ptr(0, 0)[2] == 1;
        }
        bool is_rod_equipped(const petit::ImageView& f, const petit::CoordMapper& m) override {
            return is_idle_hud(f, m);
        }
    };
    struct FnFrames final : public petit::IFrameSource {
        explicit FnFrames(std::function<petit::Image()> f) : fn(std::move(f)) {}
        std::function<petit::Image()> fn;
        petit::Result<petit::Image> capture() override {
            return petit::Result<petit::Image>::success(fn());
        }
    };

    petit::CoordMapper mapper(1280, 720);
    const petit::Point c = mapper.cast_stick_center();
    auto make_frame = [&](bool idle, bool dim_bite) {
        petit::Image img(1280, 720, 3);
        img.fill_bgr(86, 63, 11);
        if (dim_bite) {
            draw_annulus_bgr(img, c.x, c.y, 58.0, 76.0, 75, 164, 174);
            draw_annulus_bgr(img, c.x, c.y, 100.0, 108.0, 78, 144, 137);
        }
        img.set_bgr(0, 0, 0, 0, idle ? 1 : 0);
        return img;
    };

    // 1. 30Hz Deadline 扣除 15ms 截屏耗时（仅睡 ~18.3ms）+ 1.0s 等咬窗口内 is_idle_hud 仅在提竿前调用 <= 1 次。
    {
        RecClock clk;
        DummyTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::BiteDetector bite;
        CountingHud hud;
        bool in_wait = false;
        int wait_caps = 0;
        int hud_calls_at_wait_start = 0;
        int hud_calls_at_bite = -1;
        std::size_t sleep_idx_at_wait_start = 0;
        std::size_t sleep_idx_at_bite = 0;
        bool stop_flag = false;

        FnFrames frames{[&]() {
            if (!in_wait) {
                if (tb.downs > 0) {
                    in_wait = true;
                    // 首帧由 cast_confirm 消费并返回 !idle（0ms 前置盲等）
                    return make_frame(false, false);
                }
                return make_frame(true, false);
            }
            if (wait_caps == 0) {
                hud_calls_at_wait_start = hud.calls;
                sleep_idx_at_wait_start = clk.sleeps.size();
            }
            ++wait_caps;
            // 模拟 15ms 真实截屏耗时
            clk.t += 0.015;
            if (wait_caps == 30) {
                hud_calls_at_bite = hud.calls;
                sleep_idx_at_bite = clk.sleeps.size();
                return make_frame(false, true);
            }
            if (wait_caps >= 31) {
                // 提竿进入收线首帧即停止，本用例专注验证 WaitBite 节拍与探针预算
                stop_flag = true;
                return make_frame(false, false);
            }
            return make_frame(false, false);
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;
        ctx.is_stopping = [&]() { return stop_flag; };

        petit::FixedFishingConfig cfg{};
        cfg.max_casts = 1;
        cfg.auto_aim = false;
        cfg.auto_eat = false;
        cfg.ocr_catch_name = false;
        cfg.cast_hold_s = 0.20;
        (void)petit::run_fixed_fishing(ctx, cfg);

        EXPECT_TRUE(wait_caps >= 30);
        // 等咬期间前 29 帧常规帧零次调用 is_idle_hud，仅第 30 帧触发提竿前按需校验 1 次！
        const int wait_idle_probes_before_bite = hud_calls_at_bite - hud_calls_at_wait_start;
        EXPECT_EQ(wait_idle_probes_before_bite, 0);
        EXPECT_TRUE((hud.calls - hud_calls_at_wait_start) <= 1);
        EXPECT_TRUE(sleep_idx_at_bite > sleep_idx_at_wait_start);
        int deadline_sleeps = 0;
        for (std::size_t i = sleep_idx_at_wait_start; i < sleep_idx_at_bite; ++i) {
            // 33.33ms - 15ms = 18.33ms，绝不是旧逻辑的 55.56ms 后置死睡！
            EXPECT_NEAR(clk.sleeps[i], petit::kWaitBiteFastPollS - 0.015, 0.002);
            ++deadline_sleeps;
        }
        EXPECT_EQ(deadline_sleeps, 29);
    }

    // 2. 定点抛竿后 0.15s 早咬钩：cast_confirm 取消前置 120ms 盲等，松手后 <= 0.20s 内立即提竿！
    {
        RecClock clk;
        DummyTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::BiteDetector bite;
        CountingHud hud;
        double release_t = -1.0;
        double bite_lift_t = -1.0;
        bool stop_flag = false;

        FnFrames frames{[&]() {
            if (tb.downs == 0) return make_frame(true, false);
            if (release_t < 0.0) {
                release_t = clk.now_s();
                return make_frame(false, false);
            }
            const double since_rel = clk.now_s() - release_t;
            if (since_rel >= 0.15) {
                if (tb.downs >= 2) {
                    bite_lift_t = clk.now_s();
                    stop_flag = true;
                }
                return make_frame(false, true);
            }
            return make_frame(false, false);
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;
        ctx.is_stopping = [&]() { return stop_flag; };

        petit::FixedFishingConfig cfg{};
        cfg.max_casts = 1;
        cfg.auto_aim = false;
        cfg.auto_eat = false;
        cfg.ocr_catch_name = false;
        cfg.cast_hold_s = 0.20;
        (void)petit::run_fixed_fishing(ctx, cfg);

        EXPECT_TRUE(release_t >= 0.0);
        EXPECT_TRUE(bite_lift_t >= release_t + 0.15);
        EXPECT_TRUE((bite_lift_t - release_t) <= 0.22);
    }
}

// 回归 (10c §5.2)：evaluate_bite_gate 支持 sample_cast_ring=false 跳过重复 252px 按钮环采样，同时保留浮标邻域门控。
PETIT_TEST(EvaluateBiteGateSkipsCastRingSamplingWhenDisabled) {
    petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
    img.fill_bgr(40, 80, 120);
    petit::CoordMapper mapper(1280, 720);

    const auto with_ring = petit::BiteDetector::evaluate_bite_gate(
        img.view(), mapper, petit::Point{640, 320}, /*sample_cast_ring=*/true);
    const auto without_ring = petit::BiteDetector::evaluate_bite_gate(
        img.view(), mapper, petit::Point{640, 320}, /*sample_cast_ring=*/false);

    EXPECT_TRUE(with_ring.sampled_pixels > without_ring.sampled_pixels);
    EXPECT_EQ(without_ring.gold_ring_ratio, 0.0);
    EXPECT_FALSE(without_ring.ring_confirmed);
    EXPECT_FALSE(without_ring.ring_triggered);
}
