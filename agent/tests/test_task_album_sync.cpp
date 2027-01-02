#include "petit/task_album_sync.hpp"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "petit/account_uid_reader.hpp"
#include "petit/json_lite.hpp"

namespace {

int g_failures = 0;

void expect_true(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

void set_test_env(const char* name, const char* value) {
#if defined(_WIN32)
    (void)_putenv_s(name, value != nullptr ? value : "");
#else
    if (value == nullptr || value[0] == '\0') {
        (void)unsetenv(name);
    } else {
        (void)setenv(name, value, 1);
    }
#endif
}

class ScopedEnvRestore {
public:
    explicit ScopedEnvRestore(const char* name) : name_(name) {
        if (const char* cur = std::getenv(name); cur != nullptr) {
            had_old_ = true;
            old_val_ = cur;
        }
    }

    ScopedEnvRestore(const ScopedEnvRestore&) = delete;
    ScopedEnvRestore& operator=(const ScopedEnvRestore&) = delete;

    ~ScopedEnvRestore() {
        if (had_old_) {
            set_test_env(name_.c_str(), old_val_.c_str());
        } else {
            set_test_env(name_.c_str(), nullptr);
        }
    }

private:
    std::string name_;
    bool had_old_ = false;
    std::string old_val_;
};

struct ScopedTempDir {
    std::filesystem::path path;

    explicit ScopedTempDir(const std::string& tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("petit_album_sync_test_" + tag + "_" + std::to_string(stamp));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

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
    std::string sub_header = "水生生物";
    std::size_t idx = 0;
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        if (roi.y < 50 && roi.h < 120) {
            if (!on_creature_header) return {};
            return {
                petit::OcrHit{"生物", petit::Rect{90, 20, 60, 24}, 0.96},
                petit::OcrHit{sub_header, petit::Rect{90, 48, 120, 24}, 0.96},
            };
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

        const auto cfg_all = petit::AlbumSyncConfig::from_json(R"({"categories":"all"})");
        expect_true(cfg_all.categories.size() == 8 &&
                        cfg_all.categories[0] == "fish" &&
                        cfg_all.categories[2] == "shore" &&
                        cfg_all.categories[3] == "plant" &&
                        cfg_all.categories[4] == "furniture" &&
                        cfg_all.categories[7] == "misc",
                    "categories=all should expand to all 8 major/creature tokens");

        const auto cfg_creature = petit::AlbumSyncConfig::from_json(R"({"categories":"creature"})");
        expect_true(cfg_creature.categories.size() == 3 &&
                        cfg_creature.categories[0] == "fish" &&
                        cfg_creature.categories[1] == "insect" &&
                        cfg_creature.categories[2] == "shore",
                    "categories=creature should expand to 3 creature tokens");
    }

    // 2. CoordMapper 锚点坐标验证（1280x720 移动端左侧竖排胶囊 + 六大类主桌）
    {
        petit::CoordMapper mapper(1280, 720);
        const auto fish_pt = petit::album_category_tab_point(mapper, "fish");
        const auto insect_pt = petit::album_category_tab_point(mapper, "insect");
        const auto shore_pt = petit::album_category_tab_point(mapper, "shore");
        const auto card_pt = petit::album_creature_card_point(mapper);
        const auto furn_pt = petit::album_major_card_point(mapper, "furniture");
        const auto back_pt = petit::album_back_button_point(mapper);
        const auto [down_from, down_to] = petit::album_swipe_down_points(mapper, 176.0);
        const auto [top_from, top_to] = petit::album_scroll_top_points(mapper);
        expect_true(fish_pt.x == 76 && fish_pt.y == 144, "fish left-sidebar tab @ 1280x720");
        expect_true(insect_pt.x == 76 && insect_pt.y == 218, "insect left-sidebar tab @ 1280x720");
        expect_true(shore_pt.x == 76 && shore_pt.y == 292, "shore left-sidebar tab @ 1280x720");
        expect_true(card_pt.x == 590 && card_pt.y == 545, "creature card @ 1280x720");
        expect_true(furn_pt.x == 175 && furn_pt.y == 495, "furniture card @ 1280x720");
        expect_true(back_pt.x == 1224 && back_pt.y == 46, "back button @ 1280x720");
        expect_true(down_from.x == 810 && down_from.y == 450 && down_to.x == 810 && down_to.y == 274,
                    "right-panel downward swipe @ 1280x720");
        expect_true(top_from.x == 810 && top_from.y == 150 && top_to.x == 810 && top_to.y == 600,
                    "right-panel scroll-to-top swipe @ 1280x720");
    }

    // 2b. 黑白 vs 彩色解锁判定验证（is_album_card_unlocked_color）
    {
        petit::CoordMapper mapper(1280, 720);
        petit::Image frame(1280, 720, 3);
        for (int y = 0; y < 720; ++y) {
            for (int x = 0; x < 1280; ++x) {
                auto* p = frame.ptr(x, y);
                p[0] = 210;
                p[1] = 215;
                p[2] = 220;
            }
        }
        for (int y = 240; y < 330; ++y) {
            for (int x = 250; x < 350; ++x) {
                auto* p = frame.ptr(x, y);
                p[0] = 45;
                p[1] = 115;
                p[2] = 195;
            }
        }
        for (int y = 240; y < 330; ++y) {
            for (int x = 530; x < 630; ++x) {
                auto* p = frame.ptr(x, y);
                p[0] = 132;
                p[1] = 135;
                p[2] = 138;
            }
        }
        expect_true(petit::is_album_card_unlocked_color(frame.view(), petit::Rect{240, 360, 120, 24}, mapper),
                    "color thumbnail should be detected as unlocked");
        expect_true(!petit::is_album_card_unlocked_color(frame.view(), petit::Rect{520, 360, 120, 24}, mapper),
                    "grayscale B&W thumbnail should be detected as locked");
    }

    // 3. 端到端扫描：回顶、右侧面板翻页、静止轮询、触底停止与 progress/done(含 categories) 上报
    {
        FakeClock clock;
        MockTouch touch;
        petit::TouchGuard guard(touch, petit::BackendCapability{});
        SeqFrames frames;
        frames.greens = {40, 40, 40, 40, 40, 120, 120, 120, 120, 120, 120, 120, 120, 120};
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
        expect_true(!touch.click_points.empty() &&
                        touch.click_points[0].x == 76 && touch.click_points[0].y == 144,
                    "first click should select fish tab");
        bool extra_non_exit_clicks = false;
        for (std::size_t i = 1; i < touch.click_points.size(); ++i) {
            if (touch.click_points[i].x < 1200 || touch.click_points[i].y > 60) {
                extra_non_exit_clicks = true;
            }
        }
        expect_true(!extra_non_exit_clicks, "only top-right back/close clicks allowed after fish scan");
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
        ocr.sub_header = "海岸生物";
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
        expect_true(!touch.click_points.empty() &&
                        touch.click_points[0].x == 76 && touch.click_points[0].y == 292,
                    "should click shore left-sidebar tab directly without re-scanning fish/insect");
        bool clicked_other_tab = false;
        for (std::size_t i = 1; i < touch.click_points.size(); ++i) {
            if (touch.click_points[i].x < 1200 || touch.click_points[i].y > 60) {
                clicked_other_tab = true;
            }
        }
        expect_true(!clicked_other_tab, "post-scan clicks should only target top-right back/close controls");
    }

    // 4b. 中途断点续扫（resume_page > 0）：仍须先回顶以保证快进页数确定性，跳过前置页并仅上报后续页
    {
        FakeClock clock;
        MockTouch touch;
        petit::TouchGuard guard(touch, petit::BackendCapability{});
        SeqFrames frames;
        frames.greens = {40, 40, 40, 40, 40, 120, 120, 120, 120, 120, 120};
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

    // 6. 非生物大类（家具）：左侧胶囊遍历、跳过「套组」总览、黑白过滤未解锁家具并上报 album_sync_category_done
    {
        FakeClock clock;
        MockTouch touch;
        petit::TouchGuard guard(touch, petit::BackendCapability{});

        class FurnFrames final : public petit::IFrameSource {
        public:
            petit::Result<petit::Image> capture() override {
                petit::Image img(1280, 720, 3);
                for (int y = 0; y < 720; ++y) {
                    for (int x = 0; x < 1280; ++x) {
                        auto* p = img.ptr(x, y);
                        p[0] = 205;
                        p[1] = 212;
                        p[2] = 218;
                    }
                }
                for (int y = 100; y <= 320; ++y) {
                    for (int x = 42; x <= 106; ++x) {
                        auto* p = img.ptr(x, y);
                        p[0] = 45;
                        p[1] = 48;
                        p[2] = 52;
                    }
                }
                for (int y = 240; y < 330; ++y) {
                    for (int x = 250; x < 350; ++x) {
                        auto* p = img.ptr(x, y);
                        p[0] = 40;
                        p[1] = 120;
                        p[2] = 210;
                    }
                }
                for (int y = 240; y < 330; ++y) {
                    for (int x = 530; x < 630; ++x) {
                        auto* p = img.ptr(x, y);
                        p[0] = 130;
                        p[1] = 132;
                        p[2] = 135;
                    }
                }
                return petit::Result<petit::Image>::success(std::move(img));
            }
        } frames;

        class FurnOcr final : public petit::IOcrProvider {
        public:
            MockTouch* touch_ptr = nullptr;
            std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                const bool on_qiju = touch_ptr && !touch_ptr->click_points.empty() &&
                                     touch_ptr->click_points.back().y >= 190;
                if (roi.y < 50 && roi.h < 120) {
                    if (!on_qiju) {
                        return {petit::OcrHit{"家具/套组", petit::Rect{80, 18, 120, 24}, 0.96},
                                petit::OcrHit{"222/965", petit::Rect{80, 48, 100, 22}, 0.96}};
                    }
                    return {petit::OcrHit{"家具/起居", petit::Rect{80, 18, 120, 24}, 0.96},
                            petit::OcrHit{"66/229", petit::Rect{80, 48, 100, 22}, 0.96}};
                }
                if (!on_qiju) {
                    return {petit::OcrHit{"自然木艺", petit::Rect{240, 360, 120, 24}, 0.95}};
                }
                return {
                    petit::OcrHit{"田园木制书桌", petit::Rect{240, 360, 120, 24}, 0.96},
                    petit::OcrHit{"黑白未解锁茶几", petit::Rect{520, 360, 120, 24}, 0.96},
                };
            }
        } ocr;
        ocr.touch_ptr = &touch;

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
        cfg.categories = {"furniture"};
        cfg.boundary_repeats = 1;

        const auto res = petit::run_album_sync(ctx, cfg, &cat);
        expect_true(res.ok, "furniture extended scan should succeed");
        expect_true(res.categories_scanned == 1, "furniture should count as 1 scanned major category");
        bool saw_taozu_summary = false;
        bool saw_qiju_color_only = false;
        for (const auto& l : logs) {
            if (l.find("album_sync_category_done") != std::string::npos &&
                l.find("\"major\":\"furniture\"") != std::string::npos) {
                if (l.find("\"sub\":\"套组\"") != std::string::npos &&
                    l.find("\"collected\":222") != std::string::npos) {
                    saw_taozu_summary = true;
                }
                if (l.find("\"sub\":\"起居\"") != std::string::npos &&
                    l.find("田园木制书桌") != std::string::npos &&
                    l.find("黑白未解锁茶几") == std::string::npos) {
                    saw_qiju_color_only = true;
                }
            }
        }
        expect_true(saw_taozu_summary, "should emit furniture 套组 summary metric");
        expect_true(saw_qiju_color_only, "should emit 起居 with color unlocked item only (B&W filtered out)");
    }

    // 7. 顶栏防串色保护
    {
        petit::Image img(1280, 720, 3);
        for (int y = 0; y < 720; ++y) {
            for (int x = 0; x < 1280; ++x) {
                auto* p = img.ptr(x, y);
                if (y < 100) {
                    p[0] = 100;
                    p[1] = 150;
                    p[2] = 220;
                } else {
                    p[0] = 205;
                    p[1] = 212;
                    p[2] = 218;
                }
            }
        }
        petit::CoordMapper mapper(1280, 720);
        const petit::Rect clipped_top_card{141, 124, 147, 25};
        const petit::Rect near_top_bw_card{141, 210, 147, 25};
        expect_true(!petit::is_album_card_unlocked_color(img.view(), clipped_top_card, mapper),
                    "clipped top-row B&W card under orange header must not be treated as unlocked");
        expect_true(!petit::is_album_card_unlocked_color(img.view(), near_top_bw_card, mapper),
                    "near-top B&W card whose raw box reaches header must clamp to header_floor_y");
    }

    // 8. #751 鱼类 OCR 繁简与形近错字归一化
    {
        expect_true(petit::normalize_album_ocr_name("銀鰱", "fish") == "银鲢",
                    "traditional fish name should normalize to simplified");
        expect_true(petit::normalize_album_ocr_name("银鮸", "fish") == "银鲢",
                    "fish OCR alias 银鮸 should recover 银鲢");
        expect_true(petit::normalize_album_ocr_name("赤礅", "fish") == "赤鱄",
                    "fish OCR alias 赤礅 should recover 赤鱄");
        expect_true(petit::normalize_album_ocr_name("彩虹鮸", "fish") == "彩虹鱼",
                    "fish OCR alias 彩虹鮸 should recover 彩虹鱼");
        expect_true(petit::normalize_album_ocr_name("未知短名", "fish") == "未知短名",
                    "unknown short name must not be guessed");
    }

    // 9. #752 顶栏本地进度校验与 creature_tabs / creature_counts 解析
    {
        expect_true(petit::album_header_matches_local_count("水生 12 / 40", {12, 40}),
                    "exact unique owned/total should match");
        expect_true(!petit::album_header_matches_local_count("水生 12/41", {12, 40}),
                    "changed catalog total must not suppress scan");
        expect_true(!petit::album_header_matches_local_count("生物 12/40 活动 1/5", {12, 40}),
                    "ambiguous header with multiple fractions must not suppress scan");
        expect_true(!petit::album_header_matches_local_count("水生 12/40", {12, 0}),
                    "invalid total=0 must not match");

        const auto cfg = petit::AlbumSyncConfig::from_json(
            R"({"creature_tabs":["fish","land","star"],"creature_counts":{"fish":{"owned":10,"total":40},"star":{"owned":5,"total":20}}})");
        expect_true(cfg.categories.size() == 3 && cfg.categories[0] == "fish" &&
                        cfg.categories[1] == "insect" && cfg.categories[2] == "shore",
                    "creature_tabs should map land->insect and star->shore");
        expect_true(cfg.local_counts.size() == 2 && cfg.local_counts.at("fish").owned == 10 &&
                        cfg.local_counts.at("shore").total == 20,
                    "creature_counts should parse owned/total");
    }

    // 10. #752 本地计数匹配时非覆盖模式跳过扫描，覆盖模式强制重扫
    {
        struct HeaderCountOcr final : public petit::IOcrProvider {
            std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                if (roi.y < 100) {
                    return {petit::OcrHit{"生物 水生 12/40", petit::Rect{90, 25, 220, 30}, 0.98}};
                }
                return {petit::OcrHit{"银鮸", petit::Rect{150, 200, 80, 30}, 0.92}};
            }
        };

        FakeClock clock;
        MockTouch touch;
        petit::TouchGuard guard(touch, petit::BackendCapability{});
        SeqFrames frames;
        frames.greens = {50, 50, 50, 50, 50, 50, 50, 50};
        HeaderCountOcr ocr;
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
        cfg.overwrite = false;
        cfg.verify_entry = false;
        cfg.local_counts["fish"] = {12, 40};
        const auto skipped_res = petit::run_album_sync(ctx, cfg, &cat);
        expect_true(skipped_res.ok, "skip-unchanged album sync should succeed");
        expect_true(skipped_res.categories_scanned == 0, "unchanged category should not be scanned");
        expect_true(skipped_res.skipped_categories.size() == 1 && skipped_res.skipped_categories[0] == "fish",
                    "fish should be recorded in skipped_categories");

        cfg.overwrite = true;
        cfg.max_pages_per_category = 1;
        const auto overwrite_res = petit::run_album_sync(ctx, cfg, &cat);
        expect_true(overwrite_res.ok, "overwrite album sync should succeed");
        expect_true(overwrite_res.categories_scanned == 1, "overwrite mode must not skip matching category");
        expect_true(overwrite_res.skipped_categories.empty(), "overwrite mode must have empty skipped_categories");
    }

    // 11. 末页防多余滑动：达到 max_pages_per_category 上限时不再触发多余向下 swipe（生物与非生物扩展大类一致）
    {
        auto count_down_swipes = [](const MockTouch& t) {
            int cnt = 0;
            for (const auto& sw : t.swipe_records) {
                if (sw.y1 > sw.y2) ++cnt;
            }
            return cnt;
        };

        // 11a. 生物分类（fish），每页帧变化不触底：max_pages_per_category=2 时仅翻 1 次页，末页不滑动
        {
            FakeClock clock;
            MockTouch touch;
            petit::TouchGuard guard(touch, petit::BackendCapability{});
            SeqFrames frames;
            frames.greens = {30, 30, 30, 30, 90, 90, 90, 90, 150, 150, 150, 150};
            SeqOcr ocr;
            ocr.pages = {
                {petit::OcrHit{"银鲢", petit::Rect{150, 200, 100, 24}, 0.95}},
                {petit::OcrHit{"盘鲍", petit::Rect{150, 200, 100, 24}, 0.95}},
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
            cfg.verify_entry = false;
            cfg.max_pages_per_category = 2;
            cfg.boundary_repeats = 3;

            const auto res = petit::run_album_sync(ctx, cfg, &cat);
            expect_true(res.ok, "creature max_pages_per_category=2 scan should succeed");
            expect_true(res.pages_scanned == 2, "creature scan should scan exactly 2 pages");
            expect_true(count_down_swipes(touch) == 1,
                        "creature scan must not swipe down after reaching last page (max_pages_per_category=2 -> 1 swipe)");
        }

        // 11b. 非生物扩展大类（furniture 单页无侧边栏）：max_pages_per_category=1 时零次向下翻页
        {
            FakeClock clock;
            MockTouch touch;
            petit::TouchGuard guard(touch, petit::BackendCapability{});
            SeqFrames frames;
            frames.greens = {180, 180, 180, 180, 180};
            struct SingleExtOcr final : public petit::IOcrProvider {
                std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                    if (roi.y < 100) {
                        return {petit::OcrHit{"家具/起居", petit::Rect{80, 18, 120, 24}, 0.96},
                                petit::OcrHit{"10/50", petit::Rect{80, 48, 80, 22}, 0.96}};
                    }
                    return {petit::OcrHit{"田园木制书桌", petit::Rect{240, 360, 120, 24}, 0.96}};
                }
            } ocr;
            petit::CoordMapper mapper(1280, 720);
            petit::TaskContext ctx{};
            ctx.clock = &clock;
            ctx.touch = &guard;
            ctx.frames = &frames;
            ctx.ocr = &ocr;
            ctx.mapper = &mapper;

            petit::AlbumSyncConfig cfg{};
            cfg.categories = {"furniture"};
            cfg.verify_entry = false;
            cfg.max_pages_per_category = 1;
            cfg.boundary_repeats = 3;

            const auto res = petit::run_album_sync(ctx, cfg, &cat);
            expect_true(res.ok, "extended max_pages_per_category=1 scan should succeed");
            expect_true(res.pages_scanned == 1, "extended scan should scan exactly 1 page");
            expect_true(count_down_swipes(touch) == 0,
                        "extended scan must not swipe down on last page (max_pages_per_category=1 -> 0 swipes)");
        }
    }

    // 12. 收尾完整退回大世界：verify_entry=true 时依次退出「大类子页 -> 万象收藏主桌 -> 手机菜单 -> 大世界 HUD」
    {
        enum class UiStage { SubPage, AlbumHub, PhoneMenu, WorldHud };
        UiStage stage = UiStage::SubPage;
        bool saw_back_arrow = false;
        bool saw_hub_close = false;
        bool saw_phone_close = false;

        class ExitStateTouch final : public petit::ITouchBackend {
        public:
            UiStage& stage;
            bool& saw_back_arrow;
            bool& saw_hub_close;
            bool& saw_phone_close;
            ExitStateTouch(UiStage& st, bool& ba, bool& hc, bool& pc)
                : stage(st), saw_back_arrow(ba), saw_hub_close(hc), saw_phone_close(pc) {}
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool click(int x, int y, int, int) override {
                if (stage == UiStage::SubPage && x == 1224 && y == 46) {
                    saw_back_arrow = true;
                    stage = UiStage::AlbumHub;
                } else if (stage == UiStage::AlbumHub && x >= 1200 && y <= 60) {
                    saw_hub_close = true;
                    stage = UiStage::PhoneMenu;
                } else if (stage == UiStage::PhoneMenu && x <= 140 && y <= 110) {
                    saw_phone_close = true;
                    stage = UiStage::WorldHud;
                }
                return true;
            }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        } touch(stage, saw_back_arrow, saw_hub_close, saw_phone_close);

        class ExitStateOcr final : public petit::IOcrProvider {
        public:
            const UiStage& stage;
            explicit ExitStateOcr(const UiStage& st) : stage(st) {}
            std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                std::vector<petit::OcrHit> scene;
                switch (stage) {
                case UiStage::SubPage:
                    scene = {
                        petit::OcrHit{"生物", petit::Rect{90, 20, 60, 24}, 0.96},
                        petit::OcrHit{"水生生物", petit::Rect{90, 48, 120, 24}, 0.96},
                        petit::OcrHit{"银鲢", petit::Rect{200, 200, 100, 24}, 0.95},
                    };
                    break;
                case UiStage::AlbumHub:
                    scene = {
                        petit::OcrHit{"万象收藏", petit::Rect{40, 25, 110, 26}, 0.97},
                    };
                    break;
                case UiStage::PhoneMenu:
                    scene = {
                        petit::OcrHit{"万象收藏", petit::Rect{220, 260, 100, 32}, 0.97},
                        petit::OcrHit{"活动中心", petit::Rect{360, 260, 100, 32}, 0.97},
                    };
                    break;
                case UiStage::WorldHud:
                    scene = {
                        petit::OcrHit{"背包", petit::Rect{1180, 25, 60, 32}, 0.97},
                        petit::OcrHit{"活动中心", petit::Rect{980, 25, 90, 32}, 0.96},
                    };
                    break;
                }
                std::vector<petit::OcrHit> out;
                for (const auto& h : scene) {
                    const petit::Point c = h.box.center();
                    if (c.x >= roi.x && c.x < roi.right() && c.y >= roi.y && c.y < roi.bottom()) {
                        out.push_back(h);
                    }
                }
                return out;
            }
        } ocr(stage);

        FakeClock clock;
        petit::TouchGuard guard(touch, petit::BackendCapability{});
        SeqFrames frames;
        frames.greens = {60, 60, 60, 60, 60, 60};
        petit::CoordMapper mapper(1280, 720);

        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &guard;
        ctx.frames = &frames;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;

        petit::AlbumSyncConfig cfg{};
        cfg.categories = {"fish"};
        cfg.verify_entry = true;
        cfg.max_pages_per_category = 1;

        const auto res = petit::run_album_sync(ctx, cfg, &cat);
        expect_true(res.ok, "album sync with verify_entry=true exit flow should succeed");
        expect_true(res.categories_scanned == 1, "should scan 1 creature category");
        expect_true(saw_back_arrow, "should click top-right back arrow to exit major subpage to album hub");
        expect_true(saw_hub_close, "should click top-right close X to exit album hub to phone menu");
        expect_true(saw_phone_close, "should close phone menu to return to main world HUD");
        expect_true(stage == UiStage::WorldHud, "final UI stage must be main world HUD");
    }

    // 13. PR #1683 安全同步遥测契约：验证 total / guessed / account_certain 及逐页签 tabs 上报与零明文 UID 泄漏
    {
        auto find_done_json = [](const std::vector<std::string>& logs) -> petit::JsonValue {
            for (const auto& line : logs) {
                if (line.find("album_sync_done") == std::string::npos) continue;
                const std::size_t brace = line.find('{');
                if (brace == std::string::npos) continue;
                auto parsed = petit::parse_json(std::string_view(line).substr(brace));
                if (parsed.ok() && parsed.value.is_object()) {
                    return std::move(parsed.value);
                }
            }
            return petit::JsonValue{};
        };

        // 13a. 精确命中 + 顶栏 2/139 + 双帧一致 9 位 UID -> total=139, guessed=false, account_certain=true
        {
            struct ExactTelemetryOcr final : public petit::IOcrProvider {
                std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                    if (roi.y < 50 && roi.h < 120) {
                        return {
                            petit::OcrHit{"生物", petit::Rect{90, 20, 60, 24}, 0.98},
                            petit::OcrHit{"水生 2/139", petit::Rect{90, 48, 160, 24}, 0.98},
                        };
                    }
                    if (roi.y >= 640) {
                        return {petit::OcrHit{"UID:500000001", petit::Rect{1060, 688, 180, 24}, 0.98}};
                    }
                    return {
                        petit::OcrHit{"红纹刺鳅", petit::Rect{150, 200, 100, 24}, 0.96},
                        petit::OcrHit{"银鲳", petit::Rect{350, 200, 80, 24}, 0.95},
                    };
                }
            } ocr;

            FakeClock clock;
            MockTouch touch;
            petit::TouchGuard guard(touch, petit::BackendCapability{});
            SeqFrames frames;
            frames.greens = {60, 60, 60, 60, 60, 60};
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
            cfg.verify_entry = false;
            cfg.max_pages_per_category = 1;

            const auto res = petit::run_album_sync(ctx, cfg, &cat);
            expect_true(res.ok, "13a exact telemetry sync should succeed");
            expect_true(res.collected_names.size() == 2, "13a should collect both exact fish species");
            expect_true(res.account_certain, "13a consistent 9-digit UID across two frames sets account_certain=true");
            const auto tab_it = res.tab_telemetry.find("fish");
            expect_true(tab_it != res.tab_telemetry.end(), "13a fish tab telemetry must be populated");
            if (tab_it != res.tab_telemetry.end()) {
                expect_true(tab_it->second.count == 2, "13a parsed header count should be 2");
                expect_true(tab_it->second.total == 139, "13a parsed header total should be 139");
                expect_true(!tab_it->second.guessed, "13a exact matches must keep guessed=false");
            }

            const auto done = find_done_json(logs);
            expect_true(done.is_object(), "13a album_sync_done JSON must be emitted");
            if (done.is_object()) {
                const auto* total = done.find("total");
                const auto* guessed = done.find("guessed");
                const auto* acct_certain = done.find("account_certain");
                const auto* tabs = done.find("tabs");
                expect_true(total && total->is_number() && total->as_int() == 139,
                            "13a album_sync_done total should be 139");
                expect_true(guessed && guessed->is_bool() && !guessed->as_bool(),
                            "13a album_sync_done guessed should be false");
                expect_true(acct_certain && acct_certain->is_bool() && acct_certain->as_bool(),
                            "13a album_sync_done account_certain should be true");
                const auto* fish_tab = (tabs && tabs->is_object()) ? tabs->find("fish") : nullptr;
                expect_true(fish_tab && fish_tab->is_object(), "13a tabs.fish object must exist");
                if (fish_tab && fish_tab->is_object()) {
                    expect_true(fish_tab->find("count") && fish_tab->find("count")->as_int() == 2,
                                "13a tabs.fish.count should be 2");
                    expect_true(fish_tab->find("total") && fish_tab->find("total")->as_int() == 139,
                                "13a tabs.fish.total should be 139");
                    expect_true(fish_tab->find("guessed") && !fish_tab->find("guessed")->as_bool(),
                                "13a tabs.fish.guessed should be false");
                }
            }
            for (const auto& l : logs) {
                expect_true(l.find("500000001") == std::string::npos,
                            "13a plaintext UID must never leak into logs or metrics");
            }
        }

        // 13b. 1 字编辑距离模糊匹配（红纹刺秋 -> 红纹刺鳅）+ 冲突 UID -> guessed=true, account_certain=false
        {
            struct FuzzyConflictOcr final : public petit::IOcrProvider {
                int uid_calls = 0;
                std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                    if (roi.y < 50 && roi.h < 120) {
                        return {
                            petit::OcrHit{"生物", petit::Rect{90, 20, 60, 24}, 0.98},
                            petit::OcrHit{"水生 1/139", petit::Rect{90, 48, 160, 24}, 0.98},
                        };
                    }
                    if (roi.y >= 640) {
                        const std::string uid = (++uid_calls == 1) ? "UID:500000001" : "UID:500000007";
                        return {petit::OcrHit{uid, petit::Rect{1060, 688, 180, 24}, 0.98}};
                    }
                    return {petit::OcrHit{"红纹刺秋", petit::Rect{150, 200, 100, 24}, 0.94}};
                }
            } ocr;

            FakeClock clock;
            MockTouch touch;
            petit::TouchGuard guard(touch, petit::BackendCapability{});
            SeqFrames frames;
            frames.greens = {60, 60, 60, 60, 60, 60};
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
            cfg.verify_entry = false;
            cfg.max_pages_per_category = 1;

            const auto res = petit::run_album_sync(ctx, cfg, &cat);
            expect_true(res.ok, "13b fuzzy sync should succeed");
            expect_true(res.collected_names.size() == 1 && res.collected_names[0] == "红纹刺鳅",
                        "13b 1-char edit-distance OCR typo should still match 红纹刺鳅 additively");
            expect_true(!res.account_certain, "13b conflicting UID readings must keep account_certain=false");
            const auto tab_it = res.tab_telemetry.find("fish");
            expect_true(tab_it != res.tab_telemetry.end() && tab_it->second.guessed,
                        "13b tab telemetry must flag guessed=true on edit-distance-1 match");

            const auto done = find_done_json(logs);
            expect_true(done.is_object(), "13b album_sync_done JSON must be emitted");
            if (done.is_object()) {
                const auto* total = done.find("total");
                const auto* guessed = done.find("guessed");
                const auto* acct_certain = done.find("account_certain");
                const auto* tabs = done.find("tabs");
                expect_true(total && total->is_number() && total->as_int() == 139,
                            "13b album_sync_done total should be 139");
                expect_true(guessed && guessed->is_bool() && guessed->as_bool(),
                            "13b album_sync_done guessed should be true");
                expect_true(acct_certain && acct_certain->is_bool() && !acct_certain->as_bool(),
                            "13b album_sync_done account_certain should be false");
                const auto* fish_tab = (tabs && tabs->is_object()) ? tabs->find("fish") : nullptr;
                expect_true(fish_tab && fish_tab->is_object() &&
                                fish_tab->find("guessed") && fish_tab->find("guessed")->as_bool(),
                            "13b tabs.fish.guessed should be true");
            }
            for (const auto& l : logs) {
                expect_true(l.find("500000001") == std::string::npos &&
                                l.find("500000007") == std::string::npos,
                            "13b conflicting plaintext UIDs must never leak into logs");
            }
        }

        // 13c. A3-10 粘滞 UID 冲突标记：序列 A,A,B,B 与首对冲突 A,B 后接 B,B 均永久锁死 account_certain=false 且不输出旧 account_hash
        {
            std::string insect1;
            for (const auto& sp : cat.all()) {
                if (sp.kind == "insect") {
                    insect1 = sp.name;
                    break;
                }
            }
            expect_true(!insect1.empty(), "13c catalog must contain at least one insect species");

            auto run_uid_seq = [&](const std::vector<std::string>& uid_seq, const char* label) {
                ScopedTempDir tmp(label);
                const auto salt_file = tmp.path / "account_salt.bin";
                ScopedEnvRestore env_guard("PETIT_ACCOUNT_SALT_FILE");
                set_test_env("PETIT_ACCOUNT_SALT_FILE", salt_file.string().c_str());

                MockTouch touch;
                struct MultiCatUidOcr final : public petit::IOcrProvider {
                    MockTouch* touch_ptr = nullptr;
                    std::vector<std::string> uids;
                    std::string insect_name;
                    std::size_t uid_idx = 0;

                    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                        const bool on_insect = touch_ptr && !touch_ptr->click_points.empty() &&
                                               touch_ptr->click_points.back().y == 218;
                        if (roi.y < 50 && roi.h < 120) {
                            return {
                                petit::OcrHit{"生物", petit::Rect{90, 20, 60, 24}, 0.98},
                                petit::OcrHit{on_insect ? "陆地 1/100" : "水生 1/139",
                                              petit::Rect{90, 48, 160, 24}, 0.98},
                            };
                        }
                        if (roi.y >= 640) {
                            const std::string& uid = uids[std::min(uid_idx, uids.size() - 1)];
                            ++uid_idx;
                            return {petit::OcrHit{"UID:" + uid, petit::Rect{1060, 688, 180, 24}, 0.98}};
                        }
                        if (on_insect) {
                            return {petit::OcrHit{insect_name, petit::Rect{150, 200, 100, 24}, 0.96}};
                        }
                        return {petit::OcrHit{"红纹刺鳅", petit::Rect{150, 200, 100, 24}, 0.96}};
                    }
                } ocr;
                ocr.touch_ptr = &touch;
                ocr.uids = uid_seq;
                ocr.insect_name = insect1;

                FakeClock clock;
                petit::TouchGuard guard(touch, petit::BackendCapability{});
                SeqFrames frames;
                frames.greens = {60, 60, 60, 60, 60, 60, 60, 60, 60, 60};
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
                cfg.categories = {"fish", "insect"};
                cfg.verify_entry = false;
                cfg.max_pages_per_category = 1;

                const auto res = petit::run_album_sync(ctx, cfg, &cat);
                expect_true(res.ok, "13c sticky conflict sync should complete");
                expect_true(!res.account_certain,
                            "13c sticky UID conflict must keep account_certain=false forever in run");
                const auto done = find_done_json(logs);
                expect_true(done.is_object(), "13c album_sync_done JSON must be emitted");
                if (done.is_object()) {
                    const auto* acct_certain = done.find("account_certain");
                    expect_true(acct_certain && acct_certain->is_bool() && !acct_certain->as_bool(),
                                "13c album_sync_done account_certain must be false");
                    expect_true(done.find("account_hash") == nullptr,
                                "13c conflicted run must not emit stale account_hash");
                }
                for (const auto& l : logs) {
                    expect_true(l.find("500000001") == std::string::npos &&
                                    l.find("500000007") == std::string::npos,
                                "13c plaintext UIDs must never leak into logs");
                }
            };

            run_uid_seq({"500000001", "500000001", "500000007", "500000007"}, "aabb");
            run_uid_seq({"500000001", "500000007", "500000007", "500000007"}, "abbb");
        }

        // 13d. A3-8 配置 PETIT_ACCOUNT_SALT_FILE 后，确权成功应输出加盐 account_hash（acct_...）且零明文 UID
        {
            ScopedTempDir tmp("salted_hash");
            const auto salt_file = tmp.path / "account_salt.bin";
            ScopedEnvRestore env_guard("PETIT_ACCOUNT_SALT_FILE");
            set_test_env("PETIT_ACCOUNT_SALT_FILE", salt_file.string().c_str());

            auto find_category_done_json = [](const std::vector<std::string>& logs) -> petit::JsonValue {
                for (const auto& line : logs) {
                    if (line.find("album_sync_category_done") == std::string::npos) continue;
                    const std::size_t brace = line.find('{');
                    if (brace == std::string::npos) continue;
                    auto parsed = petit::parse_json(std::string_view(line).substr(brace));
                    if (parsed.ok() && parsed.value.is_object()) {
                        return std::move(parsed.value);
                    }
                }
                return petit::JsonValue{};
            };

            // 生物同步（album_sync_done）
            {
                struct SaltedFishOcr final : public petit::IOcrProvider {
                    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                        if (roi.y < 50 && roi.h < 120) {
                            return {
                                petit::OcrHit{"生物", petit::Rect{90, 20, 60, 24}, 0.98},
                                petit::OcrHit{"水生 1/139", petit::Rect{90, 48, 160, 24}, 0.98},
                            };
                        }
                        if (roi.y >= 640) {
                            return {petit::OcrHit{"UID:500000001", petit::Rect{1060, 688, 180, 24}, 0.98}};
                        }
                        return {petit::OcrHit{"红纹刺鳅", petit::Rect{150, 200, 100, 24}, 0.96}};
                    }
                } ocr;

                FakeClock clock;
                MockTouch touch;
                petit::TouchGuard guard(touch, petit::BackendCapability{});
                SeqFrames frames;
                frames.greens = {60, 60, 60, 60, 60, 60};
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
                cfg.verify_entry = false;
                cfg.max_pages_per_category = 1;

                const auto res = petit::run_album_sync(ctx, cfg, &cat);
                expect_true(res.ok && res.account_certain, "13d salted fish sync must succeed with account_certain=true");
                const std::string salt = petit::AccountUidReader::load_or_create_local_salt(salt_file);
                const std::string expected_hash = petit::AccountUidReader::hash_uid_with_salt("500000001", salt);
                expect_true(expected_hash.rfind("acct_", 0) == 0 && expected_hash.size() == 21u,
                            "13d expected salted hash format must be acct_<16hex>");

                const auto done = find_done_json(logs);
                expect_true(done.is_object(), "13d album_sync_done JSON must be emitted");
                if (done.is_object()) {
                    const auto* hash_v = done.find("account_hash");
                    expect_true(hash_v && hash_v->is_string() && hash_v->as_string() == expected_hash,
                                "13d album_sync_done must emit matching salted account_hash");
                }
                for (const auto& l : logs) {
                    expect_true(l.find("500000001") == std::string::npos,
                                "13d plaintext UID must never leak into album_sync_done logs");
                }
            }

            // 非生物扩展分类同步（album_sync_category_done）
            {
                struct SaltedExtOcr final : public petit::IOcrProvider {
                    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                        if (roi.y < 50 && roi.h < 120) {
                            return {
                                petit::OcrHit{"家具/起居", petit::Rect{80, 18, 120, 24}, 0.96},
                                petit::OcrHit{"1/50", petit::Rect{80, 48, 80, 22}, 0.96},
                            };
                        }
                        if (roi.y >= 640) {
                            return {petit::OcrHit{"UID:500000001", petit::Rect{1060, 688, 180, 24}, 0.98}};
                        }
                        return {petit::OcrHit{"田园木制书桌", petit::Rect{240, 360, 120, 24}, 0.96}};
                    }
                } ocr;

                FakeClock clock;
                MockTouch touch;
                petit::TouchGuard guard(touch, petit::BackendCapability{});
                SeqFrames frames;
                frames.greens = {180, 180, 180, 180, 180, 180};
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
                cfg.categories = {"furniture"};
                cfg.verify_entry = false;
                cfg.max_pages_per_category = 1;

                const auto res = petit::run_album_sync(ctx, cfg, &cat);
                expect_true(res.ok && res.account_certain, "13d salted furniture sync must succeed with account_certain=true");
                const std::string salt = petit::AccountUidReader::load_or_create_local_salt(salt_file);
                const std::string expected_hash = petit::AccountUidReader::hash_uid_with_salt("500000001", salt);

                const auto cat_done = find_category_done_json(logs);
                expect_true(cat_done.is_object(), "13d album_sync_category_done JSON must be emitted");
                if (cat_done.is_object()) {
                    const auto* hash_v = cat_done.find("account_hash");
                    expect_true(hash_v && hash_v->is_string() && hash_v->as_string() == expected_hash,
                                "13d album_sync_category_done must emit matching salted account_hash");
                }
                for (const auto& l : logs) {
                    expect_true(l.find("500000001") == std::string::npos,
                                "13d plaintext UID must never leak into album_sync_category_done logs");
                }
            }
        }

        // 13e. A3-11 生物子分类切换失败且顶栏仍显示另一页签 0/139 -> 必须重置 tab_header，count/total 保持 -1
        {
            struct WrongTabHeaderOcr final : public petit::IOcrProvider {
                std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                    if (roi.y < 50 && roi.h < 120) {
                        // 目标请求 insect（陆地），但顶栏始终停留在 水生 0/139
                        return {
                            petit::OcrHit{"生物", petit::Rect{90, 20, 60, 24}, 0.98},
                            petit::OcrHit{"水生 0/139", petit::Rect{90, 48, 160, 24}, 0.98},
                        };
                    }
                    if (roi.y >= 640) {
                        return {petit::OcrHit{"UID:500000001", petit::Rect{1060, 688, 180, 24}, 0.98}};
                    }
                    return {};
                }
            } ocr;

            FakeClock clock;
            MockTouch touch;
            petit::TouchGuard guard(touch, petit::BackendCapability{});
            SeqFrames frames;
            frames.greens = {60, 60, 60, 60, 60, 60, 60, 60};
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
            cfg.categories = {"insect"};
            cfg.verify_entry = false;
            cfg.max_pages_per_category = 1;

            const auto res = petit::run_album_sync(ctx, cfg, &cat);
            expect_true(res.ok, "13e mismatched sub-tab scan should complete");
            const auto it = res.tab_telemetry.find("insect");
            expect_true(it != res.tab_telemetry.end(), "13e insect tab_telemetry must exist");
            if (it != res.tab_telemetry.end()) {
                expect_true(it->second.count == -1 && it->second.total == -1,
                            "13e failed select_creature_sub_category must reset count=-1 and total=-1");
            }
            const auto done = find_done_json(logs);
            expect_true(done.is_object(), "13e album_sync_done JSON must be emitted");
            if (done.is_object()) {
                expect_true(done.find("total") == nullptr,
                            "13e unverified tab must not leak other tab total into top-level done JSON");
                const auto* tabs = done.find("tabs");
                const auto* insect_tab = (tabs && tabs->is_object()) ? tabs->find("insect") : nullptr;
                expect_true(insect_tab && insect_tab->is_object(), "13e tabs.insect must exist");
                if (insect_tab && insect_tab->is_object()) {
                    expect_true(insect_tab->find("count") == nullptr && insect_tab->find("total") == nullptr,
                                "13e tabs.insect must omit count/total when tab verification failed");
                }
            }
        }
    }

    // 14. PR #1917 棕色笔刷包围掩膜识别金字 MAX + 金色底盘抗干扰 + 单格 JPEG 裁剪校验与每页签 32 张上限
    {
        auto draw_brown_brush_with_gold_max = [](petit::Image& img, const petit::Rect& text_box, bool with_gold_plate) {
            const int cx = text_box.x + text_box.w / 2;
            const int bx0 = cx - 26;
            const int bx1 = cx + 26;
            const int by0 = text_box.y - 26;
            const int by1 = text_box.y - 8;

            if (with_gold_plate) {
                // 模拟金色底盘大面积高亮金黄背景（如美丽月蝶鱼/巨骨舌鱼/鳄雀鳝）
                for (int y = text_box.y - 42; y < text_box.y - 3; ++y) {
                    for (int x = cx - 54; x < cx + 54; ++x) {
                        if (x >= 0 && x < img.width() && y >= 0 && y < img.height()) {
                            img.set_bgr(x, y, 45, 195, 245);
                        }
                    }
                }
            }
            // 绘制深暖棕色笔刷底条（BGR: B=32, G=62, R=108 -> H≈15, S≈179, V=108）
            for (int y = by0; y < by1; ++y) {
                for (int x = bx0; x < bx1; ++x) {
                    img.set_bgr(x, y, 32, 62, 108);
                }
            }
            // 在棕色笔刷内部绘制金字 M A X 笔画（BGR: B=28, G=208, R=252 -> H≈24, S≈227, V=252）
            auto put_gold = [&](int x, int y) {
                img.set_bgr(x, y, 28, 208, 252);
            };
            const int gy0 = by0 + 4;
            const int gy1 = by1 - 4;
            // 'M' (cx - 17 .. cx - 9)
            for (int y = gy0; y < gy1; ++y) {
                put_gold(cx - 17, y);
                put_gold(cx - 16, y);
                put_gold(cx - 10, y);
                put_gold(cx - 9, y);
            }
            put_gold(cx - 15, gy0 + 1);
            put_gold(cx - 14, gy0 + 2);
            put_gold(cx - 13, gy0 + 3);
            put_gold(cx - 12, gy0 + 2);
            put_gold(cx - 11, gy0 + 1);
            // 'A' (cx - 5 .. cx + 3)
            for (int y = gy0; y < gy1; ++y) {
                put_gold(cx - 5, y);
                put_gold(cx - 4, y);
                put_gold(cx + 2, y);
                put_gold(cx + 3, y);
            }
            for (int x = cx - 4; x <= cx + 2; ++x) {
                put_gold(x, gy0);
                put_gold(x, (gy0 + gy1) / 2);
            }
            // 'X' (cx + 7 .. cx + 15)
            const int h = gy1 - gy0;
            for (int i = 0; i < h; ++i) {
                put_gold(cx + 7 + i, gy0 + i);
                put_gold(cx + 8 + i, gy0 + i);
                put_gold(cx + 15 - i, gy0 + i);
                put_gold(cx + 14 - i, gy0 + i);
            }
        };

        // 14a. 纯棕色笔刷+金字 MAX、金色底盘+棕色笔刷+金字 MAX 均命中；纯金色底盘无棕色笔刷、三星普卡、实心金条均拒绝
        {
            petit::CoordMapper mapper(1280, 720);
            petit::Image frame(1280, 720, 3);
            frame.fill_bgr(220, 224, 228);

            const petit::Rect box_radiant_plain{180, 340, 100, 24};
            const petit::Rect box_radiant_gold_plate{380, 340, 100, 24};
            const petit::Rect box_gold_plate_only{580, 340, 100, 24};
            const petit::Rect box_three_stars{780, 340, 100, 24};
            const petit::Rect box_solid_gold_bar{980, 340, 100, 24};

            draw_brown_brush_with_gold_max(frame, box_radiant_plain, /*with_gold_plate=*/false);
            draw_brown_brush_with_gold_max(frame, box_radiant_gold_plate, /*with_gold_plate=*/true);

            // 仅金色底盘无棕色笔刷
            for (int y = box_gold_plate_only.y - 40; y < box_gold_plate_only.y - 4; ++y) {
                for (int x = box_gold_plate_only.x; x < box_gold_plate_only.right(); ++x) {
                    frame.set_bgr(x, y, 40, 198, 248);
                }
            }
            // 三颗金星在浅色底上（无棕色笔刷）
            for (int s_idx = -1; s_idx <= 1; ++s_idx) {
                const int sx = box_three_stars.x + box_three_stars.w / 2 + s_idx * 16;
                const int sy = box_three_stars.y - 16;
                for (int dy = -3; dy <= 3; ++dy) {
                    for (int dx = -3; dx <= 3; ++dx) {
                        frame.set_bgr(sx + dx, sy + dy, 30, 205, 250);
                    }
                }
            }
            // 棕色笔刷内实心金条（无字形镂空与多连通分量）
            {
                const int cx = box_solid_gold_bar.x + box_solid_gold_bar.w / 2;
                for (int y = box_solid_gold_bar.y - 26; y < box_solid_gold_bar.y - 8; ++y) {
                    for (int x = cx - 26; x < cx + 26; ++x) {
                        frame.set_bgr(x, y, 32, 62, 108);
                    }
                }
                for (int y = box_solid_gold_bar.y - 22; y < box_solid_gold_bar.y - 12; ++y) {
                    for (int x = cx - 18; x < cx + 18; ++x) {
                        frame.set_bgr(x, y, 28, 208, 252);
                    }
                }
            }

            expect_true(petit::is_album_creature_radiant_max(frame.view(), box_radiant_plain, mapper),
                        "14a brown brush with gold MAX must be detected");
            expect_true(petit::is_album_creature_radiant_max(frame.view(), box_radiant_gold_plate, mapper),
                        "14a gold plate + brown brush with gold MAX must be recovered via enclosure mask");
            expect_true(!petit::is_album_creature_radiant_max(frame.view(), box_gold_plate_only, mapper),
                        "14a gold plate without brown brush must not trigger false MAX");
            expect_true(!petit::is_album_creature_radiant_max(frame.view(), box_three_stars, mapper),
                        "14a normal 3-star badge without brown brush must not trigger false MAX");
            expect_true(!petit::is_album_creature_radiant_max(frame.view(), box_solid_gold_bar, mapper),
                        "14a solid gold rectangle without letter gaps must not trigger false MAX");
        }

        // 14b. JPEG 编码与魔数/体积校验（单格原图 <= kAlbumCropMaxBytes 且不含整屏与 UID）
        {
            petit::CoordMapper mapper(1280, 720);
            petit::Image frame(1280, 720, 3);
            frame.fill_bgr(190, 205, 220);
            const petit::Rect cell_box{220, 320, 96, 24};
            draw_brown_brush_with_gold_max(frame, cell_box, true);

            const auto raw_jpeg = petit::encode_bgr_to_baseline_jpeg(
                frame.subview(petit::Rect{180, 200, 112, 120}), 68);
            expect_true(petit::validate_album_jpeg_bytes(raw_jpeg),
                        "14b encoded baseline JPEG must pass SOI/EOI/size validation");

            std::vector<std::uint8_t> bad_magic = {0x89, 0x50, 0x4E, 0x47, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xD9};
            expect_true(!petit::validate_album_jpeg_bytes(bad_magic),
                        "14b PNG magic bytes must be rejected by JPEG validator");

            std::vector<std::uint8_t> oversized(petit::kAlbumCropMaxBytes + 8u, 0x00u);
            oversized[0] = 0xFFu;
            oversized[1] = 0xD8u;
            oversized[2] = 0xFFu;
            oversized[oversized.size() - 2] = 0xFFu;
            oversized[oversized.size() - 1] = 0xD9u;
            expect_true(!petit::validate_album_jpeg_bytes(oversized),
                        "14b oversized JPEG exceeding kAlbumCropMaxBytes must be rejected");

            const auto crop = petit::build_album_review_crop(
                frame.view(), cell_box, mapper, "fish", "2草鱼", "草鱼", true, false, true);
            expect_true(crop.has_value(), "14b single-cell review crop must be created");
            if (crop.has_value()) {
                expect_true(crop->width > 0 && crop->width <= petit::kAlbumCropMaxDim &&
                                crop->height > 0 && crop->height <= petit::kAlbumCropMaxDim,
                            "14b crop dimensions must be clamped within single-cell limit");
                expect_true(crop->jpeg_base64.rfind("/9j/", 0) == 0,
                            "14b base64 JPEG must start with /9j/ (FF D8 FF)");
                expect_true(crop->has_max_badge, "14b crop must preserve has_max_badge");
            }
            const auto uid_crop = petit::build_album_review_crop(
                frame.view(), cell_box, mapper, "fish", "UID:500000001", "", false, false, false);
            expect_true(!uid_crop.has_value(), "14b crop containing 9-digit UID text must be refused");
        }

        // 14c. 端到端扫描上报 radiant_species + unmatched_crops 且单页签严格封顶 32 张
        {
            petit::CoordMapper mapper(1280, 720);
            petit::Image radiant_frame(1280, 720, 3);
            radiant_frame.fill_bgr(215, 220, 225);
            const petit::Rect radiant_box{160, 320, 96, 24};
            draw_brown_brush_with_gold_max(radiant_frame, radiant_box, /*with_gold_plate=*/true);

            class RadiantFrames final : public petit::IFrameSource {
            public:
                petit::Image tpl;
                petit::Result<petit::Image> capture() override {
                    return petit::Result<petit::Image>::success(tpl.clone());
                }
            } frames;
            frames.tpl = std::move(radiant_frame);

            class RadiantAndManyUnmatchedOcr final : public petit::IOcrProvider {
            public:
                petit::Rect max_box;
                std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                    if (roi.y < 50 && roi.h < 120) {
                        return {
                            petit::OcrHit{"生物", petit::Rect{90, 20, 60, 24}, 0.98},
                            petit::OcrHit{"水生 2/139", petit::Rect{90, 48, 160, 24}, 0.98},
                        };
                    }
                    std::vector<petit::OcrHit> hits;
                    hits.push_back(petit::OcrHit{"红纹刺鳅", max_box, 0.97});
                    hits.push_back(petit::OcrHit{"银鲳", petit::Rect{360, 320, 80, 24}, 0.96});
                    // 故意注入 40 条未命中条目，验证单页签裁剪图上限严格封顶为 32 张
                    for (int i = 0; i < 40; ++i) {
                        const int col = i % 6;
                        const int row = i / 6;
                        hits.push_back(petit::OcrHit{
                            "误读鱼_" + std::to_string(i),
                            petit::Rect{180 + col * 140, 220 + row * 48, 90, 22},
                            0.85,
                        });
                    }
                    return hits;
                }
            } ocr;
            ocr.max_box = radiant_box;

            FakeClock clock;
            MockTouch touch;
            petit::TouchGuard guard(touch, petit::BackendCapability{});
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
            cfg.verify_entry = false;
            cfg.max_pages_per_category = 1;

            const auto res = petit::run_album_sync(ctx, cfg, &cat);
            expect_true(res.ok, "14c radiant + unmatched crops sync should succeed");
            expect_true(res.radiant_species.size() == 1 && res.radiant_species[0] == "红纹刺鳅",
                        "14c only radiant species with brown-brush gold MAX should be recorded");
            expect_true(res.unmatched_crops.size() == petit::kAlbumMaxCropsPerTab,
                        "14c unmatched_crops must be capped at exactly 32 per tab");
            const auto tab_it = res.tab_telemetry.find("fish");
            expect_true(tab_it != res.tab_telemetry.end() &&
                            tab_it->second.radiant_names.size() == 1 &&
                            tab_it->second.unmatched_crops.size() == petit::kAlbumMaxCropsPerTab,
                        "14c tab telemetry must carry radiant_names and 32-capped unmatched_crops");

            bool saw_radiant_and_crops_json = false;
            for (const auto& line : logs) {
                if (line.find("album_sync_done") == std::string::npos) continue;
                const std::size_t brace = line.find('{');
                if (brace == std::string::npos) continue;
                auto parsed = petit::parse_json(std::string_view(line).substr(brace));
                if (!parsed.ok() || !parsed.value.is_object()) continue;
                const auto* rad = parsed.value.find("radiant_species");
                const auto* crops = parsed.value.find("unmatched_crops");
                if (rad && rad->is_array() && rad->as_array().size() == 1 &&
                    rad->as_array()[0].as_string() == "红纹刺鳅" &&
                    crops && crops->is_array() && crops->as_array().size() == petit::kAlbumMaxCropsPerTab) {
                    saw_radiant_and_crops_json = true;
                }
            }
            expect_true(saw_radiant_and_crops_json,
                        "14c album_sync_done JSON must emit radiant_species and 32-capped unmatched_crops");
        }
    }

    // 15. PR #1939 严格多帧一致协议 + 万象 MAX 同帧名称成对采信
    {
        // 15a) 同名多帧 + 同帧精确非猜测名称配 MAX -> 采信名称与 MAX
        const auto ok_paired = petit::reconcile_album_cell_observations({
            {"红纹刺鳅", /*guessed=*/false, /*low_confidence=*/false, /*has_max_badge=*/false},
            {"红纹刺鳅", /*guessed=*/false, /*low_confidence=*/false, /*has_max_badge=*/true},
        });
        expect_true(!ok_paired.conflict && ok_paired.name == "红纹刺鳅" && ok_paired.radiant_max && !ok_paired.guessed,
                    "15a consistent name with same-frame MAX must be accepted");

        // 15b) 2 vs 1 多数票冲突 -> 严格置未知（name=""、conflict=true、radiant_max=false）
        const auto conflict_maj = petit::reconcile_album_cell_observations({
            {"红纹刺鳅", false, false, true},
            {"红纹刺鳅", false, false, true},
            {"银鲳", false, false, false},
        });
        expect_true(conflict_maj.conflict && conflict_maj.name.empty() && !conflict_maj.radiant_max,
                    "15b majority name conflict must strictly resolve to unknown without radiant_max");

        // 15c) MAX 仅出现在无名帧或猜测帧 -> 绝不跨帧迁移给另一帧的精确名称
        const auto unpaired_max_empty = petit::reconcile_album_cell_observations({
            {"红纹刺鳅", /*guessed=*/false, /*low_confidence=*/false, /*has_max_badge=*/false},
            {"", /*guessed=*/false, /*low_confidence=*/false, /*has_max_badge=*/true},
        });
        expect_true(!unpaired_max_empty.conflict && unpaired_max_empty.name == "红纹刺鳅" &&
                        !unpaired_max_empty.radiant_max,
                    "15c MAX on nameless frame must not transfer to another frame's name");

        const auto unpaired_max_guessed = petit::reconcile_album_cell_observations({
            {"红纹刺鳅", /*guessed=*/false, /*low_confidence=*/false, /*has_max_badge=*/false},
            {"红纹刺鳅", /*guessed=*/true, /*low_confidence=*/false, /*has_max_badge=*/true},
        });
        expect_true(!unpaired_max_guessed.conflict && unpaired_max_guessed.name == "红纹刺鳅" &&
                        !unpaired_max_guessed.radiant_max,
                    "15c MAX on guessed frame must not mark radiant_max");

        // 15d) 端到端多页回归：前页已合法确认 A，后页某格发生 A/B 多帧冲突时绝不抹除前页已确认的 A，
        //      同时拒绝冲突格的 B 且正常保留后页另一无冲突格的 C。
        {
            std::string fishA, fishB, fishC;
            for (const auto& sp : cat.all()) {
                if (sp.kind == "fish") {
                    if (fishA.empty()) fishA = sp.name;
                    else if (fishB.empty() && sp.name != fishA) fishB = sp.name;
                    else if (fishC.empty() && sp.name != fishA && sp.name != fishB) {
                        fishC = sp.name;
                        break;
                    }
                }
            }
            expect_true(!fishA.empty() && !fishB.empty() && !fishC.empty(), "15d catalog has >=3 fish");

            FakeClock clock;
            MockTouch touch;
            petit::TouchGuard guard(touch, petit::BackendCapability{});
            // 帧序列：scroll_category_to_top(2帧同色停顶) + page0(green=40) + wait_settled(2帧green=120) +
            //         page1(green=120) + wait_settled(2帧green=120) + page2(同页静止green=120)
            SeqFrames frames;
            frames.greens = {40, 40, 40, 120, 120, 120, 120, 120, 120, 120, 120};
            SeqOcr ocr;
            ocr.pages = {
                // Page 0（green=40）：合法确认 fishA
                {petit::OcrHit{fishA, petit::Rect{150, 200, 100, 24}, 0.96}},
                // Page 1 第 1 拍（green=120）：格 1 读成 fishA，格 2 读成 fishC
                {petit::OcrHit{fishA, petit::Rect{150, 200, 100, 24}, 0.95},
                 petit::OcrHit{fishC, petit::Rect{350, 200, 100, 24}, 0.95}},
                // Page 1 静止复读拍（green=120）：格 1 冲突读成 fishB，格 2 仍一致读成 fishC
                {petit::OcrHit{fishB, petit::Rect{150, 200, 100, 24}, 0.95},
                 petit::OcrHit{fishC, petit::Rect{350, 200, 100, 24}, 0.95}},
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
            cfg.verify_entry = false;
            cfg.boundary_repeats = 1;
            cfg.max_pages_per_category = 4;

            const auto res = petit::run_album_sync(ctx, cfg, &cat);
            expect_true(res.ok, "15d multi-page conflict preservation scan should succeed");
            bool hasA = false, hasB = false, hasC = false;
            for (const auto& n : res.collected_names) {
                if (n == fishA) hasA = true;
                if (n == fishB) hasB = true;
                if (n == fishC) hasC = true;
            }
            expect_true(hasA, "15d previously confirmed A from page 0 must NOT be erased by later-page A/B conflict");
            expect_true(!hasB, "15d conflicting B on page 1 must be rejected");
            expect_true(hasC, "15d non-conflicting C on page 1 must still be recorded");

            const auto tab_it = res.tab_telemetry.find("fish");
            bool tabHasA = false, tabHasB = false, tabHasC = false;
            if (tab_it != res.tab_telemetry.end()) {
                for (const auto& n : tab_it->second.names) {
                    if (n == fishA) tabHasA = true;
                    if (n == fishB) tabHasB = true;
                    if (n == fishC) tabHasC = true;
                }
            }
            expect_true(tabHasA && !tabHasB && tabHasC,
                        "15d tab_telemetry.names must keep A and C while rejecting conflicting B");
        }
    }

    if (g_failures == 0) {
        std::cout << "[PASS] test_task_album_sync (all checks passed)\n";
        return 0;
    }
    std::cerr << "[FAIL] test_task_album_sync (" << g_failures << " failures)\n";
    return 1;
}
