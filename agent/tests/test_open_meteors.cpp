#include "petit/task_open_meteors.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/perception/onnx/backpack_item_recognizer.hpp"
#include "petit/png_loader.hpp"
#include "tasks/routine/open_meteors_internal.hpp"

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

void append_le32_om(std::vector<std::uint8_t>& buf, std::uint32_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 16u) & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 24u) & 0xFFu));
}

void append_le16_om(std::vector<std::uint8_t>& buf, std::uint16_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
}

petit::BackpackPrototypeBank make_meteor_test_bank() {
    auto unit = [](int axis) {
        std::array<float, 128> v{};
        v[static_cast<std::size_t>(axis)] = 1.0f;
        return v;
    };
    const std::vector<std::array<float, 128>> rows = {
        unit(0), // 0: 飞流星 (Consumables)
        unit(1), // 1: 漂流星 (Consumables)
        unit(2), // 2: 旅行漂流星 (Consumables)
        unit(3), // 3: 苹果 (Consumables)
        unit(4), // 4: 飞流星碎片 (Consumables，应拒绝)
        unit(5), // 5: 创想卡：飞流星 (DIYCard，应被 exclude_cards 屏蔽)
    };
    std::vector<std::uint8_t> bytes{'B', 'P', 'B', 'K'};
    append_le32_om(bytes, 1u);
    append_le32_om(bytes, static_cast<std::uint32_t>(rows.size()));
    append_le32_om(bytes, 128u);
    append_le32_om(bytes, 0u);
    for (const auto& r : rows) {
        for (float f : r) {
            append_le16_om(bytes, petit::BackpackPrototypeBank::fp32_to_fp16(f));
        }
    }
    petit::BackpackPrototypeBank bank;
    CHECK(bank.load_bank_bytes(bytes).ok());
    const char* catalog_json = R"({
        "version": 1,
        "items": [
            {"id": 25036, "n": "飞流星", "t": "Consumables", "c": 0},
            {"id": 25037, "n": "漂流星", "t": "Consumables", "c": 0},
            {"id": 200000, "n": "旅行漂流星", "t": "Consumables", "c": 0},
            {"id": 10001, "n": "苹果", "t": "Consumables", "c": 0},
            {"id": 25099, "n": "飞流星碎片", "t": "Consumables", "c": 0},
            {"id": 1125036, "n": "创想卡：飞流星", "t": "DIYCard", "c": 1}
        ]
    })";
    CHECK(bank.load_catalog_json(catalog_json).ok());
    return bank;
}

void paint_meteor_slot_icon(petit::Image& img, petit::Point center,
                            std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    img.fill_rect_bgr({center.x - 20, center.y - 20, 40, 40}, b, g, r);
    img.fill_rect_bgr({center.x - 8, center.y - 8, 16, 16},
                      static_cast<std::uint8_t>(b / 2),
                      static_cast<std::uint8_t>(g / 2),
                      static_cast<std::uint8_t>(r / 2));
}

std::array<float, 3> sample_nchw_center_rgb_om(const float* nchw) {
    constexpr int kS = 96;
    double r = 0.0, g = 0.0, b = 0.0;
    int cnt = 0;
    for (int y = 24; y < 72; ++y) {
        for (int x = 24; x < 72; ++x) {
            const int idx = y * kS + x;
            r += nchw[idx];
            g += nchw[kS * kS + idx];
            b += nchw[2 * kS * kS + idx];
            ++cnt;
        }
    }
    return {static_cast<float>(r / cnt), static_cast<float>(g / cnt), static_cast<float>(b / cnt)};
}

void test_recognizer_detect_and_fallback() {
    using petit::open_meteors_detail::build_meteor_grid_slot_rois;
    using petit::open_meteors_detail::detect_meteors_in_grid;
    using petit::open_meteors_detail::kBagGridRoi;

    // 1. 4x8 格位 ROI 几何校验（正方形且全部落于 kBagGridRoi 内）
    const auto rois_720 = build_meteor_grid_slot_rois(kBagGridRoi, 1.0, 1.0, 1280, 720);
    CHECK(rois_720.size() == 32u);
    for (const auto& r : rois_720) {
        CHECK(r.w == r.h && r.w == 66);
        CHECK(r.x >= kBagGridRoi.x && r.right() <= kBagGridRoi.right());
        CHECK(r.y >= kBagGridRoi.y && r.bottom() <= kBagGridRoi.bottom());
    }
    const auto rois_1080 = build_meteor_grid_slot_rois(kBagGridRoi, 1.5, 1.5, 1920, 1080);
    CHECK(rois_1080.size() == 32u);
    CHECK(rois_1080[0].w == rois_1080[0].h && rois_1080[0].w == 99);

    auto make_color_hook = []() {
        return [](const float* nchw,
                  std::vector<float>& emb,
                  std::vector<float>& quality,
                  std::vector<float>& state,
                  std::string&) -> bool {
            const auto rgb = sample_nchw_center_rgb_om(nchw);
            emb.assign(128u, 0.0f);
            quality = {6.0f, 0.0f, 0.0f, 0.0f, -4.0f};
            state = {-4.0f, -4.0f, -4.0f, -4.0f};
            if (rgb[0] > 0.55f && rgb[1] < 0.35f && rgb[2] < 0.35f) {
                emb[0] = 1.0f; // 红 -> 飞流星
            } else if (rgb[1] > 0.55f && rgb[0] < 0.35f && rgb[2] < 0.35f) {
                emb[1] = 1.0f; // 绿 -> 漂流星
            } else if (rgb[0] > 0.55f && rgb[1] > 0.55f && rgb[2] < 0.35f) {
                emb[2] = 1.0f; // 黄 -> 旅行漂流星
            } else if (rgb[2] > 0.55f && rgb[0] < 0.35f && rgb[1] < 0.35f) {
                emb[3] = 1.0f; // 蓝 -> 苹果（非流星）
            } else if (rgb[0] > 0.55f && rgb[2] > 0.55f && rgb[1] < 0.35f) {
                emb[4] = 1.0f; // 洋红 -> 飞流星碎片（应拒绝）
            } else {
                emb[70] = 1.0f; // Uncertain
            }
            return true;
        };
    };

    petit::BackpackItemRecognizer bp;
    bp.set_bank(make_meteor_test_bank());
    bp.set_infer_hook_for_test(make_color_hook());

    // 2. 模型直接识别飞流星/漂流星/旅行漂流星，拒绝苹果与飞流星碎片（无需 PNG 模板）
    petit::Image canvas(1280, 720, 3);
    canvas.fill_bgr(45, 50, 58);
    paint_meteor_slot_icon(canvas, {932, 100}, 20, 20, 240);  // (0,0) 红 -> 飞流星
    paint_meteor_slot_icon(canvas, {1002, 100}, 20, 240, 20); // (0,1) 绿 -> 漂流星
    paint_meteor_slot_icon(canvas, {1073, 100}, 240, 20, 20); // (0,2) 蓝 -> 苹果
    paint_meteor_slot_icon(canvas, {1143, 100}, 240, 20, 240);// (0,3) 洋红 -> 飞流星碎片
    paint_meteor_slot_icon(canvas, {932, 170}, 20, 240, 240); // (1,0) 黄 -> 旅行漂流星

    const auto all_hits = detect_meteors_in_grid(
        canvas.view(), nullptr, nullptr, petit::MeteorFilter::All, 1.0, 1.0, 0.80, kBagGridRoi, &bp);
    CHECK(all_hits.size() == 3u);
    if (all_hits.size() == 3u) {
        CHECK(all_hits[0].kind == petit::MeteorKind::Flying);
        CHECK(std::abs(all_hits[0].center.x - 932) <= 2 && std::abs(all_hits[0].center.y - 100) <= 2);
        CHECK(all_hits[1].kind == petit::MeteorKind::Drifting);
        CHECK(std::abs(all_hits[1].center.x - 1002) <= 2 && std::abs(all_hits[1].center.y - 100) <= 2);
        CHECK(all_hits[2].kind == petit::MeteorKind::Drifting);
        CHECK(std::abs(all_hits[2].center.x - 932) <= 2 && std::abs(all_hits[2].center.y - 170) <= 2);
    }

    const auto fly_only = detect_meteors_in_grid(
        canvas.view(), nullptr, nullptr, petit::MeteorFilter::Flying, 1.0, 1.0, 0.80, kBagGridRoi, &bp);
    CHECK(fly_only.size() == 1u && fly_only[0].kind == petit::MeteorKind::Flying);

    // 3. 全页为确定非流星/空格（无 Uncertain）时直接返回空，不触发误检
    petit::Image apple_only(1280, 720, 3);
    apple_only.fill_bgr(45, 50, 58);
    paint_meteor_slot_icon(apple_only, {932, 100}, 240, 20, 20); // 蓝 -> 苹果
    const auto none_hits = detect_meteors_in_grid(
        apple_only.view(), nullptr, nullptr, petit::MeteorFilter::All, 1.0, 1.0, 0.80, kBagGridRoi, &bp);
    CHECK(none_hits.empty());

    // 4. 0 命中且存在 Uncertain 槽位 / 推理失败返回 nullopt 时，无缝回退 BGR 滑窗模板匹配
    const std::filesystem::path res_root = find_repo_resource_root();
    CHECK(!res_root.empty());
    if (!res_root.empty()) {
        auto fly_res = petit::load_png_file(res_root / "image/ui/meteor_flying.png");
        auto dri_res = petit::load_png_file(res_root / "image/ui/meteor_drifting.png");
        CHECK(fly_res.ok() && dri_res.ok());
        if (fly_res.ok() && dri_res.ok()) {
            const petit::Image fly_bgr = petit::to_bgr24(fly_res.value.view());
            const petit::Image dri_bgr = petit::to_bgr24(dri_res.value.view());
            petit::Image unc_canvas(1280, 720, 3);
            unc_canvas.fill_bgr(45, 50, 58);
            blit_bgr(unc_canvas, fly_bgr, 912, 80); // 位于 (932, 100)

            petit::BackpackItemRecognizer unc_bp;
            unc_bp.set_bank(make_meteor_test_bank());
            unc_bp.set_infer_hook_for_test([](const float*,
                                              std::vector<float>& emb,
                                              std::vector<float>& quality,
                                              std::vector<float>& state,
                                              std::string&) {
                emb.assign(128u, 0.0f);
                emb[88] = 1.0f; // 始终 Uncertain
                quality = {6.0f, 0.0f, 0.0f, 0.0f, -4.0f};
                state = {-4.0f, -4.0f, -4.0f, -4.0f};
                return true;
            });
            const auto fly_v = fly_bgr.view();
            const auto dri_v = dri_bgr.view();
            const auto unc_fb = detect_meteors_in_grid(
                unc_canvas.view(), &fly_v, &dri_v, petit::MeteorFilter::All, 1.0, 1.0, 0.80, kBagGridRoi, &unc_bp);
            CHECK(unc_fb.size() == 1u && unc_fb[0].kind == petit::MeteorKind::Flying);

            // 推理失败（nullopt）同样回退 BGR 模板匹配
            petit::BackpackItemRecognizer fail_bp;
            fail_bp.set_bank(make_meteor_test_bank());
            fail_bp.set_infer_hook_for_test([](const float*, std::vector<float>&, std::vector<float>&,
                                               std::vector<float>&, std::string& err) {
                err = "infer_fail";
                return false;
            });
            const auto fail_fb = detect_meteors_in_grid(
                unc_canvas.view(), &fly_v, &dri_v, petit::MeteorFilter::All, 1.0, 1.0, 0.80, kBagGridRoi, &fail_bp);
            CHECK(fail_fb.size() == 1u && fail_fb[0].kind == petit::MeteorKind::Flying);
        }
    }

    // 5. 端到端 run_open_meteors 通过 ctx.coastal_ai 挂载识别器（零 PNG 模板，保留 Stage 2 详情 OCR 复核）
    {
        MockMeteorScene scene;
        scene.empty_bag_frame = petit::Image(1280, 720, 3);
        scene.empty_bag_frame.fill_bgr(45, 50, 58);
        scene.fly_slot = petit::Point{932, 100};
        scene.dri_slot = petit::Point{1002, 100};
        scene.fly_tpl = petit::Image(40, 40, 3);
        scene.fly_tpl.fill_bgr(20, 20, 240); // 红 -> 飞流星
        scene.fly_tpl.fill_rect_bgr({12, 12, 16, 16}, 10, 10, 120);
        scene.dri_tpl = petit::Image(40, 40, 3);
        scene.dri_tpl.fill_bgr(20, 240, 20); // 绿 -> 漂流星
        scene.dri_tpl.fill_rect_bgr({12, 12, 16, 16}, 10, 120, 10);

        petit::CoastalAiBundle bundle;
        bundle.backpack_item_ai.set_bank(make_meteor_test_bank());
        bundle.backpack_item_ai.set_infer_hook_for_test(make_color_hook());

        FakeClock clk;
        FakeTouchBackend backend;
        backend.on_click = [&](int x, int y) { scene.handle_click(x, y); };
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));

        petit::TaskContext ctx;
        ctx.frames = &scene;
        ctx.ocr = &scene;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.coastal_ai = &bundle;

        petit::OpenMeteorsConfig cfg;
        cfg.meteor_types = petit::MeteorFilter::All;
        cfg.max_open = 2;

        const auto res = petit::run_open_meteors(ctx, cfg, nullptr, nullptr);
        CHECK(res.succeeded);
        CHECK(res.stop_reason == "max_open_reached");
        CHECK(res.opened_flying == 1);
        CHECK(res.opened_drifting == 1);
    }
}

}  // namespace

int main() {
    test_config_parsing();
    test_ocr_classifiers();
    test_detect_and_run_flow();
    test_recognizer_detect_and_fallback();
    if (g_failed == 0) {
        std::cout << "[PASS] test_open_meteors: all checks passed\n";
        return 0;
    }
    std::cerr << "[FAIL] test_open_meteors: " << g_failed << " checks failed\n";
    return 1;
}
