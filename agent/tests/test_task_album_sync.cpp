#include "petit/task_album_sync.hpp"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "petit/json_lite.hpp"

namespace {

int g_failures = 0;

void expect_true(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

std::filesystem::path find_catalog_path() {
    if (const char* env_res = std::getenv("PETIT_REPO_RESOURCE_DIR"); env_res && *env_res) {
        auto p = std::filesystem::path(env_res) / "data" / "harvest_catalog.json";
        if (std::filesystem::exists(p)) return p;
        auto p2 = std::filesystem::path(env_res) / "resource" / "data" / "harvest_catalog.json";
        if (std::filesystem::exists(p2)) return p2;
    }
    for (const auto& rel : {
             std::filesystem::path("resource/resource/data/harvest_catalog.json"),
             std::filesystem::path("../resource/resource/data/harvest_catalog.json"),
             std::filesystem::path("../../resource/resource/data/harvest_catalog.json"),
         }) {
        if (std::filesystem::exists(rel)) return rel;
    }
    return {};
}

petit::Image make_solid_frame(int w, int h, std::uint8_t g) {
    petit::Image img(w, h, 3);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            auto* p = img.ptr(x, y);
            p[0] = 20;
            p[1] = g;
            p[2] = 20;
        }
    }
    return img;
}

class FakeClock final : public petit::IClock {
public:
    double now = 0.0;
    double now_s() const override { return now; }
    void sleep_s(double s) override { now += s; }
};

class MockTouch final : public petit::ITouchBackend {
public:
    int clicks = 0;
    int swipes = 0;
    std::vector<petit::Point> click_points;
    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int x, int y, int, int) override {
        ++clicks;
        click_points.push_back(petit::Point{x, y});
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override {
        ++swipes;
        return true;
    }
};

class SeqFrames final : public petit::IFrameSource {
public:
    std::vector<std::uint8_t> greens;
    std::size_t idx = 0;
    petit::Result<petit::Image> capture() override {
        const std::uint8_t g = greens.empty() ? 50 : greens[std::min(idx, greens.size() - 1)];
        ++idx;
        return petit::Result<petit::Image>::success(make_solid_frame(1280, 720, g));
    }
};

class SeqOcr final : public petit::IOcrProvider {
public:
    std::vector<std::vector<petit::OcrHit>> pages;
    std::size_t idx = 0;
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect&) override {
        if (pages.empty()) return {};
        const auto& out = pages[std::min(idx, pages.size() - 1)];
        ++idx;
        return out;
    }
};

} // namespace

int main() {
    const auto path = find_catalog_path();
    expect_true(!path.empty(), "harvest_catalog.json should exist");
    if (path.empty()) return 1;

    petit::HarvestCatalog cat;
    expect_true(cat.load_from_file(path).ok(), "catalog load should succeed");

    // 1. JSON 参数解析校验
    {
        const auto cfg = petit::AlbumSyncConfig::from_json(
            R"({"speed":2,"categories":"fish,shore","overwrite":true,"resume_category":"shore","resume_page":3})");
        expect_true(cfg.speed == 2, "speed should be 2");
        expect_true(cfg.categories.size() == 2 && cfg.categories[0] == "fish" && cfg.categories[1] == "shore",
                    "categories should parse fish,shore");
        expect_true(cfg.overwrite, "overwrite should be true");
        expect_true(cfg.resume_category == "shore" && cfg.resume_page == 3, "resume checkpoint parsed");
    }

    // 2. CoordMapper 锚点坐标验证（1280x720 像素级对齐）
    {
        petit::CoordMapper mapper(1280, 720);
        const auto fish_pt = petit::album_category_tab_point(mapper, "fish");
        const auto insect_pt = petit::album_category_tab_point(mapper, "insect");
        const auto shore_pt = petit::album_category_tab_point(mapper, "shore");
        expect_true(fish_pt.x == 582 && fish_pt.y == 44, "fish tab @ 1280x720");
        expect_true(insect_pt.x == 640 && insect_pt.y == 44, "insect tab @ 1280x720");
        expect_true(shore_pt.x == 696 && shore_pt.y == 44, "shore tab @ 1280x720");
    }

    // 3. 端到端扫描：翻页、去重、触底停止与 progress/done 指标上报
    {
        FakeClock clock;
        MockTouch touch;
        petit::TouchGuard guard(touch, petit::BackendCapability{});
        SeqFrames frames;
        frames.greens = {40, 120, 120, 120}; // 第 1 页变化，第 2-3 页静止触发触底
        std::string fish1, fish2;
        for (const auto& sp : cat.all()) {
            if (sp.kind == "fish") {
                if (fish1.empty()) fish1 = sp.name;
                else if (fish2.empty() && sp.name != fish1) {
                    fish2 = sp.name;
                    break;
                }
            }
        }
        SeqOcr ocr;
        ocr.pages = {
            {petit::OcrHit{fish1, petit::Rect{150, 200, 100, 24}, 0.94}},
            {petit::OcrHit{fish1, petit::Rect{150, 200, 100, 24}, 0.94},
             petit::OcrHit{fish2, petit::Rect{350, 200, 100, 24}, 0.92}},
            {petit::OcrHit{fish2, petit::Rect{350, 200, 100, 24}, 0.92}},
        };
        petit::CoordMapper mapper(1280, 720);
        std::vector<std::string> logs;

        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &guard;
        ctx.frames = &frames;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

        petit::AlbumSyncConfig cfg{};
        cfg.categories = {"fish"};
        cfg.boundary_repeats = 2;

        const auto res = petit::run_album_sync(ctx, cfg, &cat);
        expect_true(res.ok, "album sync should succeed");
        expect_true(res.categories_scanned == 1, "1 category scanned");
        expect_true(res.collected_names.size() == 2, "2 unique fish recognized");
        expect_true(touch.clicks == 1, "clicked fish tab once");

        bool saw_progress = false;
        bool saw_done = false;
        for (const auto& l : logs) {
            if (l.find("album_sync_progress") != std::string::npos) saw_progress = true;
            if (l.find("album_sync_done") != std::string::npos) saw_done = true;
        }
        expect_true(saw_progress && saw_done, "should emit progress and done metrics");
    }

    // 4. 断点续扫：resume_category="shore" 时跳过 fish 与 insect 不重翻
    {
        FakeClock clock;
        MockTouch touch;
        petit::TouchGuard guard(touch, petit::BackendCapability{});
        SeqFrames frames;
        frames.greens = {80, 80, 80};
        SeqOcr ocr;
        ocr.pages = {{petit::OcrHit{"盘鲍", petit::Rect{150, 200, 100, 24}, 0.95}}};
        petit::CoordMapper mapper(1280, 720);

        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &guard;
        ctx.frames = &frames;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;

        petit::AlbumSyncConfig cfg{};
        cfg.resume_category = "shore";
        cfg.boundary_repeats = 1;

        const auto res = petit::run_album_sync(ctx, cfg, &cat);
        expect_true(res.ok, "resumed sync should succeed");
        expect_true(res.categories_scanned == 1, "only shore scanned on resume");
        expect_true(touch.click_points.size() == 1 && touch.click_points[0].x == 696,
                    "should click shore tab directly without re-scanning fish/insect");
    }

    if (g_failures == 0) {
        std::cout << "[PASS] test_task_album_sync (all checks passed)\n";
        return 0;
    }
    std::cerr << "[FAIL] test_task_album_sync (" << g_failures << " failures)\n";
    return 1;
}
