#include "test_framework.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "petit/nav/island_cache.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/services/guard_policy.hpp"
#include "petit/services/tool_service.hpp"
#include "petit/tasks.hpp"

namespace {
using namespace petit;

class Hud final : public IHudProbe {
public:
    bool rod = false;
    bool is_idle_hud(const ImageView&, const CoordMapper&) override { return true; }
    bool is_rod_equipped(const ImageView&, const CoordMapper&) override { return rod; }
};

class OCR final : public IOcrProvider {
public:
    std::vector<OcrHit> hits;
    Rect queried{};
    std::vector<OcrHit> recognize(const ImageView&, const Rect& roi) override {
        queried = roi;
        return hits;
    }
};

class Fixture {
public:
    explicit Fixture(int width = 1280, int height = 720, Insets insets = {})
        : mapper(width, height, insets), frame(width, height, PixelFormat::BGR24, 37) {
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.ocr = &ocr;
        center = mapper.point("cast_button");
    }
    void action_label(std::string_view text, double score = 0.98) {
        ocr.hits = {{std::string(text), {center.x - 20, center.y + 40, 40, 14}, score}};
    }
    void paint_axe() {
        frame.fill_rect_bgr({center.x, center.y - 16, 4, 37}, 242, 242, 242);
        frame.fill_rect_bgr({center.x - 14, center.y - 16, 17, 11}, 242, 242, 242);
    }
    void paint_mobile_button_ring() {
        const double s = mapper.scale();
        const int r_lim = static_cast<int>(std::lround(46.0 * s));
        for (int dy = -r_lim; dy <= r_lim; ++dy) {
            for (int dx = -r_lim; dx <= r_lim; ++dx) {
                const double d = std::hypot(dx, dy) / s;
                const int x = center.x + dx;
                const int y = center.y + dy;
                if (x < 0 || x >= frame.width() || y < 0 || y >= frame.height()) continue;
                if (d >= 36.0 && d <= 44.0) {
                    frame.set_bgr(x, y, 185, 195, 205); // 按钮高光外环
                } else if (d < 36.0) {
                    frame.set_bgr(x, y, 78, 86, 94);    // 按钮半透明深色底盘
                }
            }
        }
    }
    bool ready() {
        services::ServiceContext sctx{};
        sctx.mapper = ctx.mapper;
        sctx.resolver = ctx.resolver;
        if (ctx.hud_probe != nullptr) {
            sctx.is_idle_hud = [this](const ImageView& v, const CoordMapper& m) {
                return ctx.hud_probe->is_idle_hud(v, m);
            };
            sctx.is_rod_equipped = [this](const ImageView& v, const CoordMapper& m) {
                return ctx.hud_probe->is_rod_equipped(v, m);
            };
        }
        if (ctx.ocr != nullptr) {
            sctx.ocr.recognize_fn = [this](const ImageView& v, const Rect& roi) {
                return ctx.ocr->recognize(v, roi);
            };
        }
        sctx.is_stopping = [this]() { return ctx.should_stop(); };
        perception::FramePerception fp;
        fp.reset_for_frame(frame.view(), ++seq);
        services::ToolService svc;
        return svc.probe_axe_ready(sctx, fp);
    }

    CoordMapper mapper;
    Image frame;
    TaskContext ctx;
    Hud hud;
    OCR ocr;
    Point center;
    std::uint64_t seq = 0;
};

PETIT_TEST(axe_exact_action_positive_and_rod_veto) {
    Fixture f;
    EXPECT_FALSE(f.ready());
    f.action_label("  砍树 ");
    EXPECT_TRUE(f.ready());
    EXPECT_TRUE(f.center.y > f.ocr.queried.y);
    f.ocr.hits.push_back({"钓竿", f.ocr.hits.front().box, 0.98});
    EXPECT_FALSE(f.ready());
    f.action_label("SWING AXE");
    EXPECT_TRUE(f.ready());
    f.hud.rod = true;
    EXPECT_FALSE(f.ready());
}

PETIT_TEST(axe_rejects_unknown_tool_low_confidence_and_outside_action_area) {
    Fixture f;
    f.action_label("砍树说明");
    EXPECT_FALSE(f.ready());
    f.action_label("砍树", 0.58);
    EXPECT_FALSE(f.ready());
    const Point wheel = f.mapper.point("tool_wheel");
    f.ocr.hits = {{"砍树", {wheel.x - 16, wheel.y - 5, 30, 15}, 0.99}};
    EXPECT_FALSE(f.ready());
    f.action_label("砍树");
    f.ctx.is_stopping = [] { return true; };
    EXPECT_FALSE(f.ready());
}

PETIT_TEST(axe_named_tool_needs_a_connected_blade_and_handle) {
    Fixture f;
    f.action_label("斧頭");
    EXPECT_FALSE(f.ready());
    f.frame.fill_rect_bgr({f.center.x, f.center.y - 16, 4, 37}, 242, 242, 242);
    EXPECT_FALSE(f.ready());
    f.paint_axe();
    EXPECT_TRUE(f.ready());
    // 纯平无轮廓背景上没有按钮圆环特征时，清空文字仍拒跑
    f.ocr.hits.clear();
    EXPECT_FALSE(f.ready());
    f.action_label("axe");
    f.ocr.hits.front().box.y = f.center.y - 5;
    EXPECT_FALSE(f.ready());
}

PETIT_TEST(axe_pure_icon_mobile_button_fallback_H07) {
    // [H-07] 移动端无文字纯图标圆形主动作钮（无校准图时通过按钮轮廓+非对称斧头几何兜底放行）
    Fixture f;
    f.paint_mobile_button_ring();
    // 只有圆形按钮无图标 -> false
    EXPECT_FALSE(f.ready());
    // 只有对称细棒（非斧头） -> false
    f.frame.fill_rect_bgr({f.center.x - 2, f.center.y - 16, 4, 36}, 242, 242, 242);
    EXPECT_FALSE(f.ready());

    // 圆形按钮 + 居中非对称斧头图标 + 无文字 -> true
    f.paint_mobile_button_ring();
    f.paint_axe();
    EXPECT_TRUE(f.ready());
    // 若同时检出其他动作词或已装钓竿 -> 仍安全拒绝
    f.action_label("拾取");
    EXPECT_FALSE(f.ready());
    f.ocr.hits.clear();
    f.hud.rod = true;
    EXPECT_FALSE(f.ready());
}

PETIT_TEST(axe_respects_safe_insets_display_scale_and_matching_frame_geometry) {
    Fixture f(2240, 1080, {150, 0, 150, 0});
    f.action_label("砍樹");
    EXPECT_TRUE(f.ready());
    f.mapper.update_frame_geometry(1920, 1080, {});
    EXPECT_FALSE(f.ready());
}

PETIT_TEST(axe_calibrated_mobile_template_requires_centered_match_and_cannot_override_rod_veto) {
    namespace fs = std::filesystem;
    Fixture f;
    f.paint_axe();
    const auto root = fs::temp_directory_path() /
        ("petit-axe-probe-" + std::to_string(reinterpret_cast<std::uintptr_t>(&f)));
    const auto override_path = root / "images" / "exploration" / "axe_action_mobile_720.png";
    EXPECT_TRUE(fs::create_directories(override_path.parent_path()));
    struct Cleanup {
        fs::path file;
        ~Cleanup() {
            std::error_code ec;
            fs::remove(file, ec);
            fs::remove(file.parent_path(), ec);
            fs::remove(file.parent_path().parent_path(), ec);
            fs::remove(file.parent_path().parent_path().parent_path(), ec);
        }
    } cleanup{override_path};
    const ResourceResolver resources({}, root);
    f.ctx.resolver = &resources;
    f.ctx.ocr = nullptr;
    EXPECT_FALSE(f.ready());
    const Rect crop{f.center.x - 21, f.center.y - 22, 42, 44};
    EXPECT_TRUE(nav::save_png_file(override_path, f.frame.subview(crop)).ok());
    EXPECT_TRUE(f.ready());
    f.hud.rod = true;
    EXPECT_FALSE(f.ready());
    f.hud.rod = false;
    Fixture wrong;
    wrong.ctx.resolver = &resources;
    wrong.paint_mobile_button_ring();
    wrong.frame.fill_rect_bgr({wrong.center.x + 15, wrong.center.y - 16, 4, 37}, 242, 242, 242);
    wrong.frame.fill_rect_bgr({wrong.center.x + 1, wrong.center.y - 16, 17, 11}, 242, 242, 242);
    // 存在校准覆盖图但未匹配时绝不绕过校准图走兜底
    EXPECT_FALSE(wrong.ready());
    {
        std::ofstream broken(override_path, std::ios::binary | std::ios::trunc);
        broken << "not a PNG";
    }
    EXPECT_FALSE(f.ready());
}

PETIT_TEST(axe_pure_icon_dimmed_warm_mobile_button_and_should_stop_guard) {
    // 1. 暗光/暖色调移动端纯图标斧头按钮（low=192 >= 188, peak-low=20 <= 30）：
    //    带按钮圆环时应正常放行；无按钮圆环或仅对称竖条时仍安全拒绝。
    Fixture f;
    f.paint_mobile_button_ring();
    f.frame.fill_rect_bgr({f.center.x, f.center.y - 16, 4, 37}, 192, 200, 212);
    f.frame.fill_rect_bgr({f.center.x - 14, f.center.y - 16, 17, 11}, 192, 200, 212);
    EXPECT_TRUE(f.ready());

    Fixture no_ring;
    no_ring.frame.fill_rect_bgr({no_ring.center.x, no_ring.center.y - 16, 4, 37}, 192, 200, 212);
    no_ring.frame.fill_rect_bgr({no_ring.center.x - 14, no_ring.center.y - 16, 17, 11}, 192, 200, 212);
    EXPECT_FALSE(no_ring.ready());

    // 2. 当任务已请求停止（should_stop() == true）时，校准模板匹配应立即中止并返回 false。
    namespace fs = std::filesystem;
    const auto root = fs::temp_directory_path() /
        ("petit-axe-stop-" + std::to_string(reinterpret_cast<std::uintptr_t>(&f)));
    const auto override_path = root / "images" / "exploration" / "axe_action_mobile_720.png";
    EXPECT_TRUE(fs::create_directories(override_path.parent_path()));
    struct Cleanup {
        fs::path file;
        ~Cleanup() {
            std::error_code ec;
            fs::remove(file, ec);
            fs::remove(file.parent_path(), ec);
            fs::remove(file.parent_path().parent_path(), ec);
            fs::remove(file.parent_path().parent_path().parent_path(), ec);
        }
    } cleanup{override_path};
    const ResourceResolver resources({}, root);
    Fixture stopped_f;
    stopped_f.paint_axe();
    stopped_f.ctx.resolver = &resources;
    stopped_f.ctx.ocr = nullptr;
    const Rect crop{stopped_f.center.x - 21, stopped_f.center.y - 22, 42, 44};
    EXPECT_TRUE(nav::save_png_file(override_path, stopped_f.frame.subview(crop)).ok());
    EXPECT_TRUE(stopped_f.ready());
    stopped_f.ctx.is_stopping = [] { return true; };
    EXPECT_FALSE(stopped_f.ready());
}

} // namespace
