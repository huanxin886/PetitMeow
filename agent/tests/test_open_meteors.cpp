#include "petit/task_open_meteors.hpp"

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "petit/png_loader.hpp"

namespace {

int g_failed = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
        ++g_failed;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

std::filesystem::path find_repo_resource_root() {
    if (const char* env_res = std::getenv("PETIT_REPO_RESOURCE_DIR"); env_res && *env_res) {
        const auto p1 = std::filesystem::path(env_res);
        if (std::filesystem::exists(p1 / "image/ui/meteor_flying.png")) return p1;
        const auto p2 = p1 / "resource";
        if (std::filesystem::exists(p2 / "image/ui/meteor_flying.png")) return p2;
    }
    for (const auto& cand : {
             std::filesystem::path("resource/resource"),
             std::filesystem::path("../resource/resource"),
             std::filesystem::path("../../resource/resource"),
             std::filesystem::path("../../../resource/resource"),
         }) {
        if (std::filesystem::exists(cand / "image/ui/meteor_flying.png")) return cand;
    }
    return {};
}

void blit_bgr(petit::Image& dst, const petit::Image& src, int ox, int oy) {
    for (int y = 0; y < src.height(); ++y) {
        for (int x = 0; x < src.width(); ++x) {
            if (ox + x < 0 || ox + x >= dst.width() || oy + y < 0 || oy + y >= dst.height()) continue;
            const auto* p = src.ptr(x, y);
            dst.set_bgr(ox + x, oy + y, p[0], p[1], p[2]);
        }
    }
}

class FakeClock : public petit::IClock {
public:
    double now_s() const override { return now_; }
    void sleep_s(double seconds) override { now_ += seconds; }
    double now_ = 0.0;
};

class FakeTouchBackend : public petit::ITouchBackend {
public:
    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int x, int y, int, int) override {
        clicks.push_back(petit::Point{x, y});
        if (on_click) on_click(x, y);
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override {
        ++swipes;
        return true;
    }
    std::vector<petit::Point> clicks;
    int swipes = 0;
    std::function<void(int, int)> on_click;
};

class MockMeteorScene : public petit::IFrameSource, public petit::IOcrProvider {
public:
    enum class State {
        BagConsumables,
        DetailFlying,
        DetailDrifting,
        Postcard,
        BackpackFullModal,
    };

    State state = State::BagConsumables;
    bool trigger_full_on_second = false;
    int open_count = 0;
    petit::Image bag_frame;
    petit::Image empty_bag_frame;
    petit::Point fly_slot{920, 120};
    petit::Point dri_slot{1020, 120};
    bool fly_present = true;
    bool dri_present = true;
    petit::Image fly_tpl;
    petit::Image dri_tpl;

    void rebuild_bag_frame() {
        bag_frame = empty_bag_frame.clone();
        if (fly_present) {
            blit_bgr(bag_frame, fly_tpl, fly_slot.x - fly_tpl.width() / 2, fly_slot.y - fly_tpl.height() / 2);
        }
        if (dri_present) {
            blit_bgr(bag_frame, dri_tpl, dri_slot.x - dri_tpl.width() / 2, dri_slot.y - dri_tpl.height() / 2);
        }
    }

    petit::Result<petit::Image> capture() override {
        rebuild_bag_frame();
        return petit::Result<petit::Image>::success(bag_frame.clone());
    }

    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        if (roi.x >= 800 && roi.y <= 20 && roi.h <= 100) {
            if (state == State::BagConsumables || state == State::DetailFlying || state == State::DetailDrifting) {
                return {petit::OcrHit{"消耗品", petit::Rect{860, 20, 80, 30}, 0.99}};
            }
            return {};
        }
        if (roi.x >= 500 && roi.x <= 600 && roi.y >= 150 && roi.y <= 200) {
            if (state == State::DetailFlying) {
                return {petit::OcrHit{"飞流星", petit::Rect{620, 210, 90, 30}, 0.99}};
            }
            if (state == State::DetailDrifting) {
                return {petit::OcrHit{"【漂流星】", petit::Rect{620, 210, 90, 30}, 0.99}};
            }
            return {};
        }
        if (roi.x >= 500 && roi.x <= 600 && roi.y >= 380 && roi.y <= 420) {
            if (state == State::DetailFlying || state == State::DetailDrifting) {
                return {petit::OcrHit{"打开", petit::Rect{680, 440, 80, 40}, 0.99}};
            }
            return {};
        }
        if (roi.x >= 250 && roi.x <= 350 && roi.y >= 80 && roi.y <= 140) {
            if (state == State::BackpackFullModal) {
                return {petit::OcrHit{"背包已满，无法继续打开", petit::Rect{420, 220, 300, 40}, 0.98}};
            }
            return {};
        }
        if (roi.x >= 350 && roi.x <= 420 && roi.y >= 320 && roi.y <= 360) {
            if (state == State::BackpackFullModal) {
                return {petit::OcrHit{"确定", petit::Rect{580, 420, 100, 40}, 0.99}};
            }
            return {};
        }
        if (roi.x >= 420 && roi.x <= 500 && roi.y >= 490 && roi.y <= 540) {
            if (state == State::Postcard) {
                return {petit::OcrHit{"领取", petit::Rect{590, 560, 100, 45}, 0.99}};
            }
            return {};
        }
        return {};
    }

    void handle_click(int x, int y) {
        if (state == State::BagConsumables) {
            if (fly_present && std::abs(x - fly_slot.x) <= 25 && std::abs(y - fly_slot.y) <= 25) {
                state = State::DetailFlying;
                return;
            }
            if (dri_present && std::abs(x - dri_slot.x) <= 25 && std::abs(y - dri_slot.y) <= 25) {
                state = State::DetailDrifting;
                return;
            }
        } else if (state == State::DetailFlying || state == State::DetailDrifting) {
            if (x >= 650 && x <= 780 && y >= 420 && y <= 500) {
                if (trigger_full_on_second && open_count >= 1) {
                    state = State::BackpackFullModal;
                    return;
                }
                if (state == State::DetailFlying) fly_present = false;
                if (state == State::DetailDrifting) dri_present = false;
                ++open_count;
                state = State::Postcard;
                return;
            }
        } else if (state == State::Postcard) {
            if (x >= 550 && x <= 720 && y >= 530 && y <= 630) {
                state = State::BagConsumables;
                return;
            }
        } else if (state == State::BackpackFullModal) {
            state = State::BagConsumables;
        }
    }
};

void test_config_parsing() {
    auto j = petit::JsonValue::object();
    j.set("meteor_types", petit::JsonValue("flying"));
    j.set("max_open", petit::JsonValue(20));
    auto cfg = petit::OpenMeteorsConfig::from_json(j);
    CHECK(cfg.meteor_types == petit::MeteorFilter::Flying);
    CHECK(cfg.max_open == 20);

    CHECK(petit::OpenMeteorsConfig::parse_meteor_types("drifting") == petit::MeteorFilter::Drifting);
    CHECK(petit::OpenMeteorsConfig::parse_meteor_types("all") == petit::MeteorFilter::All);
    CHECK(petit::OpenMeteorsConfig::parse_max_open(-5) == 0);
    CHECK(petit::OpenMeteorsConfig::parse_max_open(9999) == 500);
}

void test_ocr_classifiers() {
    CHECK(petit::classify_meteor_detail_title({{"飞流星", {}, 0.99}}) == petit::MeteorKind::Flying);
    CHECK(petit::classify_meteor_detail_title({{"「飛流星」", {}, 0.99}}) == petit::MeteorKind::Flying);
    CHECK(petit::classify_meteor_detail_title({{"【漂流星】", {}, 0.99}}) == petit::MeteorKind::Drifting);
    CHECK(!petit::classify_meteor_detail_title({{"飞流星碎片", {}, 0.99}}).has_value());
    CHECK(!petit::classify_meteor_detail_title({{"苹果", {}, 0.99}}).has_value());

    CHECK(petit::has_meteor_blocking_prompt({{"背包已满", {}, 0.95}}));
    CHECK(petit::has_meteor_blocking_prompt({{"背包空間不足，無法打開", {}, 0.95}}));
    CHECK(!petit::has_meteor_blocking_prompt({{"消耗品", {}, 0.95}}));
}

void test_detect_and_run_flow() {
    const std::filesystem::path res_root = find_repo_resource_root();
    CHECK(!res_root.empty());
    if (res_root.empty()) return;
    auto fly_res = petit::load_png_file(res_root / "image/ui/meteor_flying.png");
    auto dri_res = petit::load_png_file(res_root / "image/ui/meteor_drifting.png");
    CHECK(fly_res.ok() && !fly_res.value.empty());
    CHECK(dri_res.ok() && !dri_res.value.empty());
    if (!fly_res.ok() || !dri_res.ok()) return;

    const petit::Image fly_bgr = petit::to_bgr24(fly_res.value.view());
    const petit::Image dri_bgr = petit::to_bgr24(dri_res.value.view());

    petit::Image canvas(1280, 720, 3);
    canvas.fill_bgr(45, 50, 58);

    blit_bgr(canvas, fly_bgr, 900, 100);
    blit_bgr(canvas, dri_bgr, 1000, 100);

    const auto fly_v = fly_bgr.view();
    const auto dri_v = dri_bgr.view();
    const auto cands = petit::detect_meteors(canvas.view(), &fly_v, &dri_v, petit::MeteorFilter::All);
    CHECK(cands.size() == 2);
    if (cands.size() == 2) {
        CHECK(cands[0].kind == petit::MeteorKind::Flying);
        CHECK(std::abs(cands[0].center.x - (900 + fly_bgr.width() / 2)) <= 2);
        CHECK(cands[1].kind == petit::MeteorKind::Drifting);
        CHECK(std::abs(cands[1].center.x - (1000 + dri_bgr.width() / 2)) <= 2);
    }

    const auto fly_only = petit::detect_meteors(canvas.view(), &fly_v, &dri_v, petit::MeteorFilter::Flying);
    CHECK(fly_only.size() == 1 && fly_only[0].kind == petit::MeteorKind::Flying);

    {
        MockMeteorScene scene;
        scene.empty_bag_frame = petit::Image(1280, 720, 3);
        scene.empty_bag_frame.fill_bgr(45, 50, 58);
        scene.fly_tpl = fly_bgr.clone();
        scene.dri_tpl = dri_bgr.clone();

        FakeClock clk;
        FakeTouchBackend backend;
        backend.on_click = [&](int x, int y) { scene.handle_click(x, y); };
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));

        petit::TaskContext ctx;
        ctx.frames = &scene;
        ctx.ocr = &scene;
        ctx.touch = &guard;
        ctx.clock = &clk;

        petit::OpenMeteorsConfig cfg;
        cfg.meteor_types = petit::MeteorFilter::All;
        cfg.max_open = 2;

        const auto res = petit::run_open_meteors(ctx, cfg, &fly_bgr, &dri_bgr);
        CHECK(res.succeeded);
        CHECK(res.stop_reason == "max_open_reached");
        CHECK(res.opened_flying == 1);
        CHECK(res.opened_drifting == 1);
    }

    {
        MockMeteorScene scene;
        scene.empty_bag_frame = petit::Image(1280, 720, 3);
        scene.empty_bag_frame.fill_bgr(45, 50, 58);
        scene.fly_tpl = fly_bgr.clone();
        scene.dri_tpl = dri_bgr.clone();
        scene.trigger_full_on_second = true;

        FakeClock clk;
        FakeTouchBackend backend;
        backend.on_click = [&](int x, int y) { scene.handle_click(x, y); };
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));

        petit::TaskContext ctx;
        ctx.frames = &scene;
        ctx.ocr = &scene;
        ctx.touch = &guard;
        ctx.clock = &clk;

        petit::OpenMeteorsConfig cfg;
        cfg.meteor_types = petit::MeteorFilter::All;
        cfg.max_open = 0;

        const auto res = petit::run_open_meteors(ctx, cfg, &fly_bgr, &dri_bgr);
        CHECK(res.succeeded);
        CHECK(res.stop_reason == "backpack_full");
        CHECK(res.opened_flying == 1);
        CHECK(res.opened_drifting == 0);
    }
}

}  // namespace

int main() {
    test_config_parsing();
    test_ocr_classifiers();
    test_detect_and_run_flow();
    if (g_failed == 0) {
        std::cout << "[PASS] test_open_meteors: all checks passed\n";
        return 0;
    }
    std::cerr << "[FAIL] test_open_meteors: " << g_failed << " checks failed\n";
    return 1;
}
