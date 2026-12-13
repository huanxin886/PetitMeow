#include "test_framework.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/ort_session.hpp"
#include "petit/png_loader.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"

namespace {

using namespace petit;

class RecordingClock final : public IClock {
public:
    double now_s() const override { return t_; }
    void sleep_s(double seconds) override {
        if (seconds > 0.0) t_ += seconds;
    }
    void advance(double seconds) { t_ += seconds; }

private:
    double t_ = 100.0;
};

struct TouchEvent {
    std::string kind;
    int contact = 0;
    int x = 0;
    int y = 0;
    int x2 = 0;
    int y2 = 0;
};

class RecordingTouchBackend final : public ITouchBackend {
public:
    bool click(int x, int y, int contact, int) override {
        events.push_back({"click", contact, x, y, x, y});
        return true;
    }
    bool swipe(int x1, int y1, int x2, int y2, int, int contact, int) override {
        events.push_back({"swipe", contact, x1, y1, x2, y2});
        return true;
    }
    bool touch_down(int contact, int x, int y, int) override {
        events.push_back({"down", contact, x, y, x, y});
        return true;
    }
    bool touch_move(int contact, int x, int y, int) override {
        events.push_back({"move", contact, x, y, x, y});
        return true;
    }
    bool touch_up(int contact) override {
        events.push_back({"up", contact, 0, 0, 0, 0});
        return true;
    }

    std::vector<TouchEvent> events;
};

class AlwaysIdleHudProbe final : public IHudProbe {
public:
    bool is_idle_hud(const ImageView&, const CoordMapper&) override { return true; }
    bool is_rod_equipped(const ImageView&, const CoordMapper&) override { return true; }
};

class ScriptedFrameSource final : public IFrameSource {
public:
    explicit ScriptedFrameSource(std::vector<Image> seq) : frames_(std::move(seq)) {}

    Result<Image> capture() override {
        if (frames_.empty()) return Result<Image>::failure("empty");
        const std::size_t idx = std::min(calls_, frames_.size() - 1);
        ++calls_;
        return Result<Image>::success(frames_[idx].clone());
    }

    std::size_t call_count() const { return calls_; }

private:
    std::vector<Image> frames_;
    std::size_t calls_ = 0;
};

// 构造含右侧小地图与顶部主世界 HUD 特征的合成 720p 帧（is_main_world_hud 通过）：
// - is_coastal=false 时为纯内陆草地帧（无海面，用于压测 use_map=false 全程零开图）；
// - is_coastal=true 时左侧为深蓝海面 + 清晰暗鱼影，右侧为暖沙滩（用于验证 patrol_only 零抛竿）。
Image make_world_frame(bool is_coastal, bool with_fish_shadow = false) {
    Image img(1280, 720, PixelFormat::BGR24, 0);
    for (int y = 0; y < 720; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < 1280; ++x) {
            std::uint8_t b = 70, g = 148, r = 82; // 默认内陆草地
            if (is_coastal) {
                if (x < 460) {
                    b = 185;
                    g = 115;
                    r = 35; // 清晰深蓝海面
                } else {
                    b = 145;
                    g = 188;
                    r = 218; // 暖沙滩
                }
            }
            row[x * 3 + 0] = b;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = r;
        }
    }
    if (is_coastal && with_fish_shadow) {
        // 在左侧海面放置一个显著暗色椭圆形鱼影（patrol_only=true 必须零抛竿）。
        for (int y = 260; y < 310; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 220; x < 310; ++x) {
                const double dx = (x - 265.0) / 42.0;
                const double dy = (y - 285.0) / 22.0;
                if (dx * dx + dy * dy <= 1.0) {
                    row[x * 3 + 0] = 32;
                    row[x * 3 + 1] = 28;
                    row[x * 3 + 2] = 18;
                }
            }
        }
    }
    // 绘制右上角小地图圆盘与左下角摇杆浅灰底环，满足主世界 HUD 快速探测。
    for (int y = 40; y < 140; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 1120; x < 1220; ++x) {
            const double dx = x - 1170.0;
            const double dy = y - 90.0;
            const double dist = std::hypot(dx, dy);
            if (dist <= 44.0 && dist >= 36.0) {
                row[x * 3 + 0] = 235;
                row[x * 3 + 1] = 235;
                row[x * 3 + 2] = 235;
            }
        }
    }
    return img;
}

std::string read_text_file(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

} // namespace

// 1. 验证 SHA-256 黄金向量、15 键规范语义子集紧凑 JSON 及 use_map/patrol_only 归一化。
PETIT_TEST(v10_s1_sha256_and_canonical_15key_semantic_hash_golden) {
    EXPECT_EQ(sha256_hex_lower(""),
              std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    EXPECT_EQ(sha256_hex_lower("abc"),
              std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));

    const std::string input =
        R"({"patrol_only":true,"use_map":false,"use_cached_map":true,"auto_nav_to_coast":true,"auto_claim_footprints":true,"max_catches":100,"patrol_minutes":15,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true,"custom_stop":false})";
    const auto v = parse_and_validate_patrol_fishing_config(input);
    EXPECT_TRUE(v.ok);
    EXPECT_TRUE(v.config.patrol_only);
    EXPECT_FALSE(v.config.use_map);
    EXPECT_FALSE(v.config.effective_use_map());
    EXPECT_FALSE(v.config.effective_use_cached_map());
    EXPECT_FALSE(v.config.effective_auto_nav_to_coast());
    EXPECT_FALSE(v.config.effective_auto_claim_footprints());
    EXPECT_EQ(v.config.effective_max_catches(), 0);
    EXPECT_EQ(v.config.effective_patrol_seconds(), 900);

    const std::string expected_golden_json =
        R"({"action":"PetitCoastalFishing","auto_claim_footprints":false,"catch_limit_active":false,"custom_stop":false,"effective_auto_nav_to_coast":false,"effective_max_catches":0,"effective_patrol_seconds":900,"effective_use_cached_map":false,"effective_use_map":false,"patrol_mode":"loop","patrol_only":true,"schema_version":2,"shore_mode":"contour_2d","use_map":false,"use_onnx":true})";
    EXPECT_EQ(v.canonical_actual_values_json, expected_golden_json);
    EXPECT_EQ(v.semantic_hash, sha256_hex_lower(expected_golden_json));
    EXPECT_EQ(v.semantic_hash.size(), 64u);

    // 验证自定义双零不限归 86400s，以及 single_pass / current 枚举规范化。
    const auto v2 = parse_and_validate_patrol_fishing_config(
        R"({"patrol_only":true,"use_map":true,"custom_stop":true,"custom_target_catches":0,"custom_max_duration_minutes":0,"patrol_mode":"single_pass","shore_mode":"current"})");
    EXPECT_TRUE(v2.ok);
    EXPECT_EQ(v2.config.effective_patrol_seconds(), 86400);
    EXPECT_TRUE(v2.canonical_actual_values_json.find(R"("patrol_mode":"one_way")") != std::string::npos);
    EXPECT_TRUE(v2.canonical_actual_values_json.find(R"("shore_mode":"legacy_1d")") != std::string::npos);
    EXPECT_TRUE(v2.canonical_actual_values_json.find(R"("effective_patrol_seconds":86400)") != std::string::npos);
}

// 2. 验证首次触控前本地硬拒绝（畸形 JSON、错类型、越界、未知枚举、patrol_only=false 违约、语义哈希漂移）均为 0 触控且发出明确 v2 回执。
PETIT_TEST(v10_s1_pre_touch_hard_rejection_zero_touches) {
    auto run_case = [](std::string_view json_param,
                       const std::string& expected_code,
                       bool expect_ack_line) {
        RecordingClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        ScriptedFrameSource frames({make_world_frame(true, true)});
        std::vector<std::string> logs;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

        const auto res = run_coastal_fishing_from_json(ctx, json_param);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.error_code, expected_code);
        EXPECT_EQ(backend.events.size(), 0u);
        EXPECT_EQ(frames.call_count(), 0u);
        EXPECT_EQ(touch.active_count(), 0);

        std::string ack_line;
        for (const auto& l : logs) {
            if (l.rfind("@@PETIT:CONFIG_ACK@@ ", 0) == 0) {
                ack_line = l;
                break;
            }
        }
        if (expect_ack_line) {
            EXPECT_FALSE(ack_line.empty());
            const auto ack_parsed = parse_json(std::string_view(ack_line).substr(21));
            EXPECT_TRUE(ack_parsed.ok());
            EXPECT_TRUE(ack_parsed.value.is_object());
            EXPECT_EQ(ack_parsed.value.find("schemaVersion")->as_int(0), 2);
            EXPECT_FALSE(ack_parsed.value.find("accepted")->as_bool(true));
            EXPECT_EQ(ack_parsed.value.find("rejectCode")->as_string(), expected_code);
        }
    };

    run_case("{malformed", "CONFIG_INVALID_JSON", false);
    run_case("[]", "CONFIG_INVALID_JSON", false);
    run_case(R"({"patrol_only":"false"})", "CONFIG_TYPE_MISMATCH", false);
    run_case(R"({"use_map":"off"})", "CONFIG_TYPE_MISMATCH", false);
    run_case(R"({"patrol_minutes":"15"})", "CONFIG_TYPE_MISMATCH", false);
    run_case(R"({"patrol_minutes":0.01})", "CONFIG_OUT_OF_RANGE", false);
    run_case(R"({"patrol_minutes":999})", "CONFIG_OUT_OF_RANGE", false);
    run_case(R"({"max_catches":250})", "CONFIG_OUT_OF_RANGE", false);
    run_case(R"({"patrol_mode":"zigzag"})", "CONFIG_INVALID_ENUM", false);
    run_case(R"({"shore_mode":"unknown_algo"})", "CONFIG_INVALID_ENUM", false);

    // 注入 patrol_only=false 但 _petit_stamp 要求 requirePatrolOnly=true：首触前硬拒绝并回执。
    run_case(
        R"({"patrol_only":false,"use_map":false,"_petit_stamp":{"schemaVersion":2,"sessionId":"sess-s1","taskInstanceId":"inst-1","taskName":"PetitCoastalFishing","action":"PetitCoastalFishing","sequence":3,"configHash":"cfg-h","requirePatrolOnly":true}})",
        "CONFIG_PATROL_ONLY_VIOLATION", true);

    // 注入被篡改的 semanticHash：C++ 独立重算后拒绝且绝不盲回显错误哈希。
    {
        RecordingClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        ScriptedFrameSource frames({make_world_frame(true, true)});
        std::vector<std::string> logs;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

        const std::string bad_hash = "0000000000000000000000000000000000000000000000000000000000000000";
        const std::string param =
            R"({"patrol_only":true,"use_map":false,"_petit_stamp":{"schemaVersion":2,"sessionId":"sess-h","taskInstanceId":"inst-2","taskName":"PetitCoastalFishing","action":"PetitCoastalFishing","sequence":4,"configHash":"cfg-h","semanticHash":")" +
            bad_hash + R"(","requirePatrolOnly":true}})";
        const auto res = run_coastal_fishing_from_json(ctx, param);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.error_code, std::string("CONFIG_SEMANTIC_HASH_MISMATCH"));
        EXPECT_EQ(backend.events.size(), 0u);
        std::string ack_line;
        for (const auto& l : logs) {
            if (l.rfind("@@PETIT:CONFIG_ACK@@ ", 0) == 0) ack_line = l;
        }
        EXPECT_FALSE(ack_line.empty());
        const auto ack = parse_json(std::string_view(ack_line).substr(21));
        EXPECT_TRUE(ack.ok());
        EXPECT_EQ(ack.value.find("taskInstanceId")->as_string(), std::string("inst-2"));
        EXPECT_EQ(ack.value.find("sequence")->as_int(0), 4);
        EXPECT_TRUE(ack.value.find("semanticHash")->as_string() != bad_hash);
    }
}

// 3. 验证 use_map=false（即使旧参数 use_cached_map/auto_nav_to_coast 均为 true）全过程零开图、零抛竿、无残留触点。
PETIT_TEST(v10_s1_use_map_false_zero_map_open_and_pure_patrol_zero_cast) {
    // 场景 A：内陆无海开局 + 持续无海帧（旧路径若开地图会点小地图按钮 (1170,90) 附近），强制验证真实进入巡逻且 0 次地图点击。
    {
        RecordingClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        AlwaysIdleHudProbe hud;
        ScriptedFrameSource frames({make_world_frame(false, false)});
        std::vector<std::string> logs;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
        ctx.is_stopping = [&]() { return frames.call_count() >= 18u; };

        const std::string base_json =
            R"({"patrol_only":true,"use_map":false,"use_cached_map":true,"auto_nav_to_coast":true,"auto_claim_footprints":true,"patrol_minutes":1.0,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true})";
        const auto pre = parse_and_validate_patrol_fishing_config(base_json);
        EXPECT_TRUE(pre.ok);
        const std::string stamped =
            R"({"patrol_only":true,"use_map":false,"use_cached_map":true,"auto_nav_to_coast":true,"auto_claim_footprints":true,"patrol_minutes":1.0,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true,"_petit_stamp":{"schemaVersion":2,"sessionId":"sess-nomap","taskInstanceId":"inst-nomap-1","taskName":"PetitCoastalFishing","action":"PetitCoastalFishing","sequence":1,"configHash":"h-nomap","semanticHash":")" +
            pre.semantic_hash + R"(","requirePatrolOnly":true}})";

        PatrolConfigRuntimeMeta meta{};
        meta.coastal_seg_ready = false;
        meta.contour_offset_px_720 = 55;
        meta.touch_backend = "shizuku";
        const auto res = run_coastal_fishing_from_json(ctx, stamped, 165.0, "PetitCoastalFishing", &meta);

        // 证明真实进入巡逻主循环并执行了俯视/扫海动作（非未进主世界提前退出）。
        EXPECT_TRUE(frames.call_count() >= 5u);
        EXPECT_TRUE(!backend.events.empty());
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(res.footprints_claimed, 0);
        EXPECT_EQ(res.eat_attempts, 0);
        EXPECT_EQ(touch.active_count(), 0);

        // 核验零小地图/大地图按钮点击（右上角 x>=1060 && y<=180），且无地图寻路日志。
        for (const auto& ev : backend.events) {
            if (ev.kind == "click" || ev.kind == "down") {
                const bool in_minimap_zone = (ev.x >= 1060 && ev.y <= 180);
                EXPECT_FALSE(in_minimap_zone);
            }
        }
        bool saw_accepted_ack = false;
        bool saw_patrol_start = false;
        bool saw_nomap_tag = false;
        for (const auto& l : logs) {
            EXPECT_EQ(l.find("离线地图自动寻路"), std::string::npos);
            EXPECT_EQ(l.find("按大地图朝向"), std::string::npos);
            EXPECT_EQ(l.find("启用地图寻路返回海边"), std::string::npos);
            if (l.find("开始海岸纯巡逻测试") != std::string::npos) saw_patrol_start = true;
            if (l.find("地图=关(纯海岸视觉)") != std::string::npos) saw_nomap_tag = true;
            if (l.rfind("@@PETIT:CONFIG_ACK@@ ", 0) == 0) {
                const auto ack = parse_json(std::string_view(l).substr(21));
                EXPECT_TRUE(ack.ok());
                EXPECT_TRUE(ack.value.find("accepted")->as_bool(false));
                EXPECT_EQ(ack.value.find("sessionId")->as_string(), std::string("sess-nomap"));
                EXPECT_EQ(ack.value.find("taskInstanceId")->as_string(), std::string("inst-nomap-1"));
                EXPECT_EQ(ack.value.find("semanticHash")->as_string(), pre.semantic_hash);
                saw_accepted_ack = true;
            }
        }
        EXPECT_TRUE(saw_accepted_ack);
        EXPECT_TRUE(saw_patrol_start);
        EXPECT_TRUE(saw_nomap_tag);
    }

    // 场景 B：有清晰鱼影的海岸画面，patrol_only=true + use_map=false 确认真实沿海岸推进且零抛竿、无残留触点。
    {
        RecordingClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        AlwaysIdleHudProbe hud;
        ScriptedFrameSource frames({make_world_frame(true, true)});
        std::vector<std::string> logs;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
        ctx.is_stopping = [&]() { return frames.call_count() >= 12u; };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"max_catches":1,"patrol_minutes":15.0,"auto_claim_footprints":true,"auto_eat":true})");
        EXPECT_TRUE(frames.call_count() >= 5u);
        EXPECT_TRUE(!backend.events.empty());
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(res.fish_sighted, 0);
        EXPECT_EQ(res.total_catches, 0);
        EXPECT_EQ(res.footprints_claimed, 0);
        EXPECT_EQ(res.eat_attempts, 0);
        EXPECT_EQ(touch.active_count(), 0);
    }
}

// 4. 校验仓内 resource/interface.json 与 resource/resource/pipeline/fishing.json 的 S1 纯巡逻锁与 use_map 选项配置。
PETIT_TEST(v10_s1_resource_interface_and_pipeline_lock_verification) {
    const std::filesystem::path res_dir(PETIT_REPO_RESOURCE_DIR);
    const std::filesystem::path fishing_path = res_dir / "pipeline" / "fishing.json";
    const std::filesystem::path interface_path = res_dir.parent_path() / "interface.json";

    const auto fishing_doc = parse_json(read_text_file(fishing_path));
    EXPECT_TRUE(fishing_doc.ok());
    const JsonValue* coastal_node = fishing_doc.value.find("PetitCoastalFishing");
    EXPECT_TRUE(coastal_node != nullptr && coastal_node->is_object());
    const JsonValue* param = coastal_node->find("custom_action_param");
    EXPECT_TRUE(param != nullptr && param->is_object());
    EXPECT_TRUE(param->find("patrol_only")->as_bool(false));
    EXPECT_TRUE(param->find("use_map")->as_bool(false));

    const auto iface_doc = parse_json(read_text_file(interface_path));
    EXPECT_TRUE(iface_doc.ok());
    const JsonValue* options = iface_doc.value.find("option");
    EXPECT_TRUE(options != nullptr && options->is_object());
    const JsonValue* opt_po = options->find("CoastalFish_PatrolOnly");
    EXPECT_TRUE(opt_po != nullptr && opt_po->is_object());
    EXPECT_EQ(opt_po->find("default_case")->as_string(), std::string("on"));

    const JsonValue* opt_um = options->find("CoastalFish_UseMap");
    EXPECT_TRUE(opt_um != nullptr && opt_um->is_object());
    EXPECT_EQ(opt_um->find("default_case")->as_string(), std::string("on"));
    const JsonValue* um_cases = opt_um->find("cases");
    EXPECT_TRUE(um_cases != nullptr && um_cases->is_array());
    bool found_off_false = false;
    for (const auto& c : um_cases->as_array()) {
        if (c.find("name")->as_string() == "off") {
            const JsonValue* po = c.find("pipeline_override");
            const JsonValue* node = po ? po->find("PetitCoastalFishing") : nullptr;
            const JsonValue* cp = node ? node->find("custom_action_param") : nullptr;
            if (cp && cp->find("use_map") && !cp->find("use_map")->as_bool(true)) {
                found_off_false = true;
            }
        }
    }
    EXPECT_TRUE(found_off_false);

    const JsonValue* presets = iface_doc.value.find("preset");
    EXPECT_TRUE(presets != nullptr && presets->is_array());
    bool saw_coastal_preset_locked = false;
    bool saw_acceptance_preset = false;
    for (const auto& pr : presets->as_array()) {
        const std::string pname = pr.find("name")->as_string();
        if (pname == "CoastalFishing" || pname == "CoastalPatrolAcceptance") {
            const JsonValue* tasks = pr.find("task");
            EXPECT_TRUE(tasks != nullptr && tasks->is_array());
            for (const auto& tk : tasks->as_array()) {
                if (tk.find("name")->as_string() == "PetitCoastalFishing") {
                    const JsonValue* topt = tk.find("option");
                    EXPECT_TRUE(topt != nullptr && topt->is_object());
                    if (pname == "CoastalFishing") {
                        EXPECT_EQ(topt->find("CoastalFish_PatrolOnly")->as_string(), std::string("on"));
                        EXPECT_EQ(topt->find("CoastalFish_UseMap")->as_string(), std::string("on"));
                        saw_coastal_preset_locked = true;
                    } else if (pname == "CoastalPatrolAcceptance") {
                        EXPECT_EQ(topt->find("CoastalFish_PatrolOnly")->as_string(), std::string("on"));
                        EXPECT_EQ(topt->find("CoastalFish_UseMap")->as_string(), std::string("off"));
                        EXPECT_EQ(topt->find("CoastalFish_AutoClaimFootprints")->as_string(), std::string("off"));
                        EXPECT_EQ(topt->find("CoastalFish_AutoEat")->as_string(), std::string("off"));
                        saw_acceptance_preset = true;
                    }
                }
            }
        }
    }
    EXPECT_TRUE(saw_coastal_preset_locked);
    EXPECT_TRUE(saw_acceptance_preset);
}

// 5. S3 端到端离线回放：真实 coastal_seg.onnx + use_map=false 纯海岸紧贴海边巡逻（零开图、零抛竿、偏内陆向海收敛、草地越界零开图）。
PETIT_TEST(v10_s3_coastal_seg_tight_patrol_zero_map_and_inland_guard) {
    const std::filesystem::path res_dir(PETIT_REPO_RESOURCE_DIR);
    const std::filesystem::path seg_model = res_dir / "model" / "coastal" / "coastal_seg.onnx";
    EXPECT_TRUE(std::filesystem::is_regular_file(seg_model));
    EXPECT_TRUE(OrtRuntime::instance().available());

    CoastalAiBundle ai_bundle;
    std::string err;
    EXPECT_TRUE(ai_bundle.segmenter.load(seg_model, 2, &err));
    EXPECT_TRUE(ai_bundle.segmenter.ready());

    // 构造左侧深蓝海面(x<480, 距中心 640 约 160px，模拟偏离水线)、右侧暖沙滩的 1280x720 海岸帧。
    auto make_drifted_left_coast = []() {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 1280; ++x) {
                if (x < 480) {
                    row[x * 3 + 0] = 198;
                    row[x * 3 + 1] = 132;
                    row[x * 3 + 2] = 18;
                } else {
                    row[x * 3 + 0] = 150;
                    row[x * 3 + 1] = 186;
                    row[x * 3 + 2] = 214;
                }
            }
        }
        return img;
    };

    // 场景 A：真实 coastal_seg.onnx + use_map=false 巡逻偏内陆海岸，验证 ONNX 优先生效、目标偏移 50px、主动向海收敛且零开图零抛竿。
    {
        RecordingClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        AlwaysIdleHudProbe hud;
        ScriptedFrameSource frames({make_drifted_left_coast()});
        std::vector<std::string> logs;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.coastal_ai = &ai_bundle;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
        ctx.is_stopping = [&]() { return frames.call_count() >= 10u; };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"use_onnx":true,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":15.0})");

        EXPECT_TRUE(frames.call_count() >= 5u);
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(res.footprints_claimed, 0);
        EXPECT_EQ(touch.active_count(), 0);

        bool saw_onnx_seg = false;
        bool saw_tight_offset_50 = false;
        for (const auto& l : logs) {
            if (l.find("coastal_seg=onnx") != std::string::npos) saw_onnx_seg = true;
            if (l.find("贴岸目标偏移=50px") != std::string::npos) saw_tight_offset_50 = true;
            EXPECT_EQ(l.find("离线地图自动寻路"), std::string::npos);
            EXPECT_EQ(l.find("启用地图寻路返回海边"), std::string::npos);
        }
        EXPECT_TRUE(saw_onnx_seg);
        EXPECT_TRUE(saw_tight_offset_50);

        // 验证左海偏内陆时至少产生向左(海侧)的移动或左偏航收敛动作，且零小地图点击。
        const Point joy_center = mapper.point("joystick_center");
        bool saw_seaward_bias_or_yaw = false;
        for (const auto& ev : backend.events) {
            if (ev.kind == "click" || ev.kind == "down") {
                EXPECT_FALSE(ev.x >= 1060 && ev.y <= 180);
            }
            if ((ev.kind == "down" || ev.kind == "move") && ev.contact == 0 && ev.x < joy_center.x - 10) {
                saw_seaward_bias_or_yaw = true;
            }
            if ((ev.kind == "move") && ev.contact == 1 && ev.x < 640) {
                saw_seaward_bias_or_yaw = true;
            }
        }
        EXPECT_TRUE(saw_seaward_bias_or_yaw);
    }

    // 场景 B：真实 coastal_seg.onnx + use_map=false 遇纯草地内陆越界帧，验证触发纯视觉寻海恢复且严格零开图。
    {
        RecordingClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        AlwaysIdleHudProbe hud;
        ScriptedFrameSource frames({make_world_frame(false, false)});
        std::vector<std::string> logs;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.coastal_ai = &ai_bundle;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
        ctx.is_stopping = [&]() { return frames.call_count() >= 16u; };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"use_onnx":true,"use_cached_map":true,"auto_nav_to_coast":true,"patrol_minutes":15.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        for (const auto& ev : backend.events) {
            if (ev.kind == "click" || ev.kind == "down") {
                EXPECT_FALSE(ev.x >= 1060 && ev.y <= 180);
            }
        }
        bool saw_onnx_seg = false;
        for (const auto& l : logs) {
            if (l.find("coastal_seg=onnx") != std::string::npos) saw_onnx_seg = true;
            EXPECT_EQ(l.find("启用地图寻路返回海边"), std::string::npos);
        }
        EXPECT_TRUE(saw_onnx_seg);
    }
}

// 6. S4 巡逻主循环对接：直岸纯巡逻持续外圈满推 (>=95% 外圈半径、零无故 UP/回中)，用户停止后全释放且后续 MOVE=0。
PETIT_TEST(v10_s4_patrol_loop_continuous_outer_ring_and_stop_lock_zero_move) {
    RecordingClock clock;
    RecordingTouchBackend backend;
    TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    AlwaysIdleHudProbe hud;

    // 紧贴 50px 左海直岸帧（x<590 深蓝海面 -> player_x=640 距水线正好 50px，带微微滚动特征避免误判停滞）。
    std::vector<Image> seq;
    for (int f = 0; f < 16; ++f) {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 1280; ++x) {
                if (x < 590) {
                    row[x * 3 + 0] = 195;
                    row[x * 3 + 1] = 128;
                    row[x * 3 + 2] = 20;
                } else {
                    // 陆地纵向平移纹理模拟正常前进行进，不触发静态卡死看门狗。
                    const int band = ((y + f * 24) / 36) % 2;
                    row[x * 3 + 0] = static_cast<std::uint8_t>(band ? 140 : 158);
                    row[x * 3 + 1] = static_cast<std::uint8_t>(band ? 178 : 196);
                    row[x * 3 + 2] = static_cast<std::uint8_t>(band ? 205 : 222);
                }
            }
        }
        seq.push_back(std::move(img));
    }
    ScriptedFrameSource frames(std::move(seq));

    bool stop_triggered = false;
    std::size_t events_after_stop_idx = 0;
    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.is_stopping = [&]() {
        if (!stop_triggered && frames.call_count() >= 12u) {
            stop_triggered = true;
            events_after_stop_idx = backend.events.size();
        }
        return stop_triggered;
    };

    const auto res = run_coastal_fishing_from_json(
        ctx,
        R"({"patrol_only":true,"use_map":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":15.0})");

    EXPECT_EQ(res.casts_attempted, 0);
    EXPECT_EQ(touch.active_count(), 0);
    EXPECT_TRUE(stop_triggered);

    // 统计正常巡航阶段 contact 0 的 DOWN/UP/MOVE 与满推半径（>= 设定外圈 95%）。
    const Point center = mapper.point("joystick_center");
    const double outer_r = 152.0 * mapper.scale();
    int move_downs = 0;
    int move_ups_before_stop = 0;
    int move_outer_samples = 0;
    for (std::size_t i = 0; i < backend.events.size(); ++i) {
        const auto& ev = backend.events[i];
        if (ev.contact == 0 && ev.kind == "down") {
            ++move_downs;
        }
        if (i < events_after_stop_idx && ev.contact == 0 && ev.kind == "up") {
            ++move_ups_before_stop;
        }
        if (ev.contact == 0 && ev.kind == "move") {
            const double dist = std::hypot(static_cast<double>(ev.x - center.x),
                                           static_cast<double>(ev.y - center.y));
            EXPECT_TRUE(dist >= outer_r * 0.94); // 含 1px 整像素取整容差，目标 >=95%
            ++move_outer_samples;
        }
        if (i >= events_after_stop_idx) {
            // 停止触发后禁止再发任何新的 MOVE 或 DOWN，只允许收尾释放 UP。
            EXPECT_TRUE(ev.kind != "move" && ev.kind != "down");
        }
    }
    EXPECT_TRUE(move_downs >= 1);
    EXPECT_EQ(move_ups_before_stop, 0);
    EXPECT_TRUE(move_outer_samples >= 1);
}

// 7. 缺陷 #4 回归（纯合成自包含，CI 永可跑）：
//    - 7a: 脚贴白浪浅滩（raw 深海距 ~190px 且内陆背景有草地）-> 0 次误触发沙滩守护、0 次无故松杆、保持外圈满推前行；
//    - 7b: 安全暖沙滩走廊轻中度偏离（~155px、无草雪）-> 走 S4 连续外圈平滑向海偏航收敛，0 次 release_move 断触；
//    - 7c: 真正误入内陆绿草地 -> 严格拦截并向海拉回（防越界零放宽）；
//    - 7d: 真正误入内陆冷雪地且顶墙卡滞 -> 严格拦截且绝不清零 stall_ticks 掩盖卡死（必定掉头脱困）。
PETIT_TEST(v10_s3_surf_zone_beach_guard_no_false_release_and_strict_inland_pullback) {
    // 7a. 脚贴宽白浪水线（右侧 x>=830 深海，x=675..830 紧邻连片白浪，x=520..675 湿润沙滩，x<520 背景草坡）
    {
        RecordingClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        AlwaysIdleHudProbe hud;

        std::vector<Image> seq;
        for (int f = 0; f < 32; ++f) {
            Image img(1280, 720, PixelFormat::BGR24, 0);
            for (int y = 0; y < 720; ++y) {
                std::uint8_t* row = img.row(y);
                const int band = ((y + f * 24) / 36) % 2;
                for (int x = 0; x < 1280; ++x) {
                    // 远端背景草坡（确保 inland_grass_ratio >= 0.35，随前进同步纵向滚动）
                    std::uint8_t b = static_cast<std::uint8_t>(band ? 42 : 52);
                    std::uint8_t g = static_cast<std::uint8_t>(band ? 144 : 162);
                    std::uint8_t r = static_cast<std::uint8_t>(band ? 56 : 68);
                    if (x >= 830) {
                        b = 198;
                        g = 132;
                        r = 18; // 右侧深海（raw dist ≈ 190px > 120px）
                    } else if (x >= 675) {
                        b = 228;
                        g = 232;
                        r = 224; // 连通近岸白浪带（距角色脚边仅 ~35px）
                    } else if (x >= 520) {
                        b = static_cast<std::uint8_t>(band ? 64 : 78);
                        g = static_cast<std::uint8_t>(band ? 108 : 122);
                        r = static_cast<std::uint8_t>(band ? 152 : 166); // 脚下湿沙滩（带滚动纹理避免静态卡死）
                    }
                    row[x * 3 + 0] = b;
                    row[x * 3 + 1] = g;
                    row[x * 3 + 2] = r;
                }
            }
            seq.push_back(std::move(img));
        }
        ScriptedFrameSource frames(std::move(seq));
        std::vector<std::string> logs;

        bool stop_triggered = false;
        std::size_t events_after_stop_idx = 0;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
        ctx.is_stopping = [&]() {
            if (!stop_triggered && frames.call_count() >= 24u) {
                stop_triggered = true;
                events_after_stop_idx = backend.events.size();
            }
            return stop_triggered;
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(stop_triggered);

        for (const auto& l : logs) {
            EXPECT_EQ(l.find("已超出沙滩守护范围"), std::string::npos);
            EXPECT_EQ(l.find("主动向海侧走入浅滩"), std::string::npos);
            EXPECT_EQ(l.find("启用地图寻路返回海边"), std::string::npos);
        }

        const Point center = mapper.point("joystick_center");
        const double outer_r = 152.0 * mapper.scale();
        int move_ups_before_stop = 0;
        int pure_seaward_pushes = 0;
        int outer_samples = 0;
        for (std::size_t i = 0; i < backend.events.size(); ++i) {
            const auto& ev = backend.events[i];
            if (ev.kind == "click" || ev.kind == "down") {
                EXPECT_FALSE(ev.x >= 1060 && ev.y <= 180);
            }
            if (i < events_after_stop_idx && ev.contact == 0 && ev.kind == "up") {
                ++move_ups_before_stop;
            }
            if (ev.contact == 0 && ev.kind == "move") {
                const double dx = static_cast<double>(ev.x - center.x);
                const double dy = static_cast<double>(ev.y - center.y);
                const double dist = std::hypot(dx, dy);
                EXPECT_TRUE(dist >= outer_r * 0.94);
                ++outer_samples;
                // 脚贴白浪时严禁出现纯向右 (3点钟) 推撞水线动作
                if (dx > outer_r * 0.80 && std::abs(dy) < outer_r * 0.35) {
                    ++pure_seaward_pushes;
                }
            }
        }
        EXPECT_EQ(move_ups_before_stop, 0);
        EXPECT_EQ(pure_seaward_pushes, 0);
        EXPECT_TRUE(outer_samples >= 1);
    }

    // 7b. 安全暖沙滩走廊轻中度偏离（距海 ~155px，无草地/雪地越界）：保持连续外圈满推平滑向海收敛，0 次 release_move。
    {
        RecordingClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        AlwaysIdleHudProbe hud;

        std::vector<Image> seq;
        for (int f = 0; f < 24; ++f) {
            Image img(1280, 720, PixelFormat::BGR24, 0);
            for (int y = 0; y < 720; ++y) {
                std::uint8_t* row = img.row(y);
                const int band = ((y + f * 24) / 36) % 2;
                for (int x = 0; x < 1280; ++x) {
                    if (x >= 795) {
                        row[x * 3 + 0] = 198;
                        row[x * 3 + 1] = 132;
                        row[x * 3 + 2] = 18;
                    } else {
                        row[x * 3 + 0] = static_cast<std::uint8_t>(band ? 170 : 186);
                        row[x * 3 + 1] = static_cast<std::uint8_t>(band ? 196 : 210);
                        row[x * 3 + 2] = static_cast<std::uint8_t>(band ? 212 : 226);
                    }
                }
            }
            seq.push_back(std::move(img));
        }
        ScriptedFrameSource frames(std::move(seq));
        std::vector<std::string> logs;

        bool stop_triggered = false;
        std::size_t events_after_stop_idx = 0;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
        ctx.is_stopping = [&]() {
            if (!stop_triggered && frames.call_count() >= 18u) {
                stop_triggered = true;
                events_after_stop_idx = backend.events.size();
            }
            return stop_triggered;
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        for (const auto& l : logs) {
            EXPECT_EQ(l.find("已超出沙滩守护范围"), std::string::npos);
        }

        const Point center = mapper.point("joystick_center");
        const double outer_r = 152.0 * mapper.scale();
        int move_ups_before_stop = 0;
        bool saw_smooth_seaward_converge = false;
        for (std::size_t i = 0; i < backend.events.size(); ++i) {
            const auto& ev = backend.events[i];
            if (i < events_after_stop_idx && ev.contact == 0 && ev.kind == "up") {
                ++move_ups_before_stop;
            }
            if (ev.contact == 0 && ev.kind == "move") {
                const double dx = static_cast<double>(ev.x - center.x);
                const double dy = static_cast<double>(ev.y - center.y);
                EXPECT_TRUE(std::hypot(dx, dy) >= outer_r * 0.94);
                // 向右海平滑斜前收敛（dx > 15 且保持前向分量 dy < -outer_r * 0.50）
                if (dx > 15.0 && dy < -outer_r * 0.50) {
                    saw_smooth_seaward_converge = true;
                }
            }
        }
        EXPECT_EQ(move_ups_before_stop, 0);
        EXPECT_TRUE(saw_smooth_seaward_converge);
    }

    // 7c. 真正误入内陆绿草地（草地占比 >=70%，距右侧海面 240px 且无白浪/浅水）：必须严格拦截并向海拉回。
    {
        RecordingClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        AlwaysIdleHudProbe hud;

        std::vector<Image> seq;
        for (int f = 0; f < 16; ++f) {
            Image img(1280, 720, PixelFormat::BGR24, 0);
            for (int y = 0; y < 720; ++y) {
                std::uint8_t* row = img.row(y);
                const int band = ((y + f * 24) / 36) % 2;
                for (int x = 0; x < 1280; ++x) {
                    if (x >= 880) {
                        row[x * 3 + 0] = 205;
                        row[x * 3 + 1] = 130;
                        row[x * 3 + 2] = 15; // 右侧海面（距角色 240px）
                    } else {
                        row[x * 3 + 0] = static_cast<std::uint8_t>(band ? 34 : 42);
                        row[x * 3 + 1] = static_cast<std::uint8_t>(band ? 138 : 154);
                        row[x * 3 + 2] = static_cast<std::uint8_t>(band ? 48 : 58); // 纯内陆绿草地
                    }
                }
            }
            seq.push_back(std::move(img));
        }
        ScriptedFrameSource frames(std::move(seq));
        std::vector<std::string> logs;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
        ctx.is_stopping = [&]() { return frames.call_count() >= 14u; };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);

        bool saw_inland_guard_trigger = false;
        for (const auto& l : logs) {
            if (l.find("已超出沙滩守护范围") != std::string::npos) {
                saw_inland_guard_trigger = true;
            }
            EXPECT_EQ(l.find("启用地图寻路返回海边"), std::string::npos);
        }
        EXPECT_TRUE(saw_inland_guard_trigger);

        const Point center = mapper.point("joystick_center");
        bool saw_seaward_pull = false;
        for (const auto& ev : backend.events) {
            if (ev.contact == 0 && (ev.kind == "down" || ev.kind == "move") && ev.x > center.x + 25) {
                saw_seaward_pull = true;
            }
        }
        EXPECT_TRUE(saw_seaward_pull);
    }

    // 7d. 真正误入内陆冷白雪地 + 陆地静止顶墙但海面波光抖动（复现旧版 return_seaward 误返 true + stall_ticks=0 死循环）：
    //     雪地防泛洪保持 +0px 严格拦截，且守护绝不掩盖卡死（必定掉头脱困）。
    {
        RecordingClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        AlwaysIdleHudProbe hud;

        std::vector<Image> seq;
        for (int f = 0; f < 32; ++f) {
            Image snow_wall(1280, 720, PixelFormat::BGR24, 0);
            snow_wall.fill_bgr(232, 225, 220); // 静止冷白雪地（snowy_bg 禁白浪扩展）
            const std::uint8_t wave_b = static_cast<std::uint8_t>((f % 2 == 0) ? 205 : 185);
            const std::uint8_t wave_g = static_cast<std::uint8_t>((f % 2 == 0) ? 130 : 112);
            snow_wall.fill_rect_bgr({880, 0, 400, 720}, wave_b, wave_g, 15); // 远右侧深海波光微闪
            seq.push_back(std::move(snow_wall));
        }

        ScriptedFrameSource frames(std::move(seq));
        std::vector<std::string> logs;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":0.10})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(res.turnarounds >= 1);

        bool saw_snow_guard_trigger = false;
        for (const auto& l : logs) {
            if (l.find("已超出沙滩守护范围") != std::string::npos) {
                saw_snow_guard_trigger = true;
            }
            EXPECT_EQ(l.find("启用地图寻路返回海边"), std::string::npos);
        }
        EXPECT_TRUE(saw_snow_guard_trigger);
    }
}

// 8. 缺陷 #4 真实 coastal_seg.onnx 离线回放验证：
//    - 若本地存在真机脱敏证据 720p_patrol_t60_masked.png / t80_masked.png，直接加载原图跑真实 ONNX 验证 0 次沙滩守护误触发；
//    - 始终同时运行不依赖本地 artifacts 的纯合成青绿浅水+白浪帧真实 ONNX 验证，确保干净 CI 永远覆盖 ONNX 路径。
PETIT_TEST(v10_s3_real_surf_720p_onnx_replay_no_beach_guard_false_trigger) {
    const std::filesystem::path res_dir(PETIT_REPO_RESOURCE_DIR);
    const std::filesystem::path seg_model = res_dir / "model" / "coastal" / "coastal_seg.onnx";
    EXPECT_TRUE(std::filesystem::is_regular_file(seg_model));
    EXPECT_TRUE(OrtRuntime::instance().available());

    CoastalAiBundle ai_bundle;
    std::string err;
    EXPECT_TRUE(ai_bundle.segmenter.load(seg_model, 2, &err));
    EXPECT_TRUE(ai_bundle.segmenter.ready());

    // 8a. 若本地留存实机 720p_patrol_t60_masked.png / t80_masked.png，直接离线回放真实 ONNX 验证零误触发。
    const std::filesystem::path repo_root = res_dir.parent_path().parent_path();
    const std::filesystem::path t60_path =
        repo_root / "artifacts" / "Next-Live-20261213" / "720p" / "720p_patrol_t60_masked.png";
    const std::filesystem::path t80_path =
        repo_root / "artifacts" / "Next-Live-20261213" / "720p" / "720p_patrol_t80_masked.png";
    if (std::filesystem::is_regular_file(t60_path) && std::filesystem::is_regular_file(t80_path)) {
        auto t60 = load_png_file(t60_path);
        auto t80 = load_png_file(t80_path);
        EXPECT_TRUE(t60.ok() && !t60.value.empty());
        EXPECT_TRUE(t80.ok() && !t80.value.empty());

        // 交替回放实机 t60/t80 帧（微滚动 12 拍）覆盖连续多拍，验证 0 次沙滩守护误触发且 0 开图 0 抛竿。
        std::vector<Image> seq;
        for (int i = 0; i < 12; ++i) {
            seq.push_back((i % 2 == 0) ? t60.value.clone() : t80.value.clone());
        }
        RecordingClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        AlwaysIdleHudProbe hud;
        ScriptedFrameSource frames(std::move(seq));
        std::vector<std::string> logs;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.coastal_ai = &ai_bundle;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
        ctx.is_stopping = [&]() { return frames.call_count() >= 10u; };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"use_onnx":true,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_TRUE(frames.call_count() >= 6u);
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);

        bool saw_onnx = false;
        for (const auto& l : logs) {
            if (l.find("coastal_seg=onnx") != std::string::npos) saw_onnx = true;
            EXPECT_EQ(l.find("已超出沙滩守护范围"), std::string::npos);
            EXPECT_EQ(l.find("主动向海侧走入浅滩"), std::string::npos);
            EXPECT_EQ(l.find("启用地图寻路返回海边"), std::string::npos);
        }
        EXPECT_TRUE(saw_onnx);
        for (const auto& ev : backend.events) {
            if (ev.kind == "click" || ev.kind == "down") {
                EXPECT_FALSE(ev.x >= 1060 && ev.y <= 180);
            }
        }
    }

    // 8b. 纯合成青绿浅水 + 白浪 + 暖湿沙滩帧走真实 coastal_seg.onnx，保证无 artifacts 的 CI 仍全链路覆盖。
    {
        std::vector<Image> seq;
        for (int f = 0; f < 14; ++f) {
            Image img(1280, 720, PixelFormat::BGR24, 0);
            for (int y = 0; y < 720; ++y) {
                std::uint8_t* row = img.row(y);
                const int band = ((y + f * 24) / 36) % 2;
                for (int x = 0; x < 1280; ++x) {
                    if (x >= 840) {
                        row[x * 3 + 0] = 152;
                        row[x * 3 + 1] = 148;
                        row[x * 3 + 2] = 34; // 深海青蓝
                    } else if (x >= 720) {
                        row[x * 3 + 0] = 128;
                        row[x * 3 + 1] = 182;
                        row[x * 3 + 2] = 74; // 近岸青绿浅水带
                    } else if (x >= 675) {
                        row[x * 3 + 0] = 176;
                        row[x * 3 + 1] = 198;
                        row[x * 3 + 2] = 154; // 浅水边缘白浪泡沫
                    } else {
                        row[x * 3 + 0] = static_cast<std::uint8_t>(band ? 56 : 70);
                        row[x * 3 + 1] = static_cast<std::uint8_t>(band ? 98 : 112);
                        row[x * 3 + 2] = static_cast<std::uint8_t>(band ? 146 : 160); // 脚下湿润沙滩
                    }
                }
            }
            seq.push_back(std::move(img));
        }

        RecordingClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        AlwaysIdleHudProbe hud;
        ScriptedFrameSource frames(std::move(seq));
        std::vector<std::string> logs;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.coastal_ai = &ai_bundle;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
        ctx.is_stopping = [&]() { return frames.call_count() >= 10u; };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"use_onnx":true,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_TRUE(frames.call_count() >= 6u);
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        for (const auto& l : logs) {
            EXPECT_EQ(l.find("已超出沙滩守护范围"), std::string::npos);
            EXPECT_EQ(l.find("启用地图寻路返回海边"), std::string::npos);
        }
    }
}
