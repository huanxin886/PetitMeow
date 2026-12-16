#include "test_framework.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/tasks.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/png_loader.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/touch_guard.hpp"

namespace fs = std::filesystem;

namespace {

struct TempDir {
    fs::path path;
    explicit TempDir(const std::string& tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("petit_agent_test_" + tag + "_" + std::to_string(stamp));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void write_text_file(const fs::path& p, const std::string& content) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

class RecordingTouchBackend final : public petit::ITouchBackend {
public:
    struct Event {
        std::string op;
        int contact = 0;
        int x = 0;
        int y = 0;
    };

    std::vector<Event> events;

    bool touch_down(int contact, int x, int y, int /*pressure*/) override {
        events.push_back({"down", contact, x, y});
        return true;
    }
    bool touch_move(int contact, int x, int y, int /*pressure*/) override {
        events.push_back({"move", contact, x, y});
        return true;
    }
    bool touch_up(int contact) override {
        events.push_back({"up", contact, 0, 0});
        return true;
    }
    bool click(int x, int y, int contact, int /*pressure*/) override {
        events.push_back({"click", contact, x, y});
        return true;
    }
    bool swipe(int x1, int y1, int /*x2*/, int /*y2*/, int /*duration_ms*/, int contact, int /*pressure*/) override {
        events.push_back({"swipe", contact, x1, y1});
        return true;
    }
};

} // namespace

PETIT_TEST(JsonLiteParseAndDump) {
    const std::string raw =
        R"({"name":"星布喵","esc":"a\nb\t\"\\","uni":"\u661f\uD83D\uDC31","num":-12.5e1,"int":42,"ok":true,"arr":[1,false,null]})";
    auto res = petit::parse_json(raw);
    EXPECT_TRUE(res.ok());
    const auto& obj = res.value;
    EXPECT_TRUE(obj.is_object());
    EXPECT_EQ(obj.find("name")->as_string(), std::string("星布喵"));
    EXPECT_EQ(obj.find("esc")->as_string(), std::string("a\nb\t\"\\"));
    EXPECT_EQ(obj.find("uni")->as_string(), std::string("星\xF0\x9F\x90\xB1"));
    EXPECT_NEAR(obj.find("num")->as_double(), -125.0, 1e-9);
    EXPECT_EQ(obj.find("int")->as_int(), 42);
    EXPECT_TRUE(obj.find("ok")->as_bool());
    EXPECT_EQ(obj.find("arr")->as_array().size(), std::size_t{3});

    auto rt = petit::parse_json(obj.dump());
    EXPECT_TRUE(rt.ok());
    EXPECT_EQ(rt.value.find("name")->as_string(), std::string("星布喵"));
    EXPECT_EQ(rt.value.find("int")->as_int(), 42);
}

PETIT_TEST(JsonLiteRejectsMalformed) {
    EXPECT_FALSE(petit::parse_json("").ok());
    EXPECT_FALSE(petit::parse_json("{bad:1}").ok());
    EXPECT_FALSE(petit::parse_json("{\"a\":01}").ok());
    EXPECT_FALSE(petit::parse_json("{\"a\":\"unterminated}").ok());
    EXPECT_FALSE(petit::parse_json("[1,2,]").ok());
    EXPECT_FALSE(petit::parse_json("true trailing").ok());
    EXPECT_FALSE(petit::parse_json("\"\\uD800\"").ok());

    std::string deep(100, '[');
    deep.append(100, ']');
    EXPECT_FALSE(petit::parse_json(deep).ok());
}

PETIT_TEST(PngLoaderRejectsCorruptAndReadsRealTemplates) {
    const std::uint8_t bad_bytes[] = {1, 2, 3, 4, 5, 6, 7, 8};
    EXPECT_FALSE(petit::decode_png_bytes(bad_bytes, sizeof(bad_bytes)).ok());
    EXPECT_FALSE(petit::load_png_file("nonexistent_petit_template.png").ok());

    const fs::path repo_res(PETIT_REPO_RESOURCE_DIR);
    const fs::path bite_path = repo_res / "image/fishing/bite_icon.png";
    EXPECT_TRUE(fs::exists(bite_path));
    {
        auto r = petit::load_png_file(bite_path);
        EXPECT_TRUE(r.ok());
        EXPECT_EQ(r.value.width(), 26);
        EXPECT_EQ(r.value.height(), 34);
        EXPECT_TRUE(r.value.channels() >= 3);
    }

    const fs::path quote_path = repo_res / "image/dialogue/bubble_quote.png";
    EXPECT_TRUE(fs::exists(quote_path));
    {
        auto r = petit::load_png_file(quote_path);
        EXPECT_TRUE(r.ok());
        EXPECT_EQ(r.value.width(), 31);
        EXPECT_EQ(r.value.height(), 21);
        EXPECT_EQ(r.value.channels(), 4);
    }

    const fs::path zero_path = repo_res / "image/exploration/food_zero_mask.png";
    EXPECT_TRUE(fs::exists(zero_path));
    {
        auto r = petit::load_png_file(zero_path);
        EXPECT_TRUE(r.ok());
        EXPECT_EQ(r.value.width(), 15);
        EXPECT_EQ(r.value.height(), 20);
    }

    const fs::path empty_path = repo_res / "image/exploration/food_empty.png";
    EXPECT_TRUE(fs::exists(empty_path));
    {
        auto r = petit::load_png_file(empty_path);
        EXPECT_TRUE(r.ok());
        EXPECT_EQ(r.value.width(), 33);
        EXPECT_EQ(r.value.height(), 30);
    }
}

PETIT_TEST(CoordMapperExact16x9AndWideNotchAndOverrides) {
    // 16:9 1280x720 像素级一致。
    petit::CoordMapper m720(1280, 720);
    EXPECT_NEAR(m720.scale(), 1.0, 1e-9);
    EXPECT_EQ(m720.roi("bite_search"), (petit::Rect{80, 40, 1120, 620}));
    EXPECT_EQ(m720.roi("red_line"), (petit::Rect{80, 100, 1120, 480}));
    EXPECT_EQ(m720.roi("fish_detect"), (petit::Rect{32, 92, 1216, 493}));
    EXPECT_EQ(m720.roi("rod_action"), (petit::Rect{1108, 304, 114, 112}));
    EXPECT_EQ(m720.roi("hunger_zero"), (petit::Rect{1078, 234, 46, 46}));
    EXPECT_EQ(m720.roi("food_slot"), (petit::Rect{1118, 210, 94, 94}));
    EXPECT_EQ(m720.roi("low_stamina_strip"), (petit::Rect{585, 192, 110, 38}));
    EXPECT_EQ(m720.roi("low_stamina_toast"), (petit::Rect{370, 180, 540, 62}));
    EXPECT_EQ(m720.roi("center_toast"), (petit::Rect{260, 110, 760, 250}));
    EXPECT_EQ(m720.roi("bubble_interior"), (petit::Rect{360, 535, 560, 145}));
    EXPECT_EQ(m720.roi("bubble_quote"), (petit::Rect{926, 480, 68, 50}));
    EXPECT_EQ(m720.roi("dialogue_choice"), (petit::Rect{670, 128, 430, 382}));
    EXPECT_EQ(m720.roi("top_right_hud"), (petit::Rect{830, 0, 450, 120}));
    EXPECT_EQ(m720.roi("dialogue_dots"), (petit::Rect{605, 662, 70, 33}));
    EXPECT_EQ(m720.roi("dialogue_arrow"), (petit::Rect{615, 682, 50, 36}));
    EXPECT_EQ(m720.roi("dialogue_text"), (petit::Rect{325, 520, 625, 145}));
    EXPECT_EQ(m720.roi("catch_toast"), (petit::Rect{55, 380, 220, 68}));
    EXPECT_EQ(m720.roi("overeat_choice"), (petit::Rect{650, 260, 560, 280}));
    EXPECT_EQ(m720.point("wheel_rod"), (petit::Point{1038, 63}));

    // 20:9 (2400x1080, scale=1.5)：右下锚点贴右边，底部居中保持水平居中。
    petit::CoordMapper m20_9(2400, 1080);
    EXPECT_NEAR(m20_9.scale(), 1.5, 1e-9);
    const auto rod_20 = m20_9.roi("rod_action");
    EXPECT_EQ(rod_20, (petit::Rect{2400 - 258, 1080 - 624, 171, 168}));
    const auto cont_20 = m20_9.point("dialogue_continue");
    EXPECT_EQ(cont_20, (petit::Point{1200, 930}));

    // 21:9 (2520x1080) + 挖孔安全区 (120, 0, 80, 0)。
    auto ins = petit::CoordMapper::parse_safe_insets("120, 0, 80, 0");
    EXPECT_TRUE(ins.ok());
    petit::CoordMapper m21_9(2520, 1080, ins.value);
    EXPECT_EQ(m21_9.safe_rect(), (petit::Rect{120, 0, 2320, 1080}));
    EXPECT_NEAR(m21_9.scale(), 1.5, 1e-9);
    // center_left catch_toast 从 safe.x=120 起算：120 + 55*1.5 = 202.5 -> 203
    const auto toast_21 = m21_9.roi("catch_toast");
    EXPECT_EQ(toast_21.x, 203);
    EXPECT_EQ(m21_9.roi("rod_action").x, 2440 - 258);
    EXPECT_FALSE(petit::CoordMapper::parse_safe_insets("10,20,30").ok());
    EXPECT_FALSE(petit::CoordMapper::parse_safe_insets("10,-1,0,0").ok());

    // Profile 增量覆写：default.json < <w>x<h>.json。
    TempDir tmp("coord");
    write_text_file(tmp.path / "overrides/profiles/default.json",
                    R"({"points":{"cast_button":{"anchor":"bottom_right","dx":-100,"dy":-50},"eat_button":{"anchor":"bottom_right","dx":-200,"dy":-100}}})");
    write_text_file(tmp.path / "overrides/profiles/2400x1080.json",
                    R"({"points":{"cast_button":{"anchor":"bottom_right","dx":-80,"dy":-40}}})");
    petit::ResourceResolver resolver(tmp.path / "resource", tmp.path / "overrides");
    auto loaded = m20_9.load_profiles(resolver);
    EXPECT_TRUE(loaded.ok());
    EXPECT_EQ(loaded.value.size(), std::size_t{2});
    EXPECT_EQ(m20_9.point("cast_button"), (petit::Point{2400 - 120, 1080 - 60}));
    EXPECT_EQ(m20_9.point("eat_button"), (petit::Point{2400 - 300, 1080 - 150}));
    // 未覆写的 ROI 保持不变。
    EXPECT_EQ(m20_9.roi("rod_action"), rod_20);

    // 校验仓库内 default_anchors.json 可正常解析。
    const fs::path preset = fs::path(PETIT_REPO_RESOURCE_DIR) / "presets/default_anchors.json";
    EXPECT_TRUE(fs::exists(preset));
    {
        petit::CoordMapper mp(1280, 720);
        EXPECT_TRUE(mp.apply_profile_file(preset).ok());
        EXPECT_EQ(mp.roi("rod_action"), (petit::Rect{1108, 304, 114, 112}));
        EXPECT_EQ(mp.roi("bubble_quote"), (petit::Rect{926, 480, 68, 50}));
        EXPECT_EQ(mp.roi("dialogue_text"), (petit::Rect{325, 520, 625, 145}));
    }
}

PETIT_TEST(CoordMapperVerticalScaleAndBottomAnchoredRoi) {
    // 1. 16:9 基准与 20:9 / 21:9 超宽屏：vertical_scale 恒为 1.0，bottom_anchored_roi 不膨胀原精确 ROI。
    petit::CoordMapper m16_9(1280, 720);
    EXPECT_NEAR(m16_9.vertical_scale(), 1.0, 1e-9);
    EXPECT_EQ(m16_9.bottom_anchored_roi("bubble_interior", 0), (petit::Rect{360, 535, 560, 145}));
    EXPECT_EQ(m16_9.bottom_anchored_roi("bubble_quote", 4), m16_9.roi("bubble_quote"));
    EXPECT_EQ(m16_9.bottom_anchored_roi("dialogue_text", 4), m16_9.roi("dialogue_text"));
    EXPECT_TRUE(m16_9.bottom_anchored_roi("nonexistent_slot", 4).empty());

    petit::CoordMapper m20_9(2400, 1080);
    EXPECT_NEAR(m20_9.vertical_scale(), 1.0, 1e-9);
    EXPECT_EQ(m20_9.bottom_anchored_roi("bubble_quote", 4), m20_9.roi("bubble_quote"));
    EXPECT_EQ(m20_9.bottom_anchored_roi("dialogue_text", 4), m20_9.roi("dialogue_text"));

    petit::CoordMapper m21_9(2520, 1080, petit::Insets{120, 0, 80, 0});
    EXPECT_NEAR(m21_9.vertical_scale(), 1.0, 1e-9);

    // 2. 16:10 720p (1152x720, scale=1.0, vertical_scale=0.9)。
    petit::CoordMapper m16_10_720(1152, 720);
    EXPECT_NEAR(m16_10_720.scale(), 1.0, 1e-9);
    EXPECT_NEAR(m16_10_720.vertical_scale(), 0.9, 1e-9);
    EXPECT_EQ(m16_10_720.bottom_anchored_roi("bubble_interior", 0), (petit::Rect{296, 554, 560, 130}));
    EXPECT_EQ(m16_10_720.bottom_anchored_roi("bubble_quote", 4), (petit::Rect{862, 500, 68, 53}));
    EXPECT_EQ(m16_10_720.bottom_anchored_roi("dialogue_dots_geom", 3), (petit::Rect{546, 668, 62, 26}));
    EXPECT_EQ(m16_10_720.bottom_anchored_roi("dialogue_dots", 4), (petit::Rect{541, 664, 70, 38}));
    EXPECT_EQ(m16_10_720.bottom_anchored_roi("dialogue_arrow", 4), (petit::Rect{551, 682, 50, 38}));
    EXPECT_EQ(m16_10_720.bottom_anchored_roi("dialogue_text", 4), (petit::Rect{261, 536, 625, 139}));

    // 3. 16:10 高分平板 (2560x1600, scale=1600/720, vertical_scale=0.9, pad_y_720=4 -> 9px)。
    petit::CoordMapper m16_10_hi(2560, 1600);
    EXPECT_NEAR(m16_10_hi.scale(), 1600.0 / 720.0, 1e-9);
    EXPECT_NEAR(m16_10_hi.vertical_scale(), 0.9, 1e-9);
    EXPECT_EQ(m16_10_hi.bottom_anchored_roi("bubble_interior", 0), (petit::Rect{658, 1230, 1244, 290}));
    EXPECT_EQ(m16_10_hi.bottom_anchored_roi("bubble_quote", 4), (petit::Rect{1916, 1111, 151, 118}));

    // 4. 4:3 (960x720 -> 0.75)、极窄屏钳位 (0.5) 及底部安全区内缩锚定。
    petit::CoordMapper m4_3(960, 720);
    EXPECT_NEAR(m4_3.vertical_scale(), 0.75, 1e-9);
    petit::CoordMapper m_narrow(400, 1000);
    EXPECT_NEAR(m_narrow.vertical_scale(), 0.5, 1e-9);
    petit::CoordMapper m16_10_inset(1152, 760, petit::Insets{0, 0, 0, 40});
    EXPECT_NEAR(m16_10_inset.vertical_scale(), 0.9, 1e-9);
    EXPECT_EQ(m16_10_inset.bottom_anchored_roi("bubble_interior", 0), (petit::Rect{296, 554, 560, 130}));

    // 5. 静态 scale_bottom_anchored_roi 边界行为。
    EXPECT_TRUE(petit::CoordMapper::scale_bottom_anchored_roi({10, 20, 0, 10}, 720, 720, 0.9, 4).empty());
    EXPECT_EQ(petit::CoordMapper::scale_bottom_anchored_roi({360, 535, 560, 145}, 720, 720, 1.0, 0),
              (petit::Rect{360, 535, 560, 145}));
    EXPECT_EQ(petit::CoordMapper::scale_bottom_anchored_roi({360, 535, 560, 145}, 720, 720, 0.9, 0),
              (petit::Rect{360, 554, 560, 130}));
    EXPECT_EQ(petit::CoordMapper::scale_bottom_anchored_roi({615, 682, 50, 36}, 720, 720, 0.9, 4),
              (petit::Rect{615, 682, 50, 38}));
}

PETIT_TEST(ResourceResolverLayerPriorityAndTraversalGuard) {
    TempDir tmp("res");
    const fs::path res_img = (tmp.path / "resource/image/fishing/bite_icon.png").lexically_normal();
    const fs::path ov_img = (tmp.path / "overrides/images/fishing/bite_icon.png").lexically_normal();
    const fs::path res_model = (tmp.path / "resource/model/detect/fishing/fish_det.onnx").lexically_normal();
    const fs::path ov_model = (tmp.path / "overrides/model/detect/fishing/fish_det.onnx").lexically_normal();
    const fs::path res_preset = (tmp.path / "resource/presets/default.json").lexically_normal();
    const fs::path ov_prof = (tmp.path / "overrides/profiles/default.json").lexically_normal();
    write_text_file(res_img, "base");
    write_text_file(res_model, "base_m");
    write_text_file(res_preset, "{}");

    petit::ResourceResolver rr(tmp.path / "resource", tmp.path / "overrides");
    EXPECT_EQ(rr.resolve_image("fishing/bite_icon.png").value(), res_img);
    EXPECT_EQ(rr.resolve_model("detect/fishing/fish_det.onnx").value(), res_model);
    EXPECT_EQ(rr.resolve_profile("default.json").value(), res_preset);

    write_text_file(ov_img, "override");
    write_text_file(ov_model, "override_m");
    write_text_file(ov_prof, "{}");
    EXPECT_EQ(rr.resolve_image("fishing/bite_icon.png").value(), ov_img);
    EXPECT_EQ(rr.resolve_model("detect/fishing/fish_det.onnx").value(), ov_model);
    EXPECT_EQ(rr.resolve_profile("default.json").value(), ov_prof);

    // 路径穿越必须被拒绝。
    EXPECT_FALSE(rr.resolve_image("../secret.txt").has_value());
    EXPECT_FALSE(rr.resolve_image("fishing/../../secret.txt").has_value());
    EXPECT_FALSE(rr.resolve_image("").has_value());
}

PETIT_TEST(TouchGuardRaiiExceptionAndAccessibilityDowngrade) {
    RecordingTouchBackend backend;
    const auto shizuku_cap = petit::capability_for_backend(petit::BackendMode::Shizuku);
    EXPECT_EQ(shizuku_cap.max_contacts, 5);
    // 占空比（按住/(按住+松开)）决定收线速度，太低会让大鱼拖到断线：
    // 0.155/0.045 → 77.5%，接近拉线效率上限。
    EXPECT_NEAR(shizuku_cap.red_tap_pulse_s, 0.155, 1e-6);
    EXPECT_NEAR(shizuku_cap.red_release_s, 0.045, 1e-6);
    const double shizuku_duty = shizuku_cap.red_tap_pulse_s /
                                (shizuku_cap.red_tap_pulse_s + shizuku_cap.red_release_s);
    EXPECT_TRUE(shizuku_duty >= 0.70);
    const auto ax_cap = petit::capability_for_backend(petit::BackendMode::Accessibility);
    const double ax_duty =
        ax_cap.red_tap_pulse_s / (ax_cap.red_tap_pulse_s + ax_cap.red_release_s);
    EXPECT_TRUE(ax_duty >= 0.65);  // 无障碍后端有手势队列开销，留一点余量但也要够快

    bool caught = false;
    try {
        petit::TouchGuard guard(backend, shizuku_cap);
        EXPECT_TRUE(guard.down(0, 100, 200));
        EXPECT_TRUE(guard.down(2, 300, 400));
        EXPECT_FALSE(guard.down(5, 1, 1)); // 超出 0..4
        EXPECT_EQ(guard.active_count(), 2);
        throw std::runtime_error("simulated crash");
    } catch (const std::runtime_error&) {
        caught = true;
    }
    EXPECT_TRUE(caught);
    // 析构时必须释放 contact 0 与 2。
    int up0 = 0, up2 = 0;
    for (const auto& ev : backend.events) {
        if (ev.op == "up" && ev.contact == 0) ++up0;
        if (ev.op == "up" && ev.contact == 2) ++up2;
    }
    EXPECT_EQ(up0, 1);
    EXPECT_EQ(up2, 1);

    // 急停释放并阻止后续 down。
    backend.events.clear();
    petit::TouchGuard guard2(backend, shizuku_cap);
    EXPECT_TRUE(guard2.down(1, 50, 60));
    guard2.emergency_stop();
    EXPECT_EQ(guard2.active_count(), 0);
    EXPECT_FALSE(guard2.down(0, 10, 10));
    EXPECT_FALSE(guard2.click(10, 10));

    // Accessibility 保守能力：单指 + 150ms / 60ms（占空比 71%，低于 Shizuku 但足够拉得动大鱼）。
    const auto a11y_cap = petit::capability_for_backend(petit::BackendMode::Accessibility);
    EXPECT_EQ(a11y_cap.max_contacts, 1);
    EXPECT_FALSE(a11y_cap.high_freq_touch);
    EXPECT_NEAR(a11y_cap.red_tap_pulse_s, 0.150, 1e-6);
    EXPECT_NEAR(a11y_cap.red_release_s, 0.060, 1e-6);
    petit::TouchGuard guard_a11y(backend, a11y_cap);
    EXPECT_TRUE(guard_a11y.down(0, 10, 20));
    EXPECT_FALSE(guard_a11y.down(1, 30, 40));
}

int main(int argc, char** argv) {
    const std::string arg1 = (argc > 1 && argv[1] != nullptr) ? std::string(argv[1]) : std::string{};
    int shard_idx = -1, shard_cnt = 1;
    std::string filter;
    if (arg1.rfind("--shard=", 0) == 0) {
        const auto slash = arg1.find('/', 8);
        if (slash != std::string::npos) {
            shard_idx = std::stoi(arg1.substr(8, slash - 8));
            shard_cnt = std::max(1, std::stoi(arg1.substr(slash + 1)));
        }
    } else {
        filter = arg1;
    }
    int passed = 0;
    int failed = 0;
    const auto& reg = petit::test::registry();
    for (std::size_t idx = 0; idx < reg.size(); ++idx) {
        if (shard_idx >= 0 && static_cast<int>(idx % static_cast<std::size_t>(shard_cnt)) != shard_idx) continue;
        const auto& tc = reg[idx];
        if (!filter.empty() && tc.name.find(filter) == std::string::npos) continue;
        try {
            tc.fn();
            std::cout << "[PASS] " << tc.name << "\n";
            ++passed;
        } catch (const std::exception& e) {
            std::cerr << "[FAIL] " << tc.name << ": " << e.what() << "\n";
            ++failed;
        } catch (...) {
            std::cerr << "[FAIL] " << tc.name << ": unknown exception\n";
            ++failed;
        }
    }
    std::cout << "\nSummary: " << passed << " passed, " << failed << " failed (total "
              << (passed + failed) << ")\n";
    return failed == 0 ? 0 : 1;
}

PETIT_TEST(CatchToastCropMatchesFullFrameRoi) {
    // 收线末段只缓存弹窗那一块：裁剪坐标与全帧坐标必须逐像素等价，
    // 否则 OCR 会静默读错区域（渔获名识别失败但不报错）
    petit::Image frame(200, 160, 3);
    frame.fill_rect_bgr({0, 0, 200, 160}, 10, 20, 30);
    frame.fill_rect_bgr({50, 30, 20, 10}, 200, 100, 50);

    const petit::Rect primary{80, 50, 60, 40};
    const petit::Rect crop = petit::catch_toast_capture_roi(primary, 200, 160);
    EXPECT_TRUE(crop.x >= 0 && crop.y >= 0);
    EXPECT_TRUE(crop.x + crop.w <= 200 && crop.y + crop.h <= 160);
    EXPECT_TRUE(crop.w >= primary.w && crop.h >= primary.h);

    const petit::Image cropped = frame.crop(crop);
    EXPECT_EQ(cropped.width(), crop.w);
    EXPECT_EQ(cropped.height(), crop.h);

    const petit::Rect roi{90, 60, 30, 20};
    const petit::Rect local = petit::roi_in_crop(roi, crop);
    bool same = true;
    for (int y = 0; y < roi.h && same; ++y) {
        const std::uint8_t* a = frame.view().ptr(roi.x, roi.y + y);
        const std::uint8_t* b = cropped.view().ptr(local.x, local.y + y);
        for (int x = 0; x < roi.w * 3; ++x) {
            if (a[x] != b[x]) {
                same = false;
                break;
            }
        }
    }
    EXPECT_TRUE(same);
}

PETIT_TEST(CoordMapperScaleSafeInsetsAndBottomAnchoredEatButton) {
    // 1. 物理 1264p 安全区等比缩放到 720p / 1080p / 同分辨率及无参考短边兼容路径。
    const petit::Insets phys{110, 0, 0, 0};
    EXPECT_EQ(petit::CoordMapper::scale_safe_insets(phys, 1600, 720, 0), phys);
    EXPECT_EQ(petit::CoordMapper::scale_safe_insets(phys, 2780, 1264, 1264), phys);
    EXPECT_EQ(petit::CoordMapper::scale_safe_insets(phys, 1600, 720, 1264), (petit::Insets{63, 0, 0, 0}));
    EXPECT_EQ(petit::CoordMapper::scale_safe_insets(phys, 2400, 1080, 1264), (petit::Insets{94, 0, 0, 0}));

    // 2. 16:9 (720p/1080p) 与 20:9 宽屏下 bottom_anchored_point("eat_button") 与 point() 逐像素一致。
    petit::CoordMapper m720(1280, 720);
    EXPECT_EQ(m720.bottom_anchored_point("eat_button"), (petit::Point{1165, 257}));
    EXPECT_EQ(m720.bottom_anchored_point("eat_button"), m720.point("eat_button"));

    petit::CoordMapper m1080(1920, 1080);
    EXPECT_EQ(m1080.bottom_anchored_point("eat_button"), (petit::Point{1748, 386}));
    EXPECT_EQ(m1080.bottom_anchored_point("eat_button"), m1080.point("eat_button"));

    const auto scaled_20_9 = petit::CoordMapper::scale_safe_insets(phys, 2400, 1080, 1264);
    petit::CoordMapper m20_9(2400, 1080, scaled_20_9);
    EXPECT_EQ(m20_9.safe_rect(), (petit::Rect{94, 0, 2306, 1080}));
    EXPECT_EQ(m20_9.bottom_anchored_point("eat_button"), (petit::Point{2228, 386}));

    // 3. 16:10 (1152x720, vertical_scale=0.9) 下 eat_button 跟随底部压缩并居中于 food_slot。
    petit::CoordMapper m16_10(1152, 720);
    const auto eat_16_10 = m16_10.bottom_anchored_point("eat_button");
    const auto slot_16_10 = m16_10.bottom_anchored_roi("food_slot", 0);
    EXPECT_EQ(eat_16_10, (petit::Point{1037, 303}));
    EXPECT_TRUE(eat_16_10.x >= slot_16_10.x && eat_16_10.x < slot_16_10.right());
    EXPECT_TRUE(eat_16_10.y >= slot_16_10.y && eat_16_10.y < slot_16_10.bottom());
}

// 02-21：宽屏 20:9 纯黑首帧（blankIfVacant）绝不锁死 184px 假黑边，且首张可见帧到达后自动稳定几何与锚点。
PETIT_TEST(Astra0221WidescreenBlankFirstFrameDoesNotLockFakePillarbox) {
    // 1. 1600x720 纯黑首帧：中央无可见内容，detect_pillarbox_insets 必须原样保留 base 安全区。
    petit::Image blank_20_9(1600, 720, petit::PixelFormat::BGR24, 0);
    EXPECT_FALSE(petit::CoordMapper::has_visible_central_content(blank_20_9.view()));
    EXPECT_EQ(petit::CoordMapper::detect_pillarbox_insets(blank_20_9.view()), (petit::Insets{0, 0, 0, 0}));
    const petit::Insets user_base{48, 0, 0, 0};
    EXPECT_EQ(petit::CoordMapper::detect_pillarbox_insets(blank_20_9.view(), user_base), user_base);

    // 2. 全黑首帧 -> 后续 1600x720 真 160px 左右黑边帧：首帧不锁死、真帧到达后一次性稳定为 {160,0,160,0}。
    {
        petit::CoordMapper mapper(1280, 720);
        petit::ViewportGeometrySettler settler{};
        EXPECT_TRUE(settler.observe_frame(blank_20_9.view(), mapper));
        EXPECT_FALSE(settler.settled);
        EXPECT_EQ(mapper.safe_insets(), (petit::Insets{0, 0, 0, 0}));
        EXPECT_EQ(mapper.safe_rect(), (petit::Rect{0, 0, 1600, 720}));

        petit::Image true_pillar(1600, 720, petit::PixelFormat::BGR24, 0);
        true_pillar.fill_rect_bgr({160, 0, 1280, 720}, 85, 130, 70);
        EXPECT_TRUE(petit::CoordMapper::has_visible_central_content(true_pillar.view()));
        EXPECT_TRUE(settler.observe_frame(true_pillar.view(), mapper));
        EXPECT_TRUE(settler.settled);
        EXPECT_EQ(mapper.safe_insets(), (petit::Insets{160, 0, 160, 0}));
        EXPECT_EQ(mapper.safe_rect(), (petit::Rect{160, 0, 1280, 720}));
        EXPECT_EQ(mapper.map_point({petit::Anchor::TopLeft, 60.0, 40.0}), (petit::Point{220, 40}));
        EXPECT_EQ(mapper.map_point({petit::Anchor::Center, 0.0, 0.0}), (petit::Point{800, 360}));
        EXPECT_EQ(mapper.map_point({petit::Anchor::TopRight, -60.0, 40.0}), (petit::Point{1380, 40}));
    }

    // 3. 全黑首帧 -> 后续 1600x720 全宽无黑边帧：稳定为 {0,0,0,0}，左右锚点不发生 184px 假内偏！
    {
        petit::CoordMapper mapper(1280, 720);
        petit::ViewportGeometrySettler settler{};
        (void)settler.observe_frame(blank_20_9.view(), mapper);
        EXPECT_FALSE(settler.settled);

        petit::Image full_wide(1600, 720, petit::PixelFormat::BGR24, 0);
        full_wide.fill_bgr(70, 125, 95);
        EXPECT_FALSE(settler.observe_frame(full_wide.view(), mapper));
        EXPECT_TRUE(settler.settled);
        EXPECT_EQ(mapper.safe_insets(), (petit::Insets{0, 0, 0, 0}));
        EXPECT_EQ(mapper.map_point({petit::Anchor::TopLeft, 60.0, 40.0}), (petit::Point{60, 40}));
        EXPECT_EQ(mapper.map_point({petit::Anchor::TopRight, -60.0, 40.0}), (petit::Point{1540, 40}));
    }

    // 4. 21:9 超宽屏真大黑边（2520x1080 两侧各 300px 黑边 + 中央可见内容）：不被误杀！
    {
        petit::Image ultrawide(2520, 1080, petit::PixelFormat::BGR24, 0);
        ultrawide.fill_rect_bgr({300, 0, 1920, 1080}, 80, 120, 160);
        const auto ins = petit::CoordMapper::detect_pillarbox_insets(ultrawide.view());
        EXPECT_EQ(ins.left, 300);
        EXPECT_EQ(ins.right, 300);
    }
}

// 02-22：校准 profile JSON 中途解析失败时，refHeight / points / rois 必须原子回滚零污染。
PETIT_TEST(Astra0222ApplyProfileJsonAtomicRollbackOnPartialFailure) {
    petit::CoordMapper mapper(1280, 720);
    const double orig_ref_h = mapper.profile_ref_height();
    const petit::Point orig_cast = mapper.point("cast_button");
    const petit::Rect orig_dlg = mapper.roi("center_dialog");

    // 有效 refHeight(1080) + 有效 points(cast_button) + 后半段损坏 rois(缺 w/h) -> 必须全部回滚！
    const std::string bad_roi_json = R"({
        "refHeight": 1080,
        "points": {
            "cast_button": { "anchor": "top_left", "dx": 150, "dy": 150 },
            "temp_new_pt": { "anchor": "center", "dx": 10, "dy": 20 }
        },
        "rois": {
            "center_dialog": { "anchor": "center", "x": -100, "y": -100, "w": 200, "h": 200 },
            "broken_roi": { "anchor": "center", "x": 10, "y": 20 }
        }
    })";
    const auto res = mapper.apply_profile_json(bad_roi_json);
    EXPECT_FALSE(res.ok());
    EXPECT_NEAR(mapper.profile_ref_height(), orig_ref_h, 1e-9);
    EXPECT_EQ(mapper.point("cast_button"), orig_cast);
    EXPECT_FALSE(mapper.has_point("temp_new_pt"));
    EXPECT_EQ(mapper.roi("center_dialog"), orig_dlg);
    EXPECT_FALSE(mapper.has_roi("broken_roi"));

    // 合法 JSON 仍正常提交。
    const std::string ok_json = R"({
        "refHeight": 1080,
        "points": {
            "cast_button": { "anchor": "top_left", "dx": 150, "dy": 150 }
        }
    })";
    EXPECT_TRUE(mapper.apply_profile_json(ok_json).ok());
    EXPECT_NEAR(mapper.profile_ref_height(), 1080.0, 1e-9);
    EXPECT_EQ(mapper.point("cast_button"), (petit::Point{100, 100}));
}

// 竖屏内嵌横屏（720x1584）上下黑边自动适配 + 竖屏启动页旋转横屏/同尺寸黑边跃迁解除永久锁死。
PETIT_TEST(CoordMapperPortraitLetterboxAndRotationResettling) {
    // 1. 720x1584 竖屏内嵌 16:9 横屏游戏画面（居中 720x406，上下各 589px 黑边）：
    //    detect_pillarbox_insets 必须剥离上下纯黑边，使 title_btn 落在内容区而非下方黑边。
    {
        petit::Image portrait_letterbox(720, 1584, petit::PixelFormat::BGR24, 0);
        portrait_letterbox.fill_rect_bgr({0, 589, 720, 406}, 90, 140, 110);
        const auto ins = petit::CoordMapper::detect_pillarbox_insets(portrait_letterbox.view());
        EXPECT_EQ(ins, (petit::Insets{0, 589, 0, 589}));

        petit::CoordMapper mapper(720, 1584, ins);
        EXPECT_EQ(mapper.safe_rect(), (petit::Rect{0, 589, 720, 406}));
        const petit::Rect title_roi = mapper.roi("title_btn");
        EXPECT_TRUE(title_roi.y >= 589 && title_roi.bottom() <= 995);
    }

    // 2. 普通竖屏页面（仅顶部 36px 黑色状态栏，内容区仍是竖屏比例）：绝不误裁 letterbox。
    {
        petit::Image normal_portrait(720, 1584, petit::PixelFormat::BGR24, 0);
        normal_portrait.fill_rect_bgr({0, 36, 720, 1548}, 220, 224, 228);
        EXPECT_EQ(petit::CoordMapper::detect_pillarbox_insets(normal_portrait.view()), (petit::Insets{0, 0, 0, 0}));
    }

    // 3. 竖屏启动页首帧（中央非黑）-> 竖屏内嵌横屏 -> 旋转进入 1600x720 带 160px 左右黑边横屏：
    //    首帧绝不永久锁死 settled，旋屏与内容区跃迁均必须正确重定标。
    {
        petit::CoordMapper mapper(1280, 720);
        petit::ViewportGeometrySettler settler{};
        bool size_changed = false;
        bool scale_changed = false;

        petit::Image portrait_splash(720, 1584, petit::PixelFormat::BGR24, 0);
        portrait_splash.fill_bgr(240, 240, 240);
        EXPECT_TRUE(settler.observe_frame(portrait_splash.view(), mapper, &size_changed, &scale_changed));
        EXPECT_TRUE(size_changed);
        EXPECT_FALSE(settler.settled); // 竖屏首帧严禁锁死
        EXPECT_EQ(mapper.frame_width(), 720);
        EXPECT_EQ(mapper.frame_height(), 1584);

        petit::Image portrait_game(720, 1584, petit::PixelFormat::BGR24, 0);
        portrait_game.fill_rect_bgr({0, 589, 720, 406}, 80, 130, 100);
        EXPECT_TRUE(settler.observe_frame(portrait_game.view(), mapper, &size_changed, &scale_changed));
        EXPECT_FALSE(size_changed);
        EXPECT_TRUE(scale_changed);
        EXPECT_FALSE(settler.settled);
        EXPECT_EQ(mapper.safe_insets(), (petit::Insets{0, 589, 0, 589}));

        petit::Image landscape_pillar(1600, 720, petit::PixelFormat::BGR24, 0);
        landscape_pillar.fill_rect_bgr({160, 0, 1280, 720}, 85, 130, 70);
        EXPECT_TRUE(settler.observe_frame(landscape_pillar.view(), mapper, &size_changed, &scale_changed));
        EXPECT_TRUE(size_changed);
        EXPECT_TRUE(scale_changed);
        EXPECT_TRUE(settler.settled);
        EXPECT_EQ(mapper.frame_width(), 1600);
        EXPECT_EQ(mapper.frame_height(), 720);
        EXPECT_EQ(mapper.safe_insets(), (petit::Insets{160, 0, 160, 0}));
        EXPECT_EQ(mapper.safe_rect(), (petit::Rect{160, 0, 1280, 720}));

        // 稳定态下瞬时全黑过场不得清空或抖动几何。
        petit::Image black_cut(1600, 720, petit::PixelFormat::BGR24, 0);
        EXPECT_FALSE(settler.observe_frame(black_cut.view(), mapper, &size_changed, &scale_changed));
        EXPECT_EQ(mapper.safe_insets(), (petit::Insets{160, 0, 160, 0}));

        // 同尺寸从带黑边过场跃迁为全宽横屏画面（内容区显著变化 >= 24px）必须重定标。
        petit::Image landscape_full(1600, 720, petit::PixelFormat::BGR24, 0);
        landscape_full.fill_bgr(70, 125, 95);
        EXPECT_TRUE(settler.observe_frame(landscape_full.view(), mapper, &size_changed, &scale_changed));
        EXPECT_FALSE(size_changed);
        EXPECT_EQ(mapper.safe_insets(), (petit::Insets{0, 0, 0, 0}));
        EXPECT_EQ(mapper.safe_rect(), (petit::Rect{0, 0, 1600, 720}));
    }
}
