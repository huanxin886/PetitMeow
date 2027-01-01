#include "petit/harvest_toast_ocr.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "petit/dialogue_detector.hpp"
#include "petit/json_lite.hpp"
#include "petit/perception/onnx/backpack_item_recognizer.hpp"
#include "petit/touch_guard.hpp"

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
    std::function<std::vector<petit::OcrHit>(const petit::ImageView&, const petit::Rect&)> fn;
    int calls = 0;
    std::vector<petit::OcrHit> recognize(const petit::ImageView& img, const petit::Rect& roi) override {
        ++calls;
        if (fn) return fn(img, roi);
        return hits;
    }
};

class StubTouch final : public petit::ITouchBackend {
public:
    int clicks = 0;
    petit::Point last_click{};
    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int x, int y, int, int) override {
        ++clicks;
        last_click = {x, y};
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

void append_le32(std::vector<std::uint8_t>& buf, std::uint32_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 16u) & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 24u) & 0xFFu));
}

void append_le16(std::vector<std::uint8_t>& buf, std::uint16_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
}

std::array<float, 128> make_unit_basis(int axis, float w2 = 0.0f, int axis2 = -1) {
    std::array<float, 128> v{};
    v[static_cast<std::size_t>(axis)] = 1.0f;
    if (axis2 >= 0 && axis2 != axis) v[static_cast<std::size_t>(axis2)] = w2;
    double n2 = 0.0;
    for (float x : v) n2 += static_cast<double>(x) * static_cast<double>(x);
    const float inv = static_cast<float>(1.0 / std::sqrt(n2));
    for (float& x : v) x *= inv;
    return v;
}

petit::BackpackPrototypeBank make_test_creature_bank() {
    const std::vector<std::array<float, 128>> rows = {
        make_unit_basis(0), // 43014 海胆 (shore)
        make_unit_basis(1), // 43007 寄居蟹 (shore)
        make_unit_basis(2), // 41001 三色锦鲤 (fish)
        make_unit_basis(3), // 10053 木材 (Other non-creature)
    };
    const std::string meta = R"({"version":1})";
    std::vector<std::uint8_t> bytes;
    bytes.insert(bytes.end(), {'B', 'P', 'B', 'K'});
    append_le32(bytes, 1u);
    append_le32(bytes, static_cast<std::uint32_t>(rows.size()));
    append_le32(bytes, 128u);
    append_le32(bytes, static_cast<std::uint32_t>(meta.size()));
    bytes.insert(bytes.end(), meta.begin(), meta.end());
    for (const auto& r : rows) {
        for (float f : r) {
            append_le16(bytes, petit::BackpackPrototypeBank::fp32_to_fp16(f));
        }
    }
    const std::string catalog_json = R"({
        "version": 1,
        "items": [
            {"id": 43014, "n": "海胆", "t": "Creatures", "c": 0},
            {"id": 43007, "n": "寄居蟹", "t": "Creatures", "c": 0},
            {"id": 41001, "n": "三色锦鲤", "t": "Creatures", "c": 0},
            {"id": 10053, "n": "木材", "t": "Other", "c": 0}
        ]
    })";
    petit::BackpackPrototypeBank bank;
    expect_true(bank.load_bank_bytes(bytes).ok(), "synthetic bpbk load should succeed");
    expect_true(bank.load_catalog_json(catalog_json).ok(), "synthetic backpack catalog load should succeed");
    return bank;
}

petit::Image make_toast_frame(bool draw_pill, bool draw_icon, int text_shift_x = 0) {
    petit::Image img(1280, 720, 3);
    img.fill_bgr(140, 165, 195); // 明亮沙滩底色
    if (draw_pill) {
        // 左侧深色胶囊 (64, 386, 216, 48) + 白色文字笔画
        img.fill_rect_bgr({64, 386, 216, 48}, 36, 40, 46);
        img.fill_rect_bgr({76 + text_shift_x, 400, 72, 14}, 242, 242, 245);
        img.fill_rect_bgr({160 + text_shift_x, 402, 28, 12}, 235, 235, 240);
    }
    if (draw_icon) {
        // 圆形图标徽章 (22, 390, 42, 42) 内绘制高对比度多彩图案以通过空格预检
        for (int y = 392; y < 430; ++y) {
            for (int x = 24; x < 62; ++x) {
                const int dx = x - 43;
                const int dy = y - 411;
                if (dx * dx + dy * dy <= 17 * 17) {
                    img.set_bgr(x, y,
                                static_cast<std::uint8_t>((x * 7) & 0xFF),
                                static_cast<std::uint8_t>(50 + (y * 5) % 170),
                                static_cast<std::uint8_t>(220 - std::abs(dx) * 6));
                }
            }
        }
    }
    return img;
}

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

        std::vector<petit::OcrHit> friend_only_hits = {
            petit::OcrHit{"盘鲍", petit::Rect{80, 390, 90, 22}, 0.95},
            petit::OcrHit{"好友小明钓获", petit::Rect{82, 416, 130, 18}, 0.90},
        };
        const auto friend_obs = hook.parse_ocr_hits(friend_only_hits, "shore", "toast", 1.0);
        expect_true(!friend_obs.has_value(), "friend subline toast should be filtered out");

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

        // 上游 #1721（Issue #1688）：从好友岛返家转移备用背包物品产生的「获得了 <鱼> / Obtained / Received」
        // 必须被忽略且不泄漏为未识别物种，同时保留裸鱼名、显式钓获动词与赶海/捕虫获得提示。
        const std::vector<std::vector<petit::OcrHit>> ignored_fish_transfer_rows = {
            {petit::OcrHit{"获得了 巨骨舌鱼 x1", petit::Rect{70, 398, 160, 26}, 0.96}},
            {petit::OcrHit{"获得了巨骨舌鱼×1", petit::Rect{70, 398, 160, 26}, 0.96}},
            {petit::OcrHit{"獲得了 巨骨舌魚 x1", petit::Rect{70, 398, 160, 26}, 0.96}},
            {petit::OcrHit{"恭喜获得 鲫鱼 x1", petit::Rect{70, 398, 160, 26}, 0.96}},
            {petit::OcrHit{"获得了", petit::Rect{70, 398, 60, 26}, 0.95},
             petit::OcrHit{"巨骨舌鱼 x1", petit::Rect{134, 398, 100, 26}, 0.96}},
            {petit::OcrHit{"Obtained Arapaima x1", petit::Rect{70, 398, 190, 26}, 0.96}},
            {petit::OcrHit{"Received: Blue Tang x1", petit::Rect{70, 398, 190, 26}, 0.96}},
            {petit::OcrHit{"Received:", petit::Rect{70, 398, 70, 26}, 0.95},
             petit::OcrHit{"Blue Tang x1", petit::Rect{144, 398, 120, 26}, 0.96}},
        };
        for (const auto& transfer_hits : ignored_fish_transfer_rows) {
            const auto obs = hook.parse_ocr_hits(transfer_hits, "", "toast", 1.0);
            expect_true(!obs.has_value(), "generic gain fish transfer toast must be ignored");
        }
        {
            const auto bare_fish = hook.parse_ocr_hits(
                {petit::OcrHit{"小丑鱼 x1", petit::Rect{70, 398, 120, 26}, 0.96}}, "", "toast", 1.0);
            expect_true(bare_fish.has_value() && bare_fish->matched && bare_fish->canonical_name == "小丑鱼",
                        "bare fish toast should remain recorded");

            const auto caught_fish = hook.parse_ocr_hits(
                {petit::OcrHit{"钓到了 巨骨舌鱼 x1", petit::Rect{70, 398, 160, 26}, 0.96}}, "", "toast", 1.0);
            expect_true(caught_fish.has_value() && caught_fish->matched && caught_fish->canonical_name == "巨骨舌鱼",
                        "explicit catch verb fish toast should remain recorded");

            const auto shore_gain = hook.parse_ocr_hits(
                {petit::OcrHit{"获得了 盘鲍 x1", petit::Rect{70, 398, 140, 26}, 0.96}}, "", "toast", 1.0);
            expect_true(shore_gain.has_value() && shore_gain->matched && shore_gain->kind == "shore",
                        "generic gain shore toast should remain recorded");

            const auto mixed_transfer_and_catch = hook.parse_ocr_hits(
                {petit::OcrHit{"获得了 巨骨舌鱼 x1", petit::Rect{70, 344, 160, 26}, 0.95},
                 petit::OcrHit{"小丑鱼 x1", petit::Rect{70, 398, 120, 26}, 0.96}},
                "", "toast", 1.0);
            expect_true(mixed_transfer_and_catch.has_value() && mixed_transfer_and_catch->matched &&
                            mixed_transfer_and_catch->canonical_name == "小丑鱼",
                        "mixed transfer + catch should record only catch");
        }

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
        fill_rect(68, 382, 220, 423, 70);
        fill_rect(76, 387, 130, 395, 235);
        fill_rect(76, 410, 120, 415, 165);
        expect_true(petit::HarvestToastOcr::is_friend_catch_toast(
                        friend_frame.view(), mapper, 402.0),
                    "shifted upper white + lower gray subline should trigger friend toast pixel check");
    }

    // 7. 左侧主 Toast / 圆形图标 ROI 像素级对齐 + 视觉新鲜度基线差分
    {
        petit::CoordMapper mapper(1280, 720);
        const auto primary = petit::HarvestToastOcr::toast_primary_roi(mapper);
        const auto icon = petit::HarvestToastOcr::toast_icon_roi(mapper, 411.0);
        const auto diff_roi = petit::HarvestToastOcr::toast_diff_roi(mapper);
        expect_true(primary.x == 64 && primary.y == 386 && primary.w == 450 && primary.h == 52,
                    "1280x720 toast_primary_roi should match (64,386,450,52)");
        expect_true(icon.x == 22 && icon.y == 390 && icon.w == 42 && icon.h == 42,
                    "1280x720 toast_icon_roi should match (22,390,42,42)");

        const petit::Image blank = make_toast_frame(false, false);
        const petit::Image toast_a = make_toast_frame(true, true, 0);
        const petit::Image toast_b = make_toast_frame(true, true, 48);
        const double sc_blank = petit::HarvestToastOcr::score_left_toast_visual(blank.view(), mapper, 411.0);
        const double sc_a = petit::HarvestToastOcr::score_left_toast_visual(toast_a.view(), mapper, 411.0);
        const double sc_b = petit::HarvestToastOcr::score_left_toast_visual(toast_b.view(), mapper, 411.0);
        expect_true(sc_blank == 0.0, "blank frame visual toast score should be 0");
        expect_true(sc_a > 0.0 && sc_b > 0.0, "toast pill frame should have positive visual score");
        expect_true(!petit::HarvestToastOcr::is_fresh_left_toast(
                        toast_a.view().subview(diff_roi), sc_a, toast_a.view().subview(diff_roi), sc_a),
                    "identical pre/post toast crop must be treated as stale");
        expect_true(petit::HarvestToastOcr::is_fresh_left_toast(
                        toast_b.view().subview(diff_roi), sc_b, toast_a.view().subview(diff_roi), sc_a),
                    "shifted white text in toast pill should be treated as fresh");
    }

    // 8. 文字 OCR 命中时零模型开销；文字未命中时自动回退背包物品模型识别（含全局非目标否决与好友过滤）
    {
        petit::HarvestToastOcr hook;
        hook.set_catalog(cat);
        petit::BackpackItemRecognizer bp;
        bp.set_bank(make_test_creature_bank());
        int model_calls = 0;
        std::array<float, 128> hook_emb = make_unit_basis(0); // 海胆
        std::array<float, 5> hook_q = {0.0f, 0.0f, 0.0f, 0.0f, 3.0f}; // Radiant 高置信
        bp.set_infer_hook_for_test([&](const float*, std::vector<float>& emb, std::vector<float>& q,
                                       std::vector<float>& st, std::string&) {
            ++model_calls;
            emb.assign(hook_emb.begin(), hook_emb.end());
            q.assign(hook_q.begin(), hook_q.end());
            st.assign({-2.0f, -2.0f, -2.0f, 2.0f});
            return true;
        });

        FakeClock clock;
        StubOcr ocr;
        petit::CoordMapper mapper(1280, 720);
        const petit::Image toast_img = make_toast_frame(true, true);
        std::vector<std::string> logs;

        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

        // 8a. OCR 直接命中时严禁触发背包模型推理
        ocr.hits = {petit::OcrHit{"盘鲍 x1", petit::Rect{80, 400, 120, 24}, 0.95}};
        const auto ocr_ok = hook.observe_pickup_result(ctx, toast_img.view(), "", "shore", "sess_bp", &bp);
        expect_true(ocr_ok.has_value() && ocr_ok->matched, "OCR hit should succeed");
        expect_eq_str(ocr_ok ? ocr_ok->canonical_name : "", "盘鲍", "OCR hit canonical_name");
        expect_true(model_calls == 0, "OCR hit must not invoke backpack_item model");

        // 8b. OCR 文本残缺/未命中目录时，回退背包物品模型识别出 海胆【焕彩】并上报 source=backpack_item
        clock.now += 5.0;
        logs.clear();
        ocr.hits = {petit::OcrHit{"海? x1", petit::Rect{80, 400, 90, 24}, 0.85}};
        const auto bp_ok = hook.observe_pickup_result(ctx, toast_img.view(), "", "shore", "sess_bp", &bp);
        expect_true(bp_ok.has_value() && bp_ok->matched, "backpack_item fallback should match species");
        expect_true(model_calls == 1, "backpack_item fallback should run once on OCR miss");
        if (bp_ok.has_value()) {
            expect_eq_str(bp_ok->canonical_name, "海胆", "fallback canonical_name");
            expect_eq_str(bp_ok->species_id, "43014", "fallback species_id");
            expect_eq_str(bp_ok->source, "backpack_item", "fallback source");
            expect_true(bp_ok->is_radiant, "radiant quality head should set is_radiant");
            expect_eq_str(petit::HarvestToastOcr::format_catch_display_name(bp_ok),
                          "海胆【焕彩】（模型识别）", "display name with radiant + model badge");
        }
        expect_true(!logs.empty(), "fallback should emit harvest_item metric");
        if (!logs.empty()) {
            const std::string_view prefix = "@@PETIT:METRIC@@ ";
            auto parsed = petit::parse_json(logs[0].substr(prefix.size()));
            expect_true(parsed.ok() && parsed.value.is_object(), "fallback metric JSON valid");
            if (parsed.ok()) {
                const auto* sp = parsed.value.find("species");
                const auto* src = parsed.value.find("source");
                expect_eq_str(sp ? sp->as_string() : "", "海胆", "metric species from backpack_item");
                expect_eq_str(src ? src->as_string() : "", "backpack_item", "metric source");
            }
        }

        // 8c. Shift-Left 全局非目标否决：当非生物（木材，axis 3）相似度压过海胆（axis 0）时拒判
        clock.now += 5.0;
        hook_emb = make_unit_basis(3, 0.78f, 0); // non_target(3) > target(0) + 0.02
        hook_q = {3.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        ocr.hits = {petit::OcrHit{"奇怪残字 x1", petit::Rect{80, 400, 110, 24}, 0.85}};
        const auto vetoed = hook.observe_pickup_result(ctx, toast_img.view(), "", "shore", "sess_bp", &bp);
        expect_true(!vetoed.has_value() || !vetoed->matched,
                    "global non-target veto must reject non-creature icon");

        // 8d. 联机好友 Toast 副行必须阻断背包物品模型兜底（0 次推理）
        clock.now += 5.0;
        const int calls_before_friend = model_calls;
        hook_emb = make_unit_basis(0);
        ocr.hits = {
            petit::OcrHit{"海? x1", petit::Rect{80, 390, 90, 22}, 0.90},
            petit::OcrHit{"好友小明钓获", petit::Rect{82, 416, 130, 18}, 0.90},
        };
        const auto friend_veto = hook.observe_pickup_result(ctx, toast_img.view(), "", "shore", "sess_bp", &bp);
        expect_true(!friend_veto.has_value(), "friend toast must return nullopt");
        expect_true(model_calls == calls_before_friend, "friend toast must not invoke backpack_item");

        // 8e. 已知非生物拾取标签（木材）必须跳过背包模型
        clock.now += 5.0;
        const int calls_before_wood = model_calls;
        ocr.hits.clear();
        (void)hook.observe_pickup_result(ctx, toast_img.view(), "木材", "shore", "sess_bp", &bp);
        expect_true(model_calls == calls_before_wood, "known non-creature pickup tag must skip backpack_item");
    }

    // 9. settle_catch_card：延迟左侧 Toast 轮询早退 + OCR 失败后峰值帧模型兜底 + 残余旧 Toast 抑制
    {
        class SequenceFrames final : public petit::IFrameSource {
        public:
            std::vector<petit::Image> seq;
            std::size_t idx = 0;
            petit::Result<petit::Image> capture() override {
                if (seq.empty()) return petit::Result<petit::Image>::failure("empty");
                const std::size_t k = std::min(idx, seq.size() - 1);
                ++idx;
                return petit::Result<petit::Image>::success(seq[k].clone());
            }
        };

        petit::HarvestToastOcr hook;
        hook.set_catalog(cat);
        petit::CoordMapper mapper(1280, 720);
        const petit::Image blank = make_toast_frame(false, false);
        const petit::Image toast_img = make_toast_frame(true, true);

        // 9a. 延迟 2 拍后 Toast 出现，OCR 命中立即早退且 0 模型调用
        {
            FakeClock clock;
            SequenceFrames frames;
            frames.seq = {blank.clone(), toast_img.clone(), toast_img.clone(), toast_img.clone()};
            StubOcr ocr;
            ocr.fn = [&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
                if (frames.idx >= 2) {
                    return {petit::OcrHit{"寄居蟹 x1", petit::Rect{80, 400, 120, 24}, 0.96}};
                }
                return {};
            };
            petit::BackpackItemRecognizer bp;
            bp.set_bank(make_test_creature_bank());
            int model_calls = 0;
            bp.set_infer_hook_for_test([&](const float*, std::vector<float>&, std::vector<float>&,
                                           std::vector<float>&, std::string&) {
                ++model_calls;
                return false;
            });

            std::vector<std::string> logs;
            petit::TaskContext ctx{};
            ctx.clock = &clock;
            ctx.frames = &frames;
            ctx.ocr = &ocr;
            ctx.mapper = &mapper;
            ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

            petit::CatchCardSettleOptions sopts{};
            sopts.kind_hint = "shore";
            sopts.session_id = "sess_settle_ocr";
            sopts.max_wait_s = 1.35;
            sopts.poll_interval_s = 0.15;
            sopts.backpack_recognizer_override = &bp;

            const auto res = hook.settle_catch_card(ctx, blank.view(), sopts);
            expect_true(res.feedback_detected && res.observation.has_value() && res.observation->matched,
                        "delayed toast OCR settle should match");
            expect_eq_str(res.observation ? res.observation->canonical_name : "", "寄居蟹",
                          "delayed toast canonical_name");
            expect_true(model_calls == 0, "delayed toast OCR hit must not invoke model");
            expect_true(clock.now < 10.6, "OCR hit should early-exit without burning full wait window");
            expect_true(logs.size() == 2, "settle should emit harvest_item + pickup_item metrics");
        }

        // 9b. Toast 出现后 OCR 乱码未命中，随后淡出 -> 提前结束等待并在峰值清晰帧上由背包模型识别 寄居蟹
        {
            FakeClock clock;
            SequenceFrames frames;
            frames.seq = {toast_img.clone(), toast_img.clone(), blank.clone(), blank.clone()};
            StubOcr ocr;
            ocr.fn = [&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
                if (frames.idx <= 2) {
                    return {petit::OcrHit{"?? x1", petit::Rect{80, 400, 80, 24}, 0.82}};
                }
                return {};
            };
            petit::BackpackItemRecognizer bp;
            bp.set_bank(make_test_creature_bank());
            int model_calls = 0;
            bp.set_infer_hook_for_test([&](const float*, std::vector<float>& emb, std::vector<float>& q,
                                           std::vector<float>& st, std::string&) {
                ++model_calls;
                const auto v = make_unit_basis(1); // 寄居蟹
                emb.assign(v.begin(), v.end());
                q.assign({3.0f, 0.0f, 0.0f, 0.0f, 0.0f});
                st.assign({-2.0f, -2.0f, -2.0f, -2.0f});
                return true;
            });

            std::vector<std::string> logs;
            petit::TaskContext ctx{};
            ctx.clock = &clock;
            ctx.frames = &frames;
            ctx.ocr = &ocr;
            ctx.mapper = &mapper;
            ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

            petit::CatchCardSettleOptions sopts{};
            sopts.kind_hint = "shore";
            sopts.session_id = "sess_settle_bp";
            sopts.max_wait_s = 1.35;
            sopts.poll_interval_s = 0.15;
            sopts.backpack_recognizer_override = &bp;

            const auto res = hook.settle_catch_card(ctx, blank.view(), sopts);
            expect_true(res.feedback_detected && res.observation.has_value() && res.observation->matched,
                        "settle backpack_item fallback should match after fade-out");
            expect_eq_str(res.observation ? res.observation->canonical_name : "", "寄居蟹",
                          "settle backpack_item canonical_name");
            expect_eq_str(res.observation ? res.observation->source : "", "backpack_item",
                          "settle backpack_item source");
            expect_true(model_calls == 1, "settle fallback should call model once on peak frame");
        }

        // 9c. 捕获前已存在同一条残余旧 Toast 时，不重读也不误用旧图标触发模型
        {
            FakeClock clock;
            SequenceFrames frames;
            frames.seq = {toast_img.clone(), toast_img.clone()};
            StubOcr ocr;
            ocr.hits = {petit::OcrHit{"海胆 x1", petit::Rect{80, 400, 100, 24}, 0.95}};
            petit::BackpackItemRecognizer bp;
            bp.set_bank(make_test_creature_bank());
            int model_calls = 0;
            bp.set_infer_hook_for_test([&](const float*, std::vector<float>& emb, std::vector<float>& q,
                                           std::vector<float>& st, std::string&) {
                ++model_calls;
                const auto v = make_unit_basis(0);
                emb.assign(v.begin(), v.end());
                q.assign({3.0f, 0.0f, 0.0f, 0.0f, 0.0f});
                st.assign({-2.0f, -2.0f, -2.0f, -2.0f});
                return true;
            });

            petit::TaskContext ctx{};
            ctx.clock = &clock;
            ctx.frames = &frames;
            ctx.ocr = &ocr;
            ctx.mapper = &mapper;

            const auto diff_roi = petit::HarvestToastOcr::toast_diff_roi(mapper);
            const double pre_sc = petit::HarvestToastOcr::score_left_toast_visual(toast_img.view(), mapper, 411.0);
            petit::CatchCardSettleOptions sopts{};
            sopts.kind_hint = "shore";
            sopts.max_wait_s = 0.30;
            sopts.poll_interval_s = 0.15;
            sopts.pre_toast_crop = toast_img.view().subview(diff_roi);
            sopts.pre_toast_score = pre_sc;
            sopts.backpack_recognizer_override = &bp;

            const auto res = hook.settle_catch_card(ctx, toast_img.view(), sopts);
            expect_true(!res.feedback_detected && !res.observation.has_value(),
                        "stale unchanged toast must not produce catch feedback");
            expect_true(ocr.calls == 0 && model_calls == 0,
                        "stale unchanged toast must invoke 0 OCR and 0 model calls");
        }
    }

    // 10. settle_catch_card：新图鉴 / 焕彩对话气泡提取物种名并自动点击 dialogue_continue 消框
    {
        class PostDismissFrames final : public petit::IFrameSource {
        public:
            petit::Image clear_frame;
            petit::Result<petit::Image> capture() override {
                return petit::Result<petit::Image>::success(clear_frame.clone());
            }
        };

        petit::HarvestToastOcr hook;
        hook.set_catalog(cat);
        petit::CoordMapper mapper(1280, 720);
        petit::DialogueDetector dd;
        FakeClock clock;
        StubTouch touch_raw;
        petit::TouchGuard touch(touch_raw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        StubOcr ocr;
        ocr.hits = {
            petit::OcrHit{"第一次抓到了喜欢躲在沙子里的螯龙虾的焕彩个体！", petit::Rect{360, 560, 420, 32}, 0.96},
        };
        PostDismissFrames frames;
        frames.clear_frame = make_toast_frame(false, false);

        // 构造真实奶油新图鉴对话气泡（无金色选项胶囊）
        petit::Image dlg_img = make_toast_frame(false, false);
        dlg_img.fill_rect_bgr({360, 535, 560, 145}, 215, 242, 248);
        dlg_img.fill_rect_bgr({410, 575, 180, 18}, 42, 48, 56);

        std::vector<std::string> logs;
        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

        petit::CatchCardSettleOptions sopts{};
        sopts.kind_hint = "shore";
        sopts.session_id = "sess_dlg";
        const auto res = hook.settle_catch_card(ctx, dlg_img.view(), sopts);
        expect_true(res.feedback_detected && res.dismissed_dialogue,
                    "new-catch dialogue should be detected and dismissed");
        expect_true(touch_raw.clicks >= 1, "should tap dialogue_continue to dismiss");
        expect_true(res.observation.has_value() && res.observation->matched,
                    "new-catch dialogue should extract species");
        if (res.observation.has_value()) {
            expect_eq_str(res.observation->canonical_name, "螯龙虾", "dialogue species name");
            expect_eq_str(res.observation->source, "dialogue", "dialogue source");
            expect_true(res.observation->is_radiant, "dialogue radiant flag");
            expect_true(res.observation->is_new, "dialogue new flag");
        }
    }

    // 11. settle_catch_card：暗底奖励弹窗文字未命中时自动对中央物品图标调用背包模型识别并消框
    {
        class ClearAfterTapFrames final : public petit::IFrameSource {
        public:
            petit::Image clear_frame;
            petit::Result<petit::Image> capture() override {
                return petit::Result<petit::Image>::success(clear_frame.clone());
            }
        };

        petit::HarvestToastOcr hook;
        hook.set_catalog(cat);
        petit::CoordMapper mapper(1280, 720);
        FakeClock clock;
        StubTouch touch_raw;
        petit::TouchGuard touch(touch_raw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        StubOcr ocr;
        ocr.fn = [&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            const auto proi = mapper.roi("reward_prompt");
            if (roi.y == proi.y && roi.h == proi.h) {
                return {petit::OcrHit{"点击空白处继续", petit::Rect{540, 650, 200, 28}, 0.95}};
            }
            return {};
        };
        petit::BackpackItemRecognizer bp;
        bp.set_bank(make_test_creature_bank());
        int model_calls = 0;
        bp.set_infer_hook_for_test([&](const float*, std::vector<float>& emb, std::vector<float>& q,
                                       std::vector<float>& st, std::string&) {
            ++model_calls;
            const auto v = make_unit_basis(0); // 海胆
            emb.assign(v.begin(), v.end());
            q.assign({3.0f, 0.0f, 0.0f, 0.0f, 0.0f});
            st.assign({-2.0f, -2.0f, -2.0f, -2.0f});
            return true;
        });

        // 暗底模态弹窗 + 中央多彩图标 (588, 288, 104, 104)
        petit::Image modal(1280, 720, 3);
        modal.fill_bgr(24, 28, 34);
        for (int y = 300; y < 380; ++y) {
            for (int x = 600; x < 680; ++x) {
                modal.set_bgr(x, y,
                              static_cast<std::uint8_t>((x * 5) & 0xFF),
                              static_cast<std::uint8_t>(60 + (y * 3) % 160),
                              static_cast<std::uint8_t>(200 - (x - 600)));
            }
        }
        ClearAfterTapFrames frames;
        frames.clear_frame = make_toast_frame(false, false);

        std::vector<std::string> logs;
        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

        petit::CatchCardSettleOptions sopts{};
        sopts.kind_hint = "shore";
        sopts.session_id = "sess_reward_bp";
        sopts.backpack_recognizer_override = &bp;
        const auto res = hook.settle_catch_card(ctx, modal.view(), sopts);
        expect_true(res.feedback_detected && res.dismissed_reward_popup,
                    "dimmed reward popup should be detected and dismissed");
        expect_true(touch_raw.clicks >= 1, "reward popup should be dismissed via tap");
        expect_true(model_calls == 1, "reward popup OCR miss should invoke backpack_item once");
        expect_true(res.observation.has_value() && res.observation->matched,
                    "reward popup model fallback should resolve species");
        if (res.observation.has_value()) {
            expect_eq_str(res.observation->canonical_name, "海胆", "reward popup species name");
            expect_eq_str(res.observation->source, "backpack_item", "reward popup fallback source");
        }
    }

    if (g_failures == 0) {
        std::cout << "[PASS] test_harvest_toast_ocr (all checks passed)\n";
        return 0;
    }
    std::cerr << "[FAIL] test_harvest_toast_ocr (" << g_failures << " failures)\n";
    return 1;
}
