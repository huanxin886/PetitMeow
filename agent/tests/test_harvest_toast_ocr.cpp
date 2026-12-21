#include "petit/harvest_toast_ocr.hpp"

#include <cstdlib>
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

void expect_eq_str(const std::string& got, const std::string& want, const char* msg) {
    if (got != want) {
        std::cerr << "[FAIL] " << msg << " got='" << got << "' want='" << want << "'\n";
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

class FakeClock final : public petit::IClock {
public:
    double now = 10.0;
    double now_s() const override { return now; }
    void sleep_s(double s) override { now += s; }
};

class StubOcr final : public petit::IOcrProvider {
public:
    std::vector<petit::OcrHit> hits;
    int calls = 0;
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect&) override {
        ++calls;
        return hits;
    }
};

} // namespace

int main() {
    const auto path = find_catalog_path();
    expect_true(!path.empty(), "harvest_catalog.json should exist");
    if (path.empty()) return 1;

    petit::HarvestCatalog cat;
    expect_true(cat.load_from_file(path).ok(), "catalog load should succeed");

    // 1. 1280x720 基准 Toast ROI 像素级一致
    {
        petit::CoordMapper mapper(1280, 720);
        const auto roi = petit::HarvestToastOcr::toast_stack_roi(mapper);
        expect_true(roi.x == 64 && roi.y == 326 && roi.w == 450 && roi.h == 128,
                    "1280x720 toast_stack_roi should match (64,326,450,128)");
    }

    // 2. Toast OCR 解析命中 317 物种目录并识别焕彩/新图鉴标记
    {
        petit::HarvestToastOcr hook;
        hook.set_catalog(cat);
        std::vector<petit::OcrHit> hits = {
            petit::OcrHit{"获得了", petit::Rect{80, 400, 70, 24}, 0.92},
            petit::OcrHit{"盘鲍（焕彩） x1", petit::Rect{155, 402, 160, 24}, 0.95},
        };
        const auto obs = hook.parse_ocr_hits(hits, "shore", "toast");
        expect_true(obs.has_value() && obs->matched, "toast hits should match 盘鲍");
        if (obs.has_value()) {
            expect_eq_str(obs->canonical_name, "盘鲍", "canonical name");
            expect_eq_str(obs->kind, "shore", "kind");
            expect_true(obs->is_radiant, "radiant flag should be true");
        }
    }

    // 3. 拾取标签直接命中时零额外 OCR 开销 + 去重窗口生效 + METRIC JSON 字段完整
    {
        petit::HarvestToastOcr hook;
        hook.set_catalog(cat);
        FakeClock clock;
        StubOcr ocr;
        petit::CoordMapper mapper(1280, 720);
        petit::Image frame(1280, 720, 3);
        std::vector<std::string> logs;

        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

        const auto first = hook.observe_pickup_result(ctx, frame.view(), "兰花螳螂", "insect", "sess_1");
        expect_true(first.has_value() && first->matched, "tag match should succeed");
        expect_true(ocr.calls == 0, "direct tag match should not invoke extra OCR");
        expect_true(logs.size() == 2, "should emit 2 metric lines (harvest_item + pickup_item)");

        // 3s 去重窗口内重复触发不重复上报
        clock.now += 1.0;
        const auto dup = hook.observe_pickup_result(ctx, frame.view(), "兰花螳螂", "insect", "sess_1");
        expect_true(!dup.has_value(), "duplicate within window should be suppressed");
        expect_true(logs.size() == 2, "duplicate should not emit metric");

        // 解析 JSON 校验字段
        if (!logs.empty()) {
            const std::string_view prefix = "@@PETIT:METRIC@@ ";
            expect_true(logs[0].rfind(prefix, 0) == 0, "metric prefix");
            auto parsed = petit::parse_json(logs[0].substr(prefix.size()));
            expect_true(parsed.ok() && parsed.value.is_object(), "valid metric JSON");
            if (parsed.ok()) {
                const auto* p_phase = parsed.value.find("phase");
                const auto* p_sp = parsed.value.find("species");
                const auto* p_kind = parsed.value.find("kind");
                const auto* p_sid = parsed.value.find("session_id");
                expect_eq_str(p_phase ? p_phase->as_string() : "", "harvest_item", "metric phase");
                expect_eq_str(p_sp ? p_sp->as_string() : "", "兰花螳螂", "metric species");
                expect_eq_str(p_kind ? p_kind->as_string() : "", "insect", "metric kind");
                expect_eq_str(p_sid ? p_sid->as_string() : "", "sess_1", "metric session_id");
            }
        }
    }

    // 4. 未识别物种保留 raw_text 上报，不丢弃
    {
        petit::HarvestToastOcr hook;
        hook.set_catalog(cat);
        FakeClock clock;
        StubOcr ocr;
        ocr.hits = {petit::OcrHit{"奇怪的荧光贝壳", petit::Rect{90, 405, 180, 24}, 0.88}};
        petit::CoordMapper mapper(1280, 720);
        petit::Image frame(1280, 720, 3);
        std::vector<std::string> logs;

        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

        const auto obs = hook.observe_pickup_result(ctx, frame.view(), "", "shore", "sess_2");
        expect_true(obs.has_value() && !obs->matched, "unknown should produce unmatched observation");
        expect_true(ocr.calls == 1, "fallback should call OCR once");
        if (obs.has_value()) {
            expect_eq_str(obs->raw_text, "奇怪的荧光贝壳", "unmatched raw_text preserved");
        }
    }

    // 5. 惰性截帧 + 时钟回拨防卡死
    {
        class CountingFrameSource final : public petit::IFrameSource {
        public:
            int captures = 0;
            petit::Result<petit::Image> capture() override {
                ++captures;
                return petit::Result<petit::Image>::success(petit::Image(1280, 720, 3));
            }
        };

        petit::HarvestToastOcr hook;
        hook.set_catalog(cat);
        FakeClock clock;
        StubOcr ocr;
        CountingFrameSource frames;
        petit::CoordMapper mapper(1280, 720);
        std::vector<std::string> logs;

        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.ocr = &ocr;
        ctx.frames = &frames;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

        // 标签直接命中时零截帧零 OCR
        const auto hit = hook.observe_pickup_result_lazy(ctx, "兰花螳螂", "insect", "sess_lazy");
        expect_true(hit.has_value() && hit->matched, "lazy tag hit should succeed");
        expect_true(frames.captures == 0, "lazy tag hit must not capture frame");
        expect_true(ocr.calls == 0, "lazy tag hit must not call OCR");

        // 时钟回拨后同一物种不应永久被去重锁死
        clock.now = 1.0;
        const auto after_rollback = hook.observe_pickup_result_lazy(ctx, "兰花螳螂", "insect", "sess_lazy");
        expect_true(after_rollback.has_value() && after_rollback->matched,
                    "clock rollback should reset dedup entry");

        // 标签未命中时按需触发 1 次截帧和 1 次 OCR
        ocr.hits = {petit::OcrHit{"盘鲍", petit::Rect{90, 405, 80, 24}, 0.91}};
        const auto miss = hook.observe_pickup_result_lazy(ctx, "未知拾取物", "shore", "sess_lazy");
        expect_true(miss.has_value() && miss->matched, "lazy tag miss should fall back to toast OCR");
        expect_true(frames.captures == 1, "lazy tag miss should capture exactly 1 frame");
        expect_true(ocr.calls == 1, "lazy tag miss should call OCR once");

        // 通用交互动词（如「拾取」「采集」）在 Toast OCR 为空时不得作为未识别物种上报
        ocr.hits.clear();
        const std::size_t logs_before = logs.size();
        const auto verb_only = hook.observe_pickup_result_lazy(ctx, "拾取", "shore", "sess_lazy");
        expect_true(!verb_only.has_value(), "generic interact verb must not emit unrecognized species");
        expect_true(logs.size() == logs_before, "generic interact verb must not emit metric");
    }

    // 6. 上游 #811：联机好友鱼获提示（OCR 副行 + 像素级紫色底色）过滤
    {
        expect_true(petit::HarvestToastOcr::is_trailing_qty_text("x1"), "x1 should be trailing qty");
        expect_true(petit::HarvestToastOcr::is_trailing_qty_text("×12"), "×12 should be trailing qty");
        expect_true(!petit::HarvestToastOcr::is_trailing_qty_text("盘鲍"), "species name is not trailing qty");

        petit::HarvestToastOcr hook;
        hook.set_catalog(cat);

        // 仅含好友副行的 Toast 槽位应被跳过（返回 nullopt）
        std::vector<petit::OcrHit> friend_only_hits = {
            petit::OcrHit{"盘鲍", petit::Rect{80, 390, 90, 22}, 0.95},
            petit::OcrHit{"好友小明钓获", petit::Rect{82, 416, 130, 18}, 0.90},
        };
        const auto friend_obs = hook.parse_ocr_hits(friend_only_hits, "shore", "toast", 1.0);
        expect_true(!friend_obs.has_value(), "friend subline toast should be filtered out");

        // 同框存在好友槽位（上方）与玩家自己槽位（下方）时，过滤好友并保留玩家物种
        std::vector<petit::OcrHit> mixed_hits = {
            petit::OcrHit{"盘鲍", petit::Rect{80, 340, 90, 22}, 0.95},
            petit::OcrHit{"队友钓获", petit::Rect{82, 366, 95, 18}, 0.90},
            petit::OcrHit{"兰花螳螂 x1", petit::Rect{80, 405, 140, 22}, 0.96},
        };
        const auto mixed_obs = hook.parse_ocr_hits(mixed_hits, "insect", "toast", 1.0);
        expect_true(mixed_obs.has_value() && mixed_obs->matched, "player toast should survive mixed hits");
        if (mixed_obs.has_value()) {
            expect_eq_str(mixed_obs->canonical_name, "兰花螳螂", "mixed hits should pick player species");
        }

        // 像素级判断：普通空白帧不是好友卡片；上移白字 + 下方暗灰副行应识别为好友提示卡
        petit::CoordMapper mapper(1280, 720);
        petit::Image normal_frame(1280, 720, 3);
        expect_true(!petit::HarvestToastOcr::is_friend_catch_toast(
                        normal_frame.view(), mapper, 402.0),
                    "blank frame must not trigger friend toast pixel check");

        petit::Image friend_frame(1280, 720, 3);
        auto fill_rect = [&](int x0, int y0, int x1, int y1, std::uint8_t v) {
            for (int y = y0; y < y1; ++y) {
                std::uint8_t* row = friend_frame.data() + y * friend_frame.stride();
                for (int x = x0; x < x1; ++x) {
                    row[x * 3 + 0] = v;
                    row[x * 3 + 1] = v;
                    row[x * 3 + 2] = v;
                }
            }
        };
        // 暗底药丸（v=70），上方偏移白字（y in [386,396), v=235），左下灰字副行（y in [409,416), v=165）
        fill_rect(68, 382, 220, 423, 70);
        fill_rect(76, 387, 130, 395, 235);
        fill_rect(76, 410, 120, 415, 165);
        expect_true(petit::HarvestToastOcr::is_friend_catch_toast(
                        friend_frame.view(), mapper, 402.0),
                    "shifted upper white + lower gray subline should trigger friend toast pixel check");
    }

    if (g_failures == 0) {
        std::cout << "[PASS] test_harvest_toast_ocr (all checks passed)\n";
        return 0;
    }
    std::cerr << "[FAIL] test_harvest_toast_ocr (" << g_failures << " failures)\n";
    return 1;
}
