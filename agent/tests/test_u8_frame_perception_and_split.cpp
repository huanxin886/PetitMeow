#include "test_framework.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/common/runtime/op_span.hpp"
#include "petit/common/runtime/op_tracer.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/coastal_models.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/water_vision.hpp"

namespace petit::u8_test {
std::size_t standalone_op_category_count() noexcept;
std::string_view standalone_op_category_name(std::uint8_t raw_index) noexcept;
bool standalone_run_op_span_probe(bool mark_err) noexcept;
} // namespace petit::u8_test

namespace {

namespace fs = std::filesystem;

std::optional<fs::path> find_repo_resource_dir() {
    fs::path cur = fs::current_path();
    for (int depth = 0; depth < 8; ++depth) {
        const fs::path cand_nested = cur / "resource" / "resource";
        std::error_code ec;
        if (fs::is_directory(cand_nested / "model/coastal", ec) && !ec) {
            return cand_nested;
        }
        const fs::path cand = cur / "resource";
        ec.clear();
        if (fs::is_directory(cand / "model/coastal", ec) && !ec) {
            return cand;
        }
        if (!cur.has_parent_path() || cur.parent_path() == cur) break;
        cur = cur.parent_path();
    }
    return std::nullopt;
}

petit::Image make_solid_bgr_with_gradient(int w, int h, std::uint8_t base_b, std::uint8_t base_g, std::uint8_t base_r) {
    petit::Image img(w, h, petit::PixelFormat::BGR24);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < w; ++x) {
            row[x * 3 + 0] = static_cast<std::uint8_t>((base_b + (x % 17)) & 0xFF);
            row[x * 3 + 1] = static_cast<std::uint8_t>((base_g + (y % 13)) & 0xFF);
            row[x * 3 + 2] = static_cast<std::uint8_t>((base_r + ((x + y) % 11)) & 0xFF);
        }
    }
    return img;
}

bool images_equal(const petit::Image& a, const petit::Image& b) {
    if (a.width() != b.width() || a.height() != b.height() || a.channels() != b.channels()) {
        return false;
    }
    for (int y = 0; y < a.height(); ++y) {
        const std::size_t row_bytes = static_cast<std::size_t>(a.width()) * static_cast<std::size_t>(a.channels());
        if (std::memcmp(a.row(y), b.row(y), row_bytes) != 0) {
            return false;
        }
    }
    return true;
}

std::int64_t fake_clock_ns(void* ctx) noexcept {
    auto* counter = static_cast<std::int64_t*>(ctx);
    *counter += 1'000'000; // 每次查询递增 1ms
    return *counter;
}

} // namespace

PETIT_TEST(U8ScopedFramePerceptionHitsForCoastalBeachAndInlandChopTile) {
    using namespace petit;
    using namespace petit::perception;
    using namespace petit::perception::onnx;

    const auto res_dir = find_repo_resource_dir();
    EXPECT_TRUE(res_dir.has_value());
    if (!res_dir.has_value()) {
        return;
    }
    if (!OrtRuntime::instance().available()) {
        std::cout << "[SKIP] U8ScopedFramePerceptionHitsForCoastalBeachAndInlandChopTile: ORT runtime unavailable\n";
        return;
    }

    ResourceResolver resolver(*res_dir, fs::path{});
    ModelRegistryConfig cfg{};
    cfg.inference = InferenceConfig::from_cores(/*real_cores=*/4, /*configured=*/2);
    cfg.inference_ep = InferenceEp::Auto;
    for (auto& p : cfg.precision_prefs) p = "fp32";

    ModelRegistry reg;
    reg.configure(resolver, cfg);

    auto* coastal = reg.get_coastal_seg(1.0);
    auto* beach = reg.get_beach_seg(1.0);
    auto* inland = reg.get_inland_seg(1.0);
    auto* chop = reg.get_chop_tile_seg(1.0);
    EXPECT_TRUE(coastal != nullptr && coastal->ready());
    EXPECT_TRUE(beach != nullptr && beach->ready());
    EXPECT_TRUE(inland != nullptr && inland->ready());
    EXPECT_TRUE(chop != nullptr && chop->ready());
    if (!coastal || !beach || !inland || !chop) {
        return;
    }

    const Image frame_coast = make_solid_bgr_with_gradient(1280, 720, 190, 120, 40);
    const CoordMapper mapper(1280, 720);

    // 1. 无缓存基线对比，确保挂接 ScopedFramePerception 后推理输出与无缓存路径逐像素一致。
    const auto baseline_coastal = coastal->segment_result(frame_coast.view(), 320, 180);
    const auto baseline_beach = beach->segment_result(frame_coast.view(), 320, 192);
    EXPECT_TRUE(baseline_coastal.ok());
    EXPECT_TRUE(baseline_beach.ok());

    // 2. 同帧 coastal_seg + beach_seg（经高层 segment_coastal_scene(..., force_beach_seg=true)）必须命中单帧降采样缓存。
    FramePerception fp;
    fp.reset_for_frame(frame_coast.view(), 1u);
    {
        ScopedFramePerception scope(fp);
        const CoastalSceneSegment scene =
            segment_coastal_scene(frame_coast.view(), coastal, &mapper, /*allow_onnx=*/true,
                                  beach, /*force_beach_seg=*/true);
        EXPECT_TRUE(scene.used_coastal_seg_onnx);
        EXPECT_TRUE(scene.used_beach_seg_onnx);
        EXPECT_TRUE(fp.stats().resize_cache_misses >= 1u);
        EXPECT_TRUE(fp.stats().resize_cache_hits >= 1u);

        const auto cached_coastal = coastal->segment_result(frame_coast.view(), 320, 180);
        const auto cached_beach = beach->segment_result(frame_coast.view(), 320, 192);
        EXPECT_TRUE(cached_coastal.ok());
        EXPECT_TRUE(cached_beach.ok());
        EXPECT_TRUE(images_equal(cached_coastal.value.ocean_mask, baseline_coastal.value.ocean_mask));
        EXPECT_TRUE(images_equal(cached_beach.value.class_mask, baseline_beach.value.class_mask));
    }

    // 3. 同帧 inland_seg + chop_tile_seg 共享 480x288 降采样缓存，resize_cache_hits >= 1 且输出零漂移。
    const Image frame_wood = make_solid_bgr_with_gradient(1280, 720, 60, 160, 90);
    const auto baseline_inland = inland->segment_result(frame_wood.view(), 1280, 720);
    const auto baseline_chop = chop->segment_result(frame_wood.view(), 1280, 720);
    EXPECT_TRUE(baseline_inland.ok());
    EXPECT_TRUE(baseline_chop.ok());

    fp.reset_for_frame(frame_wood.view(), 2u);
    fp.reset_stats();
    {
        ScopedFramePerception scope(fp);
        const auto r_chop = chop->segment_result(frame_wood.view(), 1280, 720);
        const auto r_inland = inland->segment_result(frame_wood.view(), 1280, 720);
        EXPECT_TRUE(r_chop.ok());
        EXPECT_TRUE(r_inland.ok());
        EXPECT_EQ(fp.stats().resize_cache_misses, std::uint64_t{1});
        EXPECT_TRUE(fp.stats().resize_cache_hits >= std::uint64_t{1});
        EXPECT_TRUE(images_equal(r_inland.value.white_line_mask, baseline_inland.value.white_line_mask));
        EXPECT_TRUE(images_equal(r_chop.value.tile_mask, baseline_chop.value.tile_mask));
    }
}

PETIT_TEST(U8FramePerceptionCrossFrameIsolationAndThreadSafety) {
    using namespace petit;
    using namespace petit::perception;
    using namespace petit::perception::onnx;

    Image frame_a(640, 360, PixelFormat::BGR24);
    for (int y = 0; y < frame_a.height(); ++y) {
        std::uint8_t* row = frame_a.row(y);
        for (int x = 0; x < frame_a.width(); ++x) {
            row[x * 3 + 0] = 220; // B
            row[x * 3 + 1] = 30;  // G
            row[x * 3 + 2] = 10;  // R
        }
    }
    Image frame_b(640, 360, PixelFormat::BGR24);
    for (int y = 0; y < frame_b.height(); ++y) {
        std::uint8_t* row = frame_b.row(y);
        for (int x = 0; x < frame_b.width(); ++x) {
            row[x * 3 + 0] = 15;  // B
            row[x * 3 + 1] = 40;  // G
            row[x * 3 + 2] = 235; // R
        }
    }

    FramePerception fp;
    // Frame 1: 绑定图 A 并写入 320x192 缓存。
    EXPECT_TRUE(fp.reset_for_frame(frame_a.view(), 1u));
    {
        ScopedFramePerception outer_scope(fp);
        auto v1 = ScopedFramePerception::try_get_resized_area(frame_a.view(), 320, 192);
        EXPECT_TRUE(v1.has_value());
        EXPECT_EQ(static_cast<int>(v1->row(10)[30]), 220);
        EXPECT_EQ(static_cast<int>(v1->row(10)[32]), 10);

        // 未绑定图 B 时以图 B 视图查询必须直接 miss（返回 nullopt），绝不返回图 A 缓存！
        auto wrong_img = ScopedFramePerception::try_get_resized_area(frame_b.view(), 320, 192);
        EXPECT_FALSE(wrong_img.has_value());

        // 同帧再次查询图 A 命中缓存。
        auto v1_hit = ScopedFramePerception::try_get_resized_area(frame_a.view(), 320, 192);
        EXPECT_TRUE(v1_hit.has_value());
        EXPECT_EQ(fp.stats().resize_cache_hits, std::uint64_t{1});

        // 模拟嵌套作用域（如定钓复检帧 cap2）：内层覆盖为图 B，退出后精确恢复外层图 A。
        FramePerception inner_fp;
        inner_fp.reset_for_frame(frame_b.view(), 2u);
        {
            ScopedFramePerception inner_scope(inner_fp);
            EXPECT_EQ(ScopedFramePerception::current(), &inner_fp);
            auto vb = ScopedFramePerception::try_get_resized_area(frame_b.view(), 320, 192);
            EXPECT_TRUE(vb.has_value());
            EXPECT_EQ(static_cast<int>(vb->row(10)[30]), 15);
            EXPECT_EQ(static_cast<int>(vb->row(10)[32]), 235);
            EXPECT_FALSE(ScopedFramePerception::try_get_resized_area(frame_a.view(), 320, 192).has_value());
        }
        EXPECT_EQ(ScopedFramePerception::current(), &fp);

        // 模拟并发 worker 线程（run_parallel）：worker 线程看不到主线程 TLS，零数据竞争。
        std::atomic<bool> worker_saw_null{false};
        std::thread worker([&]() {
            worker_saw_null.store(ScopedFramePerception::current() == nullptr &&
                                  !ScopedFramePerception::try_get_resized_area(frame_a.view(), 320, 192).has_value());
        });
        worker.join();
        EXPECT_TRUE(worker_saw_null.load());
    }
    EXPECT_EQ(ScopedFramePerception::current(), nullptr);

    // Frame 2: 换帧到图 B（不同缓冲），缓存失效并复用底层字节缓冲，绝不串帧。
    EXPECT_TRUE(fp.reset_for_frame(frame_b.view(), 2u));
    {
        ScopedFramePerception scope(fp);
        auto v2 = ScopedFramePerception::try_get_resized_area(frame_b.view(), 320, 192);
        EXPECT_TRUE(v2.has_value());
        EXPECT_EQ(static_cast<int>(v2->row(10)[30]), 15);
        EXPECT_EQ(static_cast<int>(v2->row(10)[32]), 235);
        EXPECT_EQ(fp.stats().resize_cache_misses, std::uint64_t{2});
        EXPECT_TRUE(fp.stats().resize_buffer_reuses >= std::uint64_t{1});
    }

    // Frame 3: 同缓冲原地覆写像素并递增 frame_id，验证同地址复用场景下严格失效零串帧。
    for (int y = 0; y < frame_b.height(); ++y) {
        std::uint8_t* row = frame_b.row(y);
        for (int x = 0; x < frame_b.width(); ++x) {
            row[x * 3 + 0] = 50;
            row[x * 3 + 1] = 210;
            row[x * 3 + 2] = 60;
        }
    }
    EXPECT_TRUE(fp.reset_for_frame(frame_b.view(), 3u));
    {
        ScopedFramePerception scope(fp);
        auto v3 = ScopedFramePerception::try_get_resized_area(frame_b.view(), 320, 192);
        EXPECT_TRUE(v3.has_value());
        EXPECT_EQ(static_cast<int>(v3->row(10)[30]), 50);
        EXPECT_EQ(static_cast<int>(v3->row(10)[31]), 210);
        EXPECT_EQ(static_cast<int>(v3->row(10)[32]), 60);
        EXPECT_EQ(fp.stats().resize_cache_misses, std::uint64_t{3});
    }
}

PETIT_TEST(U8OpSpanStandaloneMatchesOpTracerAndRecordsMetrics) {
    using namespace petit::common;

    // 1. 核对独立编译单元（仅含 op_span.hpp）与 op_tracer.hpp 的枚举总数及每一类字符串完全一致。
    EXPECT_EQ(petit::u8_test::standalone_op_category_count(), kOpCategoryCount);
    for (std::size_t i = 0; i < kOpCategoryCount; ++i) {
        const auto cat = static_cast<OpCategory>(i);
        EXPECT_EQ(petit::u8_test::standalone_op_category_name(static_cast<std::uint8_t>(i)),
                  op_category_name(cat));
    }

    // 2. 在活跃 OperationTracer 绑定下，独立编译单元内的 PETIT_OP_SPAN / ScopedOpSpan 精确入账。
    std::int64_t fake_ns = 1'000'000;
    OperationTracer tracer("PetitU8Test", "PetitU8Test", "test", {}, &fake_clock_ns, &fake_ns);
    ScopedOpTracerBinding bind(&tracer);

    EXPECT_TRUE(petit::u8_test::standalone_run_op_span_probe(/*mark_err=*/true));

    const TaskTimingSnapshot snap = tracer.snapshot_task_timing();
    bool found_action = false;
    bool found_infer = false;
    for (const auto& op : snap.ops) {
        if (op.category == OpCategory::Action && op.tag == "u8_standalone_action") {
            found_action = true;
            EXPECT_EQ(op.count, std::uint64_t{1});
            EXPECT_EQ(op.errors, std::uint64_t{0});
        }
        if (op.category == OpCategory::Inference && op.tag == "u8_standalone_infer") {
            found_infer = true;
            EXPECT_EQ(op.count, std::uint64_t{1});
            EXPECT_EQ(op.errors, std::uint64_t{1});
            EXPECT_EQ(op.cold_calls, std::uint64_t{1});
            EXPECT_EQ(op.ep, std::string("cpu"));
        }
    }
    EXPECT_TRUE(found_action);
    EXPECT_TRUE(found_infer);
}

PETIT_TEST(U8SplitModulesPublicSymbolsSmoke) {
    using namespace petit;

    // 1. coastal_models.hpp 与 coastal_ai.hpp 拆分后所有模型符号及静态算法保持 100% 兼容。
    EXPECT_EQ(std::string(reticle_class_to_string(ReticleClass::Solid)), std::string("solid"));
    EXPECT_EQ(std::string(beach_class_to_string(kBeachClassClawedLobsterRaised)), std::string("clawed_lobster_raised"));
    EXPECT_EQ(normalize_inland_line_model("v6"), std::string("v7"));
    EXPECT_EQ(normalize_inland_line_model("unknown"), std::string(""));

    const std::array<float, 4> reticle_logits = {0.1f, 0.2f, 2.5f, 0.3f};
    const auto rcls = ReticleClassifierAI::decode_logits(reticle_logits.data(), reticle_logits.size());
    EXPECT_TRUE(rcls.has_value());
    EXPECT_EQ(rcls->label, ReticleClass::Solid);

    const Rect crop = BeachDetectorAI::compute_crop_rect(1280, 720, Point{10, 10}, 512);
    EXPECT_EQ(crop.x, 0);
    EXPECT_EQ(crop.y, 0);
    EXPECT_EQ(crop.w, 512);
    EXPECT_EQ(crop.h, 512);

    // 2. task_nav_actions 拆分后公开配置解析、包名探测与探测 JSON 接口零退化。
    EXPECT_EQ(nav::normalize_android_package_name("  com.miHoYo.Planet/.MainActivity  "),
              std::string("com.miHoYo.Planet"));
    const auto init_cfg = nav::IslandMapInitConfig::from_json(R"({"grid_cols":4,"terrain_source":"a_only"})");
    EXPECT_EQ(init_cfg.grid_cols, 4);
    EXPECT_EQ(init_cfg.terrain_source, std::string("a_only"));
    EXPECT_FALSE(init_cfg.use_game_cache_terrain);

    const auto upd_cfg = nav::IslandMapUpdateConfig::from_json(R"({"island_id":"test_isl","sweep_mode":"fixed_grid"})");
    EXPECT_EQ(upd_cfg.island_id, std::string("test_isl"));
    EXPECT_EQ(upd_cfg.sweep_mode, std::string("fixed_grid"));

    const std::string empty_probe = nav_probe_detect_json(ImageView{}, "all");
    EXPECT_TRUE(empty_probe.find("\"ok\":false") != std::string::npos);
}

PETIT_TEST(U8ScopedFramePerceptionMatchesAndDetachNoDangling) {
    using namespace petit;
    using namespace petit::perception;
    using namespace petit::perception::onnx;

    const Image frame_a = make_solid_bgr_with_gradient(640, 360, 40, 120, 200);
    const Image frame_b = make_solid_bgr_with_gradient(640, 360, 200, 90, 30);

    EXPECT_FALSE(ScopedFramePerception::matches_frame(frame_a.view()));
    EXPECT_FALSE(ScopedFramePerception::matches_frame(ImageView{}));

    FramePerception fp;
    fp.reset_for_frame(frame_a.view(), 1u);
    {
        ScopedFramePerception outer(fp, /*detach_on_exit=*/true);
        EXPECT_TRUE(ScopedFramePerception::matches_frame(frame_a.view()));
        EXPECT_FALSE(ScopedFramePerception::matches_frame(frame_b.view()));
        EXPECT_FALSE(ScopedFramePerception::matches_frame(ImageView{}));

        const auto first_resize = ScopedFramePerception::try_get_resized_area(frame_a.view(), 160, 90);
        EXPECT_TRUE(first_resize.has_value());
        EXPECT_EQ(fp.stats().resize_cache_misses, std::uint64_t{1});

        // 嵌套第二帧覆盖外层 TLS，离域自动恢复外层绑定。
        FramePerception inner_fp;
        inner_fp.reset_for_frame(frame_b.view(), 2u);
        {
            ScopedFramePerception inner(inner_fp, /*detach_on_exit=*/true);
            EXPECT_TRUE(ScopedFramePerception::matches_frame(frame_b.view()));
            EXPECT_FALSE(ScopedFramePerception::matches_frame(frame_a.view()));
        }
        EXPECT_FALSE(inner_fp.has_frame());
        EXPECT_TRUE(inner_fp.frame().empty());
        EXPECT_TRUE(ScopedFramePerception::matches_frame(frame_a.view()));
    }

    // 退出 detach_on_exit=true 作用域后，非拥有帧视图已清空（零悬空），但底层缩放缓冲保留供下帧零分配复用。
    EXPECT_FALSE(fp.has_frame());
    EXPECT_TRUE(fp.frame().empty());
    EXPECT_FALSE(ScopedFramePerception::matches_frame(frame_a.view()));

    fp.reset_for_frame(frame_b.view(), 2u);
    {
        ScopedFramePerception next_scope(fp, /*detach_on_exit=*/true);
        const auto next_resize = ScopedFramePerception::try_get_resized_area(frame_b.view(), 160, 90);
        EXPECT_TRUE(next_resize.has_value());
        EXPECT_TRUE(fp.stats().resize_buffer_reuses >= std::uint64_t{1});
    }
    EXPECT_FALSE(fp.has_frame());
}

PETIT_TEST(U8SingleWorkerExecutorPropagatesReadOnlyFrameContextSafely) {
    using namespace petit;
    using namespace petit::perception;
    using namespace petit::perception::onnx;

    SingleWorkerExecutor executor;
    const Image frame = make_solid_bgr_with_gradient(640, 360, 80, 140, 210);
    const std::thread::id main_tid = std::this_thread::get_id();

    // 1. 主线程绑定 ScopedFramePerception 时，常驻工作线程安全拿到只读帧上下文快照且不触碰可变 FramePerception。
    FramePerception fp;
    fp.reset_for_frame(frame.view(), 42u);
    {
        ScopedFramePerception scope(fp, /*detach_on_exit=*/true);
        std::thread::id worker_tid{};
        bool worker_has_ctx = false;
        bool worker_matches = false;
        FramePerception* worker_mut_fp = nullptr;
        std::uint64_t worker_frame_id = 0;
        int worker_w = 0;
        int worker_h = 0;
        const std::uint8_t* worker_data = nullptr;
        bool worker_resize_was_nullopt = false;
        bool main_resize_ok = false;

        executor.run_parallel(
            [&]() {
                worker_tid = std::this_thread::get_id();
                worker_has_ctx = ScopedFramePerception::has_frame_context();
                worker_matches = ScopedFramePerception::matches_frame(frame.view());
                worker_mut_fp = ScopedFramePerception::current();
                worker_frame_id = ScopedFramePerception::current_frame_id();
                const ImageView wv = ScopedFramePerception::current_frame_view();
                worker_w = wv.width();
                worker_h = wv.height();
                worker_data = wv.data();
                worker_resize_was_nullopt =
                    !ScopedFramePerception::try_get_resized_area(frame.view(), 320, 192).has_value();
            },
            [&]() {
                main_resize_ok = ScopedFramePerception::try_get_resized_area(frame.view(), 320, 192).has_value();
            });

        EXPECT_TRUE(worker_tid != main_tid);
        EXPECT_TRUE(worker_has_ctx);
        EXPECT_TRUE(worker_matches);
        EXPECT_TRUE(worker_mut_fp == nullptr);
        EXPECT_EQ(worker_frame_id, std::uint64_t{42});
        EXPECT_EQ(worker_w, 640);
        EXPECT_EQ(worker_h, 360);
        EXPECT_TRUE(worker_data == frame.view().data());
        EXPECT_TRUE(worker_resize_was_nullopt);
        EXPECT_TRUE(main_resize_ok);
    }

    // 2. 脱离作用域后的下一次并行派发不得残留旧帧上下文（杜绝悬空视图）。
    bool stale_has_ctx = true;
    bool stale_view_empty = false;
    executor.run_parallel(
        [&]() {
            stale_has_ctx = ScopedFramePerception::has_frame_context();
            stale_view_empty = ScopedFramePerception::current_frame_view().empty();
        },
        []() {});
    EXPECT_FALSE(stale_has_ctx);
    EXPECT_TRUE(stale_view_empty);

    // 3. worker_fn 抛异常时工作线程 TLS 仍须 RAII 清零，后续无绑定调用不得看到脏上下文。
    fp.reset_for_frame(frame.view(), 99u);
    {
        ScopedFramePerception scope(fp, /*detach_on_exit=*/true);
        bool caught = false;
        try {
            executor.run_parallel(
                [&]() {
                    EXPECT_TRUE(ScopedFramePerception::matches_frame(frame.view()));
                    throw std::runtime_error("worker_boom");
                },
                []() {});
        } catch (const std::runtime_error&) {
            caught = true;
        }
        EXPECT_TRUE(caught);
    }
    bool after_exc_has_ctx = true;
    executor.run_parallel(
        [&]() { after_exc_has_ctx = ScopedFramePerception::has_frame_context(); },
        []() {});
    EXPECT_FALSE(after_exc_has_ctx);

    executor.shutdown();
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
    std::cout << "[test_u8_frame_perception_and_split] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
