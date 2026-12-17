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
    struct SwipeRec {
        int x1, y1, x2, y2, ms;
    };
    int clicks = 0;
    int swipes = 0;
    std::vector<petit::Point> click_points;
    std::vector<SwipeRec> swipe_records;
    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int x, int y, int, int) override {
        ++clicks;
        click_points.push_back(petit::Point{x, y});
        return true;
    }
    bool swipe(int x1, int y1, int x2, int y2, int ms, int, int) override {
        ++swipes;
        swipe_records.push_back(SwipeRec{x1, y1, x2, y2, ms});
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
    bool on_creature_header = true;
    std::size_t idx = 0;
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        // 顶栏标题/分类 ROI（y < 100）：模拟「生物」图鉴页入口校验
        if (roi.y < 100) {
            if (!on_creature_header) return {};
            return {petit::OcrHit{"生物", petit::Rect{90, 25, 60, 30}, 0.96}};
        }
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
        const auto card_pt = petit::album_creature_card_point(mapper);
        const auto [down_from, down_to] = petit::album_swipe_down_points(mapper, 176.0);
        const auto [top_from, top_to] = petit::album_scroll_top_points(mapper);
        expect_true(fish_pt.x == 582 && fish_pt.y == 44, "fish tab @ 1280x720");
        expect_true(insect_pt.x == 640 && insect_pt.y == 44, "insect tab @ 1280x720");
        expect_true(shore_pt.x == 696 && shore_pt.y == 44, "shore tab @ 1280x720");
        expect_true(card_pt.x == 602 && card_pt.y == 522, "creature card @ 1280x720");
        expect_true(down_from.x == 810 && down_from.y == 450 && down_to.x == 810 && down_to.y == 274,
                    "right-panel downward swipe @ 1280x720");
        expect_true(top_from.x == 810 && top_from.y == 200 && top_to.x == 810 && top_to.y == 515,
                    "right-panel scroll-to-top swipe @ 1280x720");
    }

    // 3. 端到端扫描：回顶、右侧面板翻页、静止轮询、触底停止与 progress/done(含 categories) 上报
    {
        FakeClock clock;
        MockTouch touch;
        petit::TouchGuard guard(touch, petit::BackendCapability{});
        SeqFrames frames;
        // 0: 入口检测; 1-2: 回顶 init+curr(相同立刻停); 3: 第0页(g=40); 4-5: settle(120,120 稳定);
        // 6: 第1页(g=120); 7-8: settle(120,120 稳定); 9: 第2页(g=120, streak=1);
        // 10-11: settle(120,120 稳定); 12: 第3页(g=120, streak=2 触底停止)
        frames.greens = {40, 40, 40, 40, 120, 120, 120, 120, 120, 120, 120, 120, 120};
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
        expect_true(!touch.swipe_records.empty() && touch.swipe_records[0].x1 == 810,
                    "swipes should use right-panel x=810");

        bool saw_progress = false;
        bool saw_done_with_categories = false;
        for (const auto& l : logs) {
            if (l.find("album_sync_progress") != std::string::npos) saw_progress = true;
            if (l.find("album_sync_done") != std::string::npos &&
                l.find("\"categories\":\"fish\"") != std::string::npos) {
                saw_done_with_categories = true;
            }
        }
        expect_true(saw_progress && saw_done_with_categories,
                    "should emit progress and done metrics with scanned categories");
    }

    // 4. 断点续扫：resume_category="shore" 时跳过 fish 与 insect 不重翻
    {
        FakeClock clock;
        MockTouch touch;
        petit::TouchGuard guard(touch, petit::BackendCapability{});
        SeqFrames frames;
        frames.greens = {80, 80, 80, 80, 80, 80, 80};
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

    // 4b. 中途断点续扫（resume_page > 0）：仍须先回顶以保证快进页数确定性，跳过前置页并仅上报后续页
    {
        FakeClock clock;
        MockTouch touch;
        petit::TouchGuard guard(touch, petit::BackendCapability{});
        SeqFrames frames;
        // 0: 入口检测; 1-2: 回顶 init+curr(相同停); 3: 第0页(g=40); 4-5: settle(120,120);
        // 6: 第1页(g=120); 7-8: settle(120,120); 9: 第2页(g=120, streak=1 触底)
        frames.greens = {40, 40, 40, 40, 120, 120, 120, 120, 120, 120};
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
            {petit::OcrHit{fish1, petit::Rect{150, 200, 100, 24}, 0.95}},
            {petit::OcrHit{fish2, petit::Rect{150, 200, 100, 24}, 0.95}},
            {petit::OcrHit{fish2, petit::Rect{150, 200, 100, 24}, 0.95}},
        };
        petit::CoordMapper mapper(1280, 720);
        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &guard;
        ctx.frames = &frames;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;

        petit::AlbumSyncConfig cfg{};
        cfg.categories = {"fish"};
        cfg.resume_category = "fish";
        cfg.resume_page = 1;
        cfg.boundary_repeats = 1;

        const auto res = petit::run_album_sync(ctx, cfg, &cat);
        expect_true(res.ok, "mid-category resume sync should succeed");
        expect_true(res.collected_names.size() == 1 && res.collected_names[0] == fish2,
                    "should skip page 0 and record page 1 species");
        // 首笔滑动必为回顶手势（y1 < y2），随后才向下翻页（y1 > y2）
        expect_true(touch.swipe_records.size() >= 2 &&
                        touch.swipe_records[0].y1 < touch.swipe_records[0].y2 &&
                        touch.swipe_records[1].y1 > touch.swipe_records[1].y2,
                    "should reset to top before fast-forwarding resume_page");
    }

    // 5. 入口保护：未处于生物图鉴页且无法导航进入时安全失败，不盲点也不发 done
    {
        FakeClock clock;
        MockTouch touch;
        petit::TouchGuard guard(touch, petit::BackendCapability{});
        SeqFrames frames;
        frames.greens = {50, 50, 50, 50};
        SeqOcr ocr;
        ocr.on_creature_header = false;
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
        const auto res = petit::run_album_sync(ctx, cfg, &cat);
        expect_true(!res.ok, "album sync must fail cleanly when not on creature page");
        expect_true(res.categories_scanned == 0, "must not scan categories when entry check fails");
        bool saw_done = false;
        for (const auto& l : logs) {
            if (l.find("album_sync_done") != std::string::npos) saw_done = true;
        }
        expect_true(!saw_done, "must not emit album_sync_done on entry failure");
    }

    if (g_failures == 0) {
        std::cout << "[PASS] test_task_album_sync (all checks passed)\n";
        return 0;
    }
    std::cerr << "[FAIL] test_task_album_sync (" << g_failures << " failures)\n";
    return 1;
}
