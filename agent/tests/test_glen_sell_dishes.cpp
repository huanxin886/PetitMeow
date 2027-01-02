#include "test_framework.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/frame_stamp.hpp"
#include "petit/glen_sell.hpp"
#include "petit/glen_sell_dishes.hpp"
#include "petit/harvest_catalog.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"

namespace {

class SimClock final : public petit::IClock {
public:
    double now = 100.0;
    double now_s() const override { return now; }
    void sleep_s(double s) override {
        if (s > 0.0) now += s;
    }
};

struct RecordedClick {
    int x = 0;
    int y = 0;
};

class RecordingTouch final : public petit::ITouchBackend {
public:
    std::vector<RecordedClick> clicks;
    int swipes = 0;
    std::function<void(int, int)> on_click;

    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int x, int y, int, int) override {
        clicks.push_back({x, y});
        if (on_click) on_click(x, y);
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override {
        ++swipes;
        return true;
    }
};

class StampedFnFrameSource final : public petit::IFrameSource {
public:
    explicit StampedFnFrameSource(std::function<petit::StampedFrame()> fn) : fn_(std::move(fn)) {}
    petit::Result<petit::Image> capture() override {
        auto sf = fn_();
        return petit::Result<petit::Image>::success(std::move(sf.image));
    }
    petit::Result<petit::StampedFrame> capture_stamped() override {
        return petit::Result<petit::StampedFrame>::success(fn_());
    }

private:
    std::function<petit::StampedFrame()> fn_;
};

class FnOcrProvider final : public petit::IOcrProvider {
public:
    explicit FnOcrProvider(std::function<std::vector<petit::OcrHit>(const petit::Rect&)> fn)
        : fn_(std::move(fn)) {}
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        return fn_ ? fn_(roi) : std::vector<petit::OcrHit>{};
    }

private:
    std::function<std::vector<petit::OcrHit>(const petit::Rect&)> fn_;
};

// 绘制占据纹理的背包槽（标准差 >= 8.0，使 GlenSellVision::is_tile_occupied 返回 true）
void paint_occupied_tile(petit::Image& img, const petit::Rect& box) {
    const petit::Rect b = box.clamped(img.width(), img.height());
    for (int y = b.y; y < b.bottom(); ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = b.x; x < b.right(); ++x) {
            std::uint8_t* p = row + x * img.channels();
            const std::uint8_t v = (((x + y) % 2) == 0) ? 180u : 80u;
            p[0] = v;
            p[1] = v;
            p[2] = v;
        }
    }
}

// 绘制已选中双角标（右上橙色 '-' + 左上深色角标，使 GlenSellVision::is_tile_selected 返回 true）
void paint_selected_badges(petit::Image& img, const petit::Rect& box) {
    const petit::Rect tb = box.clamped(img.width(), img.height());
    const petit::Rect tr = petit::Rect{tb.x + tb.w * 68 / 100, tb.y, tb.w * 32 / 100, tb.h * 32 / 100}
                               .clamped(img.width(), img.height());
    const petit::Rect tl = petit::Rect{tb.x, tb.y, tb.w * 36 / 100, tb.h * 32 / 100}
                               .clamped(img.width(), img.height());
    for (int y = tr.y; y < tr.bottom(); ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = tr.x; x < tr.right(); ++x) {
            std::uint8_t* p = row + x * img.channels();
            p[0] = 30;  // B
            p[1] = 140; // G
            p[2] = 240; // R
        }
    }
    for (int y = tl.y; y < tl.bottom(); ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = tl.x; x < tl.right(); ++x) {
            std::uint8_t* p = row + x * img.channels();
            p[0] = 20;
            p[1] = 20;
            p[2] = 20;
        }
    }
}

petit::DishCatalog make_test_dish_catalog() {
    petit::DishCatalog cat;
    const char* recipes_json = R"([
        {"id":"菌菇汤","name":"菌菇汤","category":"simple","stamina":30,"buffFamily":"none","buffLabel":""},
        {"id":"海鲜烩饭","name":"海鲜烩饭","category":"signature","stamina":50,"buffFamily":"none","buffLabel":""},
        {"id":"炒鲜蔬","name":"炒鲜蔬","category":"simple","stamina":40,"buffFamily":"sow","buffLabel":"大力播洒一阶"},
        {"id":"奇迹盛宴丰年饭","name":"奇迹盛宴丰年饭","category":"miracle","stamina":80,"buffFamily":"none","buffLabel":""}
    ])";
    const auto r = cat.load_recipes_json(recipes_json);
    EXPECT_TRUE(r.ok());

    petit::HarvestCatalog harvest;
    (void)harvest.load_from_json(R"({
        "species": [
            {"id":"fish_01","kind":"fish","name":"金枪鱼","name_en":"Tuna","rarity":"normal","rank":1,"price":100}
        ]
    })");
    cat.register_material_names(harvest);
    return cat;
}

bool rect_overlaps(const petit::Rect& a, const petit::Rect& b) {
    return a.x < b.right() && b.x < a.right() && a.y < b.bottom() && b.y < a.bottom();
}

} // namespace

PETIT_TEST(glen_sell_dishes_config_forbids_auto_confirm_sell_and_parses_plan) {
    const auto bad = petit::GlenSellDishesConfig::from_json(R"({"mode":"preselect","auto_confirm_sell":true})");
    EXPECT_FALSE(bad.valid);
    EXPECT_FALSE(bad.auto_confirm_sell);
    EXPECT_EQ(bad.invalid_reason, std::string("auto_confirm_sell_forbidden"));

    // 嵌套在 plan_json 中的 auto_confirm_sell:true 同样硬拦截
    const auto bad_nested = petit::GlenSellDishesConfig::from_json(
        R"({"mode":"preselect","plan_json":"{\"auto_confirm_sell\":true,\"items\":[{\"name\":\"菌菇汤\",\"unit_price\":120,\"sell_count\":2}]}"})");
    EXPECT_FALSE(bad_nested.valid);
    EXPECT_FALSE(bad_nested.auto_confirm_sell);

    const auto ok_cfg = petit::GlenSellDishesConfig::from_json(
        R"({"mode":"preselect","protect_buff":true,"protect_miracle":true,"scan_id":"s99","plan_json":"{\"items\":[{\"name\":\"菌菇汤\",\"unit_price\":120,\"sell_count\":2,\"slot_index\":0,\"expected_unit_prices\":[120,120]}]}"})");
    EXPECT_TRUE(ok_cfg.valid);
    EXPECT_EQ(ok_cfg.mode, petit::GlenDishMode::Preselect);
    EXPECT_EQ(ok_cfg.scan_id, std::string("s99"));
    EXPECT_EQ(ok_cfg.plan_items.size(), 1u);
    EXPECT_EQ(ok_cfg.plan_items[0].name, std::string("菌菇汤"));
    EXPECT_EQ(ok_cfg.plan_items[0].unit_price, 120);
    EXPECT_EQ(ok_cfg.plan_items[0].sell_count, 2);
    EXPECT_EQ(ok_cfg.plan_items[0].expected_unit_prices.size(), 2u);
}

PETIT_TEST(glen_sell_dishes_hard_blocks_forbidden_sell_zone) {
    petit::CoordMapper mapper(1280, 720);
    RecordingTouch touch;
    SimClock clock;
    petit::TouchGuard guard(touch, petit::BackendCapability{});
    petit::TaskContext ctx{};
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    petit::GlenDishFrameStream stream;

    // 命中出售按钮禁区 (620, 625, 250, 90)：拦截且不推进输入时间戳
    EXPECT_FALSE(petit::GlenDishVision::safe_click(ctx, {745, 670}, &stream));
    EXPECT_EQ(touch.clicks.size(), 0u);
    EXPECT_EQ(stream.last_input_monotonic_ns(), -1);

    // 滑动穿越出售按钮禁区：同样拦截
    EXPECT_FALSE(petit::GlenDishVision::safe_swipe(ctx, {745, 700}, {745, 500}, 200, &stream));
    EXPECT_EQ(touch.swipes, 0);

    // 禁区外合法点击：允许并推进输入时间戳
    EXPECT_TRUE(petit::GlenDishVision::safe_click(ctx, {920, 100}, &stream));
    EXPECT_EQ(touch.clicks.size(), 1u);
    EXPECT_TRUE(stream.last_input_monotonic_ns() > 0);
}

PETIT_TEST(glen_sell_dishes_frame_stream_rejects_stale_and_blank_frames) {
    SimClock clock;
    petit::CoordMapper mapper(1280, 720);
    RecordingTouch touch;
    petit::TouchGuard guard(touch, petit::BackendCapability{});

    int call_count = 0;
    StampedFnFrameSource frames([&]() {
        ++call_count;
        petit::StampedFrame sf{};
        sf.image = petit::Image(64, 64, petit::PixelFormat::BGR24);
        sf.stamp.protocol_version = petit::kFrameStampProtocolVersion;
        sf.stamp.generation = 1;
        if (call_count == 1) {
            // 首帧：正常帧
            sf.stamp.monotonic_ns = 100'000'000'000LL;
            sf.stamp.frame_seq = 10;
        } else if (call_count == 2) {
            // 点击后的旧帧（时间戳早于点击）
            sf.stamp.monotonic_ns = 100'000'000'000LL;
            sf.stamp.frame_seq = 10;
        } else if (call_count == 3) {
            // 空白占位帧（应拒绝）
            sf.stamp.monotonic_ns = 100'200'000'000LL;
            sf.stamp.frame_seq = 11;
            sf.stamp.blank_seeded = true;
        } else {
            // 合法新帧（晚于点击且序号递增）
            sf.stamp.monotonic_ns = 100'300'000'000LL;
            sf.stamp.frame_seq = 12;
        }
        return sf;
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    petit::GlenDishFrameStream stream;
    const auto init = stream.capture_initial(ctx, 1.0, 0.02);
    EXPECT_TRUE(init.ok());

    clock.now = 100.1;
    EXPECT_TRUE(petit::GlenDishVision::safe_click(ctx, {920, 100}, &stream));

    const auto after = stream.capture_after_input(ctx, 0.1, 1.0, 0.02);
    EXPECT_TRUE(after.ok());
    EXPECT_EQ(after.value.stamp.frame_seq, 12);
    EXPECT_EQ(stream.stale_frames_rejected(), 2);

    // 永远只返回旧帧时必须超时报错 stale_frame_timeout
    StampedFnFrameSource stuck_frames([&]() {
        petit::StampedFrame sf{};
        sf.image = petit::Image(64, 64, petit::PixelFormat::BGR24);
        sf.stamp.protocol_version = petit::kFrameStampProtocolVersion;
        sf.stamp.generation = 1;
        sf.stamp.monotonic_ns = 100'000'000'000LL;
        sf.stamp.frame_seq = 12;
        return sf;
    });
    ctx.frames = &stuck_frames;
    clock.now = 101.0;
    EXPECT_TRUE(petit::GlenDishVision::safe_click(ctx, {920, 100}, &stream));
    const auto timeout_res = stream.capture_after_input(ctx, 0.1, 0.15, 0.03);
    EXPECT_FALSE(timeout_res.ok());
    EXPECT_EQ(timeout_res.error, std::string("stale_frame_timeout"));
}

PETIT_TEST(glen_sell_dishes_scan_emits_structured_metric_and_skips_materials) {
    SimClock clock;
    petit::CoordMapper mapper(1280, 720);
    const auto slots = petit::GlenSellVision::compute_grid_slot_rects(mapper);
    const auto catalog = make_test_dish_catalog();

    // 3 格占用：槽0=菌菇汤(3份@120), 槽1=金枪鱼(非料理材料跳过), 槽2=奇迹盛宴丰年饭(1份@500)
    int active_slot = -1;
    bool selected[3] = {false, false, false};
    std::int64_t seq = 1;

    RecordingTouch touch;
    touch.on_click = [&](int x, int y) {
        // 核对任何点击都不落入出售禁区
        EXPECT_FALSE(petit::GlenSellVision::is_point_in_forbidden_sell_zone({x, y}, mapper));
        for (int i = 0; i < 3; ++i) {
            const auto& tb = slots[static_cast<std::size_t>(i)];
            if (x >= tb.x && x < tb.right() && y >= tb.y && y < tb.bottom()) {
                // 右上角为反选，中心为选中
                if (x >= tb.x + tb.w * 68 / 100 && y <= tb.y + tb.h * 32 / 100) {
                    selected[i] = false;
                    if (active_slot == i) active_slot = -1;
                } else {
                    selected[i] = true;
                    active_slot = i;
                }
                break;
            }
        }
        clock.now += 0.05;
        ++seq;
    };

    StampedFnFrameSource frames([&]() {
        petit::StampedFrame sf{};
        sf.image = petit::Image(1280, 720, petit::PixelFormat::BGR24);
        for (int i = 0; i < 3; ++i) {
            paint_occupied_tile(sf.image, slots[static_cast<std::size_t>(i)]);
            if (selected[i]) paint_selected_badges(sf.image, slots[static_cast<std::size_t>(i)]);
        }
        sf.stamp.protocol_version = petit::kFrameStampProtocolVersion;
        sf.stamp.generation = 1;
        sf.stamp.monotonic_ns = static_cast<std::int64_t>(clock.now * 1e9) + 1000;
        sf.stamp.frame_seq = seq;
        return sf;
    });

    const auto name_roi = petit::GlenSellVision::bubble_name_roi(mapper);
    const auto price_roi = petit::GlenDishVision::bubble_price_roi(mapper);
    const auto stam_roi = petit::GlenDishVision::bubble_stamina_roi(mapper);
    const auto qty_roi = petit::GlenSellVision::slider_qty_roi(mapper);

    FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (active_slot < 0) return {};
        if (rect_overlaps(roi, name_roi) && roi.y < 210 && roi.h >= 100) {
            if (active_slot == 0) return {petit::OcrHit{"菌菇汤", name_roi, 0.99}};
            if (active_slot == 1) return {petit::OcrHit{"金枪鱼", name_roi, 0.98}};
            if (active_slot == 2) return {petit::OcrHit{"奇迹盛宴丰年饭", name_roi, 0.99}};
        }
        if (rect_overlaps(roi, price_roi) && roi.y >= 230 && roi.y < 340) {
            if (active_slot == 0) return {petit::OcrHit{"120", price_roi, 0.99}};
            if (active_slot == 2) return {petit::OcrHit{"500", price_roi, 0.99}};
        }
        if (rect_overlaps(roi, stam_roi) && roi.y >= 185 && roi.y <= 215 && roi.h < 90) {
            if (active_slot == 0) return {petit::OcrHit{"体力 +30", stam_roi, 0.95}};
            if (active_slot == 2) return {petit::OcrHit{"体力 +80", stam_roi, 0.95}};
        }
        if (rect_overlaps(roi, qty_roi)) {
            if (active_slot == 0) return {petit::OcrHit{"1/3", qty_roi, 0.98}};
            if (active_slot == 2) return {petit::OcrHit{"1/1", qty_roi, 0.98}};
        }
        return {};
    });

    petit::TouchGuard guard(touch, petit::BackendCapability{});
    std::vector<std::string> emitted_logs;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view line) { emitted_logs.emplace_back(line); };

    auto cfg = petit::GlenSellDishesConfig::from_json(R"({"mode":"scan","scan_id":"scan_unit_1","max_scroll_pages":1})");
    const auto res = petit::run_glen_sell_dishes(ctx, cfg, &catalog);
    EXPECT_TRUE(res.ok);
    EXPECT_FALSE(res.sold_clicked);
    EXPECT_TRUE(res.scan_metric_emitted);
    EXPECT_EQ(res.skipped_non_dish, 1);
    EXPECT_EQ(res.scanned_dishes.size(), 2u);
    EXPECT_EQ(res.scanned_dishes[0].name, std::string("菌菇汤"));
    EXPECT_EQ(res.scanned_dishes[0].unit_price, 120);
    EXPECT_EQ(res.scanned_dishes[0].count, 3);
    EXPECT_EQ(res.scanned_dishes[0].stamina, 30);
    EXPECT_FALSE(res.scanned_dishes[0].is_miracle);
    EXPECT_EQ(res.scanned_dishes[1].name, std::string("奇迹盛宴丰年饭"));
    EXPECT_TRUE(res.scanned_dishes[1].is_miracle);

    // 所有格子扫完均已反选恢复
    EXPECT_FALSE(selected[0]);
    EXPECT_FALSE(selected[1]);
    EXPECT_FALSE(selected[2]);

    // 校验发射的 @@PETIT:METRIC@@ glen_dish_scan_result JSON Schema
    bool found_metric = false;
    for (const auto& line : emitted_logs) {
        if (line.find("glen_dish_scan_result") != std::string::npos) {
            found_metric = true;
            const auto pos = line.find('{');
            EXPECT_TRUE(pos != std::string::npos);
            const auto parsed = petit::parse_json(line.substr(pos));
            EXPECT_TRUE(parsed.ok());
            const auto* dishes_arr = parsed.value.find("dishes");
            EXPECT_TRUE(dishes_arr != nullptr && dishes_arr->is_array());
            EXPECT_EQ(dishes_arr->as_array().size(), 2u);
        }
    }
    EXPECT_TRUE(found_metric);
}

PETIT_TEST(glen_sell_dishes_scan_aborts_on_unreadable_unknown_without_emitting_partial_result) {
    SimClock clock;
    petit::CoordMapper mapper(1280, 720);
    const auto slots = petit::GlenSellVision::compute_grid_slot_rects(mapper);
    const auto catalog = make_test_dish_catalog();

    bool selected = false;
    RecordingTouch touch;
    touch.on_click = [&](int x, int y) {
        const auto& tb = slots[0];
        if (x >= tb.x + tb.w * 68 / 100 && y <= tb.y + tb.h * 32 / 100) {
            selected = false;
        } else {
            selected = true;
        }
    };

    StampedFnFrameSource frames([&]() {
        petit::StampedFrame sf{};
        sf.image = petit::Image(1280, 720, petit::PixelFormat::BGR24);
        paint_occupied_tile(sf.image, slots[0]);
        if (selected) paint_selected_badges(sf.image, slots[0]);
        return sf;
    });
    // 始终返回未知乱码
    FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (selected && rect_overlaps(roi, petit::GlenSellVision::bubble_name_roi(mapper))) {
            return {petit::OcrHit{"乱码未知物品XYZ", roi, 0.5}};
        }
        return {};
    });

    petit::TouchGuard guard(touch, petit::BackendCapability{});
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    auto cfg = petit::GlenSellDishesConfig::from_json(R"({"mode":"scan","max_slot_retries":1,"max_scroll_pages":1})");
    const auto res = petit::run_glen_sell_dishes(ctx, cfg, &catalog);
    EXPECT_FALSE(res.ok);
    EXPECT_EQ(res.stop_reason, std::string("unreadable_dish_slot"));
    EXPECT_FALSE(res.scan_metric_emitted);
    EXPECT_FALSE(res.sold_clicked);
    EXPECT_FALSE(selected);
}

PETIT_TEST(glen_sell_dishes_preselect_protects_buff_miracle_verifies_order_and_never_sells) {
    SimClock clock;
    petit::CoordMapper mapper(1280, 720);
    const auto slots = petit::GlenSellVision::compute_grid_slot_rects(mapper);
    const auto catalog = make_test_dish_catalog();

    // 槽0: 菌菇汤 3份@120 (目标勾选2份)
    // 槽1: 炒鲜蔬(增益菜) 2份@300 (即使在计划里也必须被硬保护拒选)
    // 槽2: 海鲜烩饭 2份, 实际逐份单价 [200, 250] 但计划要求顺序 [250, 200] -> 顺序不符必须取消勾选
    int active_slot = -1;
    bool selected[3] = {false, false, false};
    int slider_val[3] = {1, 1, 1};

    const auto plus_pt = petit::GlenSellVision::slider_plus_point(mapper);
    const auto minus_pt = petit::GlenSellVision::slider_minus_point(mapper);

    RecordingTouch touch;
    touch.on_click = [&](int x, int y) {
        EXPECT_FALSE(petit::GlenSellVision::is_point_in_forbidden_sell_zone({x, y}, mapper));
        if (std::abs(x - plus_pt.x) <= 8 && std::abs(y - plus_pt.y) <= 8 && active_slot >= 0) {
            ++slider_val[active_slot];
            return;
        }
        if (std::abs(x - minus_pt.x) <= 8 && std::abs(y - minus_pt.y) <= 8 && active_slot >= 0) {
            if (slider_val[active_slot] > 1) --slider_val[active_slot];
            return;
        }
        for (int i = 0; i < 3; ++i) {
            const auto& tb = slots[static_cast<std::size_t>(i)];
            if (x >= tb.x && x < tb.right() && y >= tb.y && y < tb.bottom()) {
                if (x >= tb.x + tb.w * 68 / 100 && y <= tb.y + tb.h * 32 / 100) {
                    selected[i] = false;
                    if (active_slot == i) active_slot = -1;
                } else {
                    selected[i] = true;
                    active_slot = i;
                }
                break;
            }
        }
    };

    StampedFnFrameSource frames([&]() {
        petit::StampedFrame sf{};
        sf.image = petit::Image(1280, 720, petit::PixelFormat::BGR24);
        for (int i = 0; i < 3; ++i) {
            paint_occupied_tile(sf.image, slots[static_cast<std::size_t>(i)]);
            if (selected[i]) paint_selected_badges(sf.image, slots[static_cast<std::size_t>(i)]);
        }
        return sf;
    });

    const auto name_roi = petit::GlenSellVision::bubble_name_roi(mapper);
    const auto price_roi = petit::GlenDishVision::bubble_price_roi(mapper);
    const auto qty_roi = petit::GlenSellVision::slider_qty_roi(mapper);
    const auto list_roi = petit::GlenDishVision::per_portion_list_roi(mapper);

    FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (active_slot < 0) return {};
        if (roi.x == list_roi.x && roi.y == list_roi.y && roi.w == list_roi.w) {
            if (active_slot == 2) {
                return {
                    petit::OcrHit{"200", petit::Rect{300, 160, 60, 24}, 0.99},
                    petit::OcrHit{"250", petit::Rect{300, 200, 60, 24}, 0.99},
                };
            }
            return {};
        }
        if (rect_overlaps(roi, name_roi) && roi.y < 210 && roi.h >= 100) {
            if (active_slot == 0) return {petit::OcrHit{"菌菇汤", name_roi, 0.99}};
            if (active_slot == 1) return {petit::OcrHit{"炒鲜蔬", name_roi, 0.99}};
            if (active_slot == 2) return {petit::OcrHit{"海鲜烩饭", name_roi, 0.99}};
        }
        if (rect_overlaps(roi, price_roi) && roi.y >= 230 && roi.y < 340) {
            if (active_slot == 0) return {petit::OcrHit{"120", price_roi, 0.99}};
            if (active_slot == 1) return {petit::OcrHit{"300", price_roi, 0.99}};
            if (active_slot == 2) return {petit::OcrHit{"200", price_roi, 0.99}};
        }
        if (rect_overlaps(roi, qty_roi)) {
            const int total = (active_slot == 0) ? 3 : 2;
            return {petit::OcrHit{
                std::to_string(slider_val[active_slot]) + "/" + std::to_string(total), qty_roi, 0.99}};
        }
        return {};
    });

    petit::TouchGuard guard(touch, petit::BackendCapability{});
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    const char* cfg_json = R"({
        "mode": "preselect",
        "protect_buff": true,
        "protect_miracle": true,
        "max_scroll_pages": 1,
        "items": [
            {"name": "菌菇汤", "unit_price": 120, "sell_count": 2, "slot_index": 0},
            {"name": "炒鲜蔬", "unit_price": 300, "sell_count": 2, "slot_index": 1},
            {"name": "海鲜烩饭", "unit_price": 200, "sell_count": 2, "slot_index": 2, "expected_unit_prices": [250, 200]}
        ]
    })";
    const auto cfg = petit::GlenSellDishesConfig::from_json(cfg_json);
    EXPECT_TRUE(cfg.valid);

    const auto res = petit::run_glen_sell_dishes(ctx, cfg, &catalog);
    EXPECT_TRUE(res.ok);
    EXPECT_FALSE(res.sold_clicked);
    EXPECT_EQ(res.selected_slots, 1);
    EXPECT_EQ(res.selected_portions, 2);
    EXPECT_EQ(res.estimated_coins, 240);
    EXPECT_EQ(res.skipped_protected, 1);
    EXPECT_EQ(res.skipped_mismatch, 1);
    EXPECT_TRUE(selected[0]);
    EXPECT_EQ(slider_val[0], 2);
    EXPECT_FALSE(selected[1]); // 增益菜已反选保护
    EXPECT_FALSE(selected[2]); // 顺序不符已反选跳过
}

PETIT_TEST(glen_sell_dishes_verify_portion_price_order_and_split_by_unit_price) {
    EXPECT_TRUE(petit::GlenDishVision::verify_portion_price_order({100, 150, 150}, {100, 150, 150}));
    // 合计相同但顺序不同必须返回 false
    EXPECT_FALSE(petit::GlenDishVision::verify_portion_price_order({150, 100, 150}, {100, 150, 150}));
    EXPECT_FALSE(petit::GlenDishVision::verify_portion_price_order({100, 150}, {100, 150, 150}));

    // 同格多档售价拆分为独立 (unit_price, count) 条目，并保留完整原格逐份顺序 slot_unit_prices 与 mixed_price
    const std::vector<int> raw_mixed = {120, 150, 120, 150, 150};
    const auto split = petit::GlenDishVision::split_slot_by_unit_price(
        "菌菇汤", 30, false, false, 4, raw_mixed);
    EXPECT_EQ(split.size(), 2u);
    EXPECT_EQ(split[0].unit_price, 120);
    EXPECT_EQ(split[0].count, 2);
    EXPECT_EQ(split[0].slot_index, 4);
    EXPECT_TRUE(split[0].mixed_price);
    EXPECT_TRUE(split[0].slot_unit_prices == raw_mixed);
    EXPECT_EQ(split[1].unit_price, 150);
    EXPECT_EQ(split[1].count, 3);
    EXPECT_TRUE(split[1].mixed_price);
    EXPECT_TRUE(split[1].slot_unit_prices == raw_mixed);

    // 校验扫价上报 JSON 携带 mixed_price 与完整 slot_unit_prices
    petit::GlenSellDishesResult scan_res{};
    scan_res.scan_id = "scan_mixed_1";
    scan_res.scanned_dishes = split;
    const auto scan_json = petit::build_glen_dish_scan_metric_json(scan_res);
    const auto* dishes_arr = scan_json.find("dishes");
    EXPECT_TRUE(dishes_arr != nullptr && dishes_arr->is_array() && dishes_arr->as_array().size() == 2u);
    const auto& d0 = dishes_arr->as_array()[0];
    EXPECT_TRUE(d0.find("mixed_price") != nullptr && d0.find("mixed_price")->as_bool(false));
    const auto* sup = d0.find("slot_unit_prices");
    EXPECT_TRUE(sup != nullptr && sup->is_array() && sup->as_array().size() == 5u);
    EXPECT_EQ(sup->as_array()[0].as_int(0), 120);
    EXPECT_EQ(sup->as_array()[1].as_int(0), 150);
}

PETIT_TEST(glen_sell_dishes_malformed_plan_json_rejected_and_int64_coins_safe) {
    // 非对象/非数组标量 plan_json 必须显式标为非法，绝不静默通过
    for (const char* bad_plan : {R"({"mode":"preselect","plan_json":"123"})",
                                 R"({"mode":"preselect","plan_json":"true"})",
                                 R"({"mode":"preselect","plan_json":"null"})",
                                 R"({"mode":"preselect","plan_json":"\"text\""})",
                                 R"({"mode":"preselect","plan_json":123})",
                                 R"({"mode":"preselect","plan_json":"{\"items\":123}"})"}) {
        const auto cfg = petit::GlenSellDishesConfig::from_json(bad_plan);
        EXPECT_FALSE(cfg.valid);
        EXPECT_EQ(cfg.invalid_reason, std::string("invalid_plan_json"));
    }

    // expected_unit_prices 含 <=0、非整数或字符串时必须整条拒收
    for (const char* bad_exp : {
             R"({"mode":"preselect","items":[{"name":"菌菇汤","unit_price":120,"sell_count":1,"expected_unit_prices":[120,0]}]})",
             R"({"mode":"preselect","items":[{"name":"菌菇汤","unit_price":120,"sell_count":1,"expected_unit_prices":[-5]}]})",
             R"({"mode":"preselect","items":[{"name":"菌菇汤","unit_price":120,"sell_count":1,"expected_unit_prices":[120.5]}]})",
             R"({"mode":"preselect","items":[{"name":"菌菇汤","unit_price":120,"sell_count":1,"expected_unit_prices":["120"]}]})",
             R"({"mode":"preselect","items":[{"name":"菌菇汤","unit_price":120,"sell_count":1,"expected_unit_prices":120}]})"}) {
        const auto cfg = petit::GlenSellDishesConfig::from_json(bad_exp);
        EXPECT_FALSE(cfg.valid);
        EXPECT_EQ(cfg.invalid_reason, std::string("invalid_expected_unit_prices"));
    }

    // sell_count 超上限 (>9999)、负数或非整数拒收
    for (const char* bad_sell : {
             R"({"mode":"preselect","items":[{"name":"菌菇汤","unit_price":120,"sell_count":10000}]})",
             R"({"mode":"preselect","items":[{"name":"菌菇汤","unit_price":120,"sell_count":-1}]})",
             R"({"mode":"preselect","items":[{"name":"菌菇汤","unit_price":120,"sell_count":2.5}]})"}) {
        const auto cfg = petit::GlenSellDishesConfig::from_json(bad_sell);
        EXPECT_FALSE(cfg.valid);
        EXPECT_EQ(cfg.invalid_reason, std::string("invalid_sell_count"));
    }

    // estimated_coins 使用 int64_t 承载超 32 位上限且序列化无溢出
    petit::GlenSellDishesResult big_res{};
    big_res.scan_id = "big_coins";
    big_res.estimated_coins = static_cast<std::int64_t>(5000) * static_cast<std::int64_t>(500000);
    EXPECT_EQ(big_res.estimated_coins, 2500000000LL);
    const auto metric = petit::build_glen_dish_preselect_metric_json(big_res);
    EXPECT_EQ(metric.find("estimated_coins")->as_int64(0), 2500000000LL);
    EXPECT_EQ(metric.find("skipped_mixed_price_manual")->as_int(-1), 0);
}

PETIT_TEST(glen_sell_dishes_preselect_multi_slot_same_price_and_mixed_price_safety) {
    SimClock clock;
    petit::CoordMapper mapper(1280, 720);
    const auto slots = petit::GlenSellVision::compute_grid_slot_rects(mapper);
    const auto catalog = make_test_dish_catalog();

    // 5 格场景：
    // 槽0: 菌菇汤 2份纯格 [120, 120] -> 目标勾选 2 份
    // 槽1: 菌菇汤 3份纯格 [120, 120, 120] -> 跨格同价，目标勾选 2 份
    // 槽2: 菌菇汤 3份混价格 [120, 150, 60] -> 显式 mixed_price 安全前缀 2 份（120+150=270），不碰 60
    // 槽3: 海鲜烩饭 3份混价格 [120, 150, 120] -> 全部混价安全档（2x120 + 1x150 = 390），全选 3 份
    // 槽4: 海鲜烩饭 3份混价格 [60, 150, 150] -> 仅计划卖 150，前档 60 为保留档 -> 必须安全跳过并记 skipped_mixed_price_manual
    int active_slot = -1;
    bool selected[5] = {false, false, false, false, false};
    int slider_val[5] = {1, 1, 1, 1, 1};
    const int totals[5] = {2, 3, 3, 3, 3};

    const auto plus_pt = petit::GlenSellVision::slider_plus_point(mapper);
    const auto minus_pt = petit::GlenSellVision::slider_minus_point(mapper);

    RecordingTouch touch;
    touch.on_click = [&](int x, int y) {
        EXPECT_FALSE(petit::GlenSellVision::is_point_in_forbidden_sell_zone({x, y}, mapper));
        if (std::abs(x - plus_pt.x) <= 8 && std::abs(y - plus_pt.y) <= 8 && active_slot >= 0) {
            ++slider_val[active_slot];
            return;
        }
        if (std::abs(x - minus_pt.x) <= 8 && std::abs(y - minus_pt.y) <= 8 && active_slot >= 0) {
            if (slider_val[active_slot] > 1) --slider_val[active_slot];
            return;
        }
        for (int i = 0; i < 5; ++i) {
            const auto& tb = slots[static_cast<std::size_t>(i)];
            if (x >= tb.x && x < tb.right() && y >= tb.y && y < tb.bottom()) {
                if (x >= tb.x + tb.w * 68 / 100 && y <= tb.y + tb.h * 32 / 100) {
                    selected[i] = false;
                    if (active_slot == i) active_slot = -1;
                } else {
                    selected[i] = true;
                    active_slot = i;
                }
                break;
            }
        }
    };

    StampedFnFrameSource frames([&]() {
        petit::StampedFrame sf{};
        sf.image = petit::Image(1280, 720, petit::PixelFormat::BGR24);
        for (int i = 0; i < 5; ++i) {
            paint_occupied_tile(sf.image, slots[static_cast<std::size_t>(i)]);
            if (selected[i]) paint_selected_badges(sf.image, slots[static_cast<std::size_t>(i)]);
        }
        return sf;
    });

    const auto name_roi = petit::GlenSellVision::bubble_name_roi(mapper);
    const auto price_roi = petit::GlenDishVision::bubble_price_roi(mapper);
    const auto qty_roi = petit::GlenSellVision::slider_qty_roi(mapper);
    const auto list_roi = petit::GlenDishVision::per_portion_list_roi(mapper);

    FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (active_slot < 0) return {};
        if (roi.x == list_roi.x && roi.y == list_roi.y && roi.w == list_roi.w) {
            if (active_slot == 0) {
                return {
                    petit::OcrHit{"120", petit::Rect{300, 160, 60, 24}, 0.99},
                    petit::OcrHit{"120", petit::Rect{300, 200, 60, 24}, 0.99},
                };
            }
            if (active_slot == 1) {
                return {
                    petit::OcrHit{"120", petit::Rect{300, 160, 60, 24}, 0.99},
                    petit::OcrHit{"120", petit::Rect{300, 200, 60, 24}, 0.99},
                    petit::OcrHit{"120", petit::Rect{300, 240, 60, 24}, 0.99},
                };
            }
            if (active_slot == 2) {
                return {
                    petit::OcrHit{"120", petit::Rect{300, 160, 60, 24}, 0.99},
                    petit::OcrHit{"150", petit::Rect{300, 200, 60, 24}, 0.99},
                    petit::OcrHit{"60", petit::Rect{300, 240, 60, 24}, 0.99},
                };
            }
            if (active_slot == 3) {
                return {
                    petit::OcrHit{"120", petit::Rect{300, 160, 60, 24}, 0.99},
                    petit::OcrHit{"150", petit::Rect{300, 200, 60, 24}, 0.99},
                    petit::OcrHit{"120", petit::Rect{300, 240, 60, 24}, 0.99},
                };
            }
            if (active_slot == 4) {
                return {
                    petit::OcrHit{"60", petit::Rect{300, 160, 60, 24}, 0.99},
                    petit::OcrHit{"150", petit::Rect{300, 200, 60, 24}, 0.99},
                    petit::OcrHit{"150", petit::Rect{300, 240, 60, 24}, 0.99},
                };
            }
            return {};
        }
        if (rect_overlaps(roi, name_roi) && roi.y < 210 && roi.h >= 100) {
            if (active_slot <= 2) return {petit::OcrHit{"菌菇汤", name_roi, 0.99}};
            return {petit::OcrHit{"海鲜烩饭", name_roi, 0.99}};
        }
        if (rect_overlaps(roi, price_roi) && roi.y >= 230 && roi.y < 340) {
            if (active_slot == 4) return {petit::OcrHit{"60", price_roi, 0.99}};
            return {petit::OcrHit{"120", price_roi, 0.99}};
        }
        if (rect_overlaps(roi, qty_roi)) {
            return {petit::OcrHit{
                std::to_string(slider_val[active_slot]) + "/" + std::to_string(totals[active_slot]), qty_roi, 0.99}};
        }
        return {};
    });

    petit::TouchGuard guard(touch, petit::BackendCapability{});
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    const char* cfg_json = R"({
        "mode": "preselect",
        "protect_buff": true,
        "protect_miracle": true,
        "max_scroll_pages": 1,
        "items": [
            {"name": "菌菇汤", "unit_price": 120, "sell_count": 2, "slot_index": 0, "expected_unit_prices": [120, 120]},
            {"name": "菌菇汤", "unit_price": 120, "sell_count": 2, "slot_index": 1, "expected_unit_prices": [120, 120, 120]},
            {"name": "菌菇汤", "unit_price": 120, "sell_count": 2, "slot_index": 2, "mixed_price": true, "expected_unit_prices": [120, 150, 60]},
            {"name": "海鲜烩饭", "unit_price": 120, "sell_count": 2, "slot_index": 3, "expected_unit_prices": [120, 150, 120]},
            {"name": "海鲜烩饭", "unit_price": 150, "sell_count": 1, "slot_index": 3, "expected_unit_prices": [120, 150, 120]},
            {"name": "海鲜烩饭", "unit_price": 150, "sell_count": 2, "slot_index": 4, "expected_unit_prices": [60, 150, 150]}
        ]
    })";
    const auto cfg = petit::GlenSellDishesConfig::from_json(cfg_json);
    EXPECT_TRUE(cfg.valid);

    const auto res = petit::run_glen_sell_dishes(ctx, cfg, &catalog);
    EXPECT_TRUE(res.ok);
    EXPECT_FALSE(res.sold_clicked);
    EXPECT_EQ(res.selected_slots, 4);
    EXPECT_EQ(res.selected_portions, 9); // 2 + 2 + 2 + 3
    EXPECT_EQ(res.estimated_coins, 1140LL); // 240 + 240 + (120+150) + (120+150+120)
    EXPECT_EQ(res.skipped_mismatch, 0);
    EXPECT_EQ(res.skipped_mixed_price_manual, 1);

    EXPECT_TRUE(selected[0]);
    EXPECT_EQ(slider_val[0], 2);
    EXPECT_TRUE(selected[1]);
    EXPECT_EQ(slider_val[1], 2);
    EXPECT_TRUE(selected[2]);
    EXPECT_EQ(slider_val[2], 2);
    EXPECT_TRUE(selected[3]);
    EXPECT_EQ(slider_val[3], 3);
    EXPECT_FALSE(selected[4]); // 首份为保留价 60，绝不误选
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
        }
    }
    std::cout << "[test_glen_sell_dishes] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
