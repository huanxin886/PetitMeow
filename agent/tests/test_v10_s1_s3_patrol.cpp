#include "test_framework.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "petit/coastal/coastal_contour_tracker.hpp"
#include "petit/coastal/coastal_micro_runner.hpp"
#include "petit/coastal/coastal_obstacle_avoidance.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/coastal_contour.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/ort_session.hpp"
#include "petit/png_loader.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "petit/virtual_joystick.hpp"
#include "../src/tasks/fishing/core/fishing_metrics.hpp"
#include "../src/tasks/fishing/patrol/patrol_internal.hpp"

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

// 1. 验证 SHA-256 黄金向量、16 键规范语义子集紧凑 JSON 及 use_map/patrol_only/continuous_sprint 归一化。
PETIT_TEST(v10_s1_sha256_and_canonical_15key_semantic_hash_golden) {
    EXPECT_EQ(sha256_hex_lower(""),
              std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    EXPECT_EQ(sha256_hex_lower("abc"),
              std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));

    // 缺失 continuous_sprint 按默认 true 兼容旧配置，且与显式 true 生成逐字节一致的 16 键黄金哈希。
    const std::string input =
        R"({"patrol_only":true,"use_map":false,"use_cached_map":true,"auto_nav_to_coast":true,"auto_claim_footprints":true,"max_catches":100,"patrol_minutes":15,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true,"custom_stop":false})";
    const auto v = parse_and_validate_patrol_fishing_config(input);
    EXPECT_TRUE(v.ok);
    EXPECT_TRUE(v.config.patrol_only);
    EXPECT_FALSE(v.config.use_map);
    EXPECT_TRUE(v.config.continuous_sprint);
    EXPECT_TRUE(v.config.effective_continuous_sprint());
    EXPECT_FALSE(v.config.effective_use_map());
    EXPECT_FALSE(v.config.effective_use_cached_map());
    EXPECT_FALSE(v.config.effective_auto_nav_to_coast());
    EXPECT_FALSE(v.config.effective_auto_claim_footprints());
    EXPECT_EQ(v.config.effective_max_catches(), 0);
    EXPECT_EQ(v.config.effective_patrol_seconds(), 900);

    const std::string expected_golden_on =
        R"({"action":"PetitCoastalFishing","auto_claim_footprints":false,"catch_limit_active":false,"continuous_sprint":true,"custom_stop":false,"effective_auto_nav_to_coast":false,"effective_max_catches":0,"effective_patrol_seconds":900,"effective_use_cached_map":false,"effective_use_map":false,"patrol_mode":"loop","patrol_only":true,"schema_version":2,"shore_mode":"contour_2d","use_map":false,"use_onnx":true})";
    const std::string expected_hash_on = "06e55a4655a42b4724c583efde8e68dc747c5d605abec04c2bcf418d8aa65679";
    EXPECT_EQ(v.canonical_actual_values_json, expected_golden_on);
    EXPECT_EQ(v.semantic_hash, expected_hash_on);
    EXPECT_EQ(v.semantic_hash, sha256_hex_lower(expected_golden_on));
    EXPECT_EQ(v.semantic_hash.size(), 64u);

    // 显式 continuous_sprint=false 必须产出与 Kotlin 端 SP-01 逐字节一致的 16 键黄金串与哈希。
    const std::string input_off =
        R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_cached_map":true,"auto_nav_to_coast":true,"auto_claim_footprints":true,"max_catches":100,"patrol_minutes":15,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true,"custom_stop":false})";
    const auto v_off = parse_and_validate_patrol_fishing_config(input_off);
    EXPECT_TRUE(v_off.ok);
    EXPECT_FALSE(v_off.config.continuous_sprint);
    EXPECT_FALSE(v_off.config.effective_continuous_sprint());
    const std::string expected_golden_off =
        R"({"action":"PetitCoastalFishing","auto_claim_footprints":false,"catch_limit_active":false,"continuous_sprint":false,"custom_stop":false,"effective_auto_nav_to_coast":false,"effective_max_catches":0,"effective_patrol_seconds":900,"effective_use_cached_map":false,"effective_use_map":false,"patrol_mode":"loop","patrol_only":true,"schema_version":2,"shore_mode":"contour_2d","use_map":false,"use_onnx":true})";
    const std::string expected_hash_off = "bf08aa105b53e9ebf54143be5edb9ee2c069ed19b3fc479402b15e1914d563af";
    EXPECT_EQ(v_off.canonical_actual_values_json, expected_golden_off);
    EXPECT_EQ(v_off.semantic_hash, expected_hash_off);
    EXPECT_EQ(v_off.semantic_hash, sha256_hex_lower(expected_golden_off));

    // 验证自定义双零不限归 86400s，以及 one_way / legacy_1d 正式枚举解析；已删旧别名被严格拒绝。
    const auto v2 = parse_and_validate_patrol_fishing_config(
        R"({"patrol_only":true,"use_map":true,"custom_stop":true,"custom_target_catches":0,"custom_max_duration_minutes":0,"patrol_mode":"one_way","shore_mode":"legacy_1d"})");
    EXPECT_TRUE(v2.ok);
    EXPECT_EQ(v2.config.effective_patrol_seconds(), 86400);
    EXPECT_TRUE(v2.canonical_actual_values_json.find(R"("continuous_sprint":true)") != std::string::npos);
    EXPECT_TRUE(v2.canonical_actual_values_json.find(R"("patrol_mode":"one_way")") != std::string::npos);
    EXPECT_TRUE(v2.canonical_actual_values_json.find(R"("shore_mode":"legacy_1d")") != std::string::npos);
    EXPECT_TRUE(v2.canonical_actual_values_json.find(R"("effective_patrol_seconds":86400)") != std::string::npos);
    EXPECT_FALSE(parse_and_validate_patrol_fishing_config(R"({"patrol_mode":"single_pass"})").ok);
    EXPECT_FALSE(parse_and_validate_patrol_fishing_config(R"({"shore_mode":"current"})").ok);

    // 验证 target_quality="gold_priority" 通过 S1 严格枚举校验且不破坏默认 v034_classic 抛竿策略。
    const auto v_gp = parse_and_validate_patrol_fishing_config(
        R"({"target_quality":"gold_priority","cast_strategy":"v034_classic"})");
    EXPECT_TRUE(v_gp.ok);
    EXPECT_EQ(v_gp.config.target_quality, std::string("gold_priority"));
    EXPECT_EQ(v_gp.config.cast_strategy, CastStrategy::V034Classic);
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
    run_case(R"({"continuous_sprint":"on"})", "CONFIG_TYPE_MISMATCH", false);
    run_case(R"({"continuous_sprint":1})", "CONFIG_TYPE_MISMATCH", false);
    run_case(R"({"continuous_sprint":null})", "CONFIG_TYPE_MISMATCH", false);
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

// 4. 校验仓内 resource/interface.json 与 resource/resource/pipeline/fishing.json 的常规默认配置（patrol_only=false/off）及 CoastalPatrolAcceptance 纯巡逻锁（on）。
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
    EXPECT_TRUE(param->find("patrol_only") != nullptr && param->find("patrol_only")->is_bool());
    EXPECT_FALSE(param->find("patrol_only")->as_bool(true));
    EXPECT_EQ(param->find("cast_strategy")->as_string(), std::string("v040_adaptive"));
    EXPECT_TRUE(param->find("map_nav_to_start") != nullptr && param->find("map_nav_to_start")->is_bool());
    EXPECT_TRUE(param->find("map_nav_to_start")->as_bool(false));
    EXPECT_TRUE(param->find("init_start_point") != nullptr && param->find("init_start_point")->is_bool());
    EXPECT_FALSE(param->find("init_start_point")->as_bool(true));
    EXPECT_TRUE(param->find("nav_mode") != nullptr && param->find("nav_mode")->is_string());
    EXPECT_EQ(param->find("nav_mode")->as_string(), std::string("coastal_visual"));
    EXPECT_TRUE(param->find("use_map") == nullptr);
    EXPECT_TRUE(param->find("use_cached_map") == nullptr);
    EXPECT_TRUE(param->find("max_catches") == nullptr);
    EXPECT_TRUE(param->find("patrol_minutes") == nullptr);
    EXPECT_TRUE(param->find("continuous_sprint") != nullptr && param->find("continuous_sprint")->is_bool());
    EXPECT_TRUE(param->find("continuous_sprint")->as_bool(false));

    const auto iface_doc = parse_json(read_text_file(interface_path));
    EXPECT_TRUE(iface_doc.ok());
    const JsonValue* options = iface_doc.value.find("option");
    EXPECT_TRUE(options != nullptr && options->is_object());
    const JsonValue* opt_po = options->find("CoastalFish_PatrolOnly");
    EXPECT_TRUE(opt_po != nullptr && opt_po->is_object());
    EXPECT_EQ(opt_po->find("default_case")->as_string(), std::string("off"));

    // 验证已移除旧地图开关与旧停止条件选项，替换为统一「启用地图寻路到开始点」及其子配置。
    EXPECT_TRUE(options->find("CoastalFish_UseMap") == nullptr);
    EXPECT_TRUE(options->find("CoastalFish_UseCachedMap") == nullptr);
    EXPECT_TRUE(options->find("CoastalFish_MaxCatches") == nullptr);
    EXPECT_TRUE(options->find("CoastalFish_PatrolMinutes") == nullptr);

    const JsonValue* opt_mn = options->find("CoastalFish_MapNavToStart");
    EXPECT_TRUE(opt_mn != nullptr && opt_mn->is_object());
    EXPECT_EQ(opt_mn->find("default_case")->as_string(), std::string("on"));
    const JsonValue* mn_cases = opt_mn->find("cases");
    EXPECT_TRUE(mn_cases != nullptr && mn_cases->is_array());
    bool found_off_false = false;
    bool found_on_children = false;
    for (const auto& c : mn_cases->as_array()) {
        const std::string cname = c.find("name") ? c.find("name")->as_string() : std::string{};
        if (cname == "off") {
            const JsonValue* po = c.find("pipeline_override");
            const JsonValue* node = po ? po->find("PetitCoastalFishing") : nullptr;
            const JsonValue* cp = node ? node->find("custom_action_param") : nullptr;
            if (cp && cp->find("map_nav_to_start") && !cp->find("map_nav_to_start")->as_bool(true)) {
                found_off_false = true;
            }
        } else if (cname == "on") {
            const JsonValue* child_opts = c.find("option");
            bool has_auto_coast = false;
            bool has_init_sp = false;
            if (child_opts && child_opts->is_array()) {
                for (const auto& co : child_opts->as_array()) {
                    if (co.as_string() == "CoastalFish_AutoNavToCoast") has_auto_coast = true;
                    if (co.as_string() == "CoastalFish_InitStartPoint") has_init_sp = true;
                }
            }
            found_on_children = has_auto_coast && has_init_sp;
        }
    }
    EXPECT_TRUE(found_off_false);
    EXPECT_TRUE(found_on_children);

    const JsonValue* opt_cs = options->find("CoastalFish_ContinuousSprint");
    EXPECT_TRUE(opt_cs != nullptr && opt_cs->is_object());
    EXPECT_EQ(opt_cs->find("type")->as_string(), std::string("select"));
    EXPECT_EQ(opt_cs->find("default_case")->as_string(), std::string("smart"));
    const JsonValue* cs_cases = opt_cs->find("cases");
    EXPECT_TRUE(cs_cases != nullptr && cs_cases->is_array());
    bool found_cs_smart = false;
    bool found_cs_always = false;
    bool found_cs_off = false;
    for (const auto& c : cs_cases->as_array()) {
        const std::string cname = c.find("name")->as_string();
        const JsonValue* po = c.find("pipeline_override");
        const JsonValue* node = po ? po->find("PetitCoastalFishing") : nullptr;
        const JsonValue* cp = node ? node->find("custom_action_param") : nullptr;
        if (cp && cp->find("continuous_sprint") && cp->find("continuous_sprint")->is_bool() &&
            cp->find("sprint_mode") && cp->find("sprint_mode")->is_string()) {
            const std::string sm = cp->find("sprint_mode")->as_string();
            const bool cs_bool = cp->find("continuous_sprint")->as_bool(false);
            if (cname == "smart" && sm == "smart" && cs_bool) found_cs_smart = true;
            if (cname == "always" && sm == "always" && cs_bool) found_cs_always = true;
            if (cname == "off" && sm == "off" && !cs_bool) found_cs_off = true;
        }
    }
    EXPECT_TRUE(found_cs_smart);
    EXPECT_TRUE(found_cs_always);
    EXPECT_TRUE(found_cs_off);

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
                        EXPECT_TRUE(topt->find("CoastalFish_PatrolOnly") != nullptr);
                        EXPECT_EQ(topt->find("CoastalFish_PatrolOnly")->as_string(), std::string("off"));
                        EXPECT_TRUE(topt->find("CoastalFish_MapNavToStart") != nullptr);
                        EXPECT_EQ(topt->find("CoastalFish_MapNavToStart")->as_string(), std::string("on"));
                        EXPECT_EQ(topt->find("CoastalFish_CastStrategy")->as_string(), std::string("v040_adaptive"));
                        EXPECT_TRUE(topt->find("CoastalFish_ContinuousSprint") != nullptr);
                        EXPECT_EQ(topt->find("CoastalFish_ContinuousSprint")->as_string(), std::string("smart"));
                        saw_coastal_preset_locked = true;
                    } else if (pname == "CoastalPatrolAcceptance") {
                        EXPECT_TRUE(topt->find("CoastalFish_PatrolOnly") != nullptr);
                        EXPECT_EQ(topt->find("CoastalFish_PatrolOnly")->as_string(), std::string("on"));
                        EXPECT_TRUE(topt->find("CoastalFish_MapNavToStart") != nullptr);
                        EXPECT_EQ(topt->find("CoastalFish_MapNavToStart")->as_string(), std::string("off"));
                        EXPECT_TRUE(topt->find("CoastalFish_ContinuousSprint") != nullptr);
                        EXPECT_EQ(topt->find("CoastalFish_ContinuousSprint")->as_string(), std::string("smart"));
                        EXPECT_TRUE(topt->find("CoastalFish_AutoClaimFootprints") != nullptr);
                        EXPECT_EQ(topt->find("CoastalFish_AutoClaimFootprints")->as_string(), std::string("off"));
                        EXPECT_TRUE(topt->find("CoastalFish_AutoEat") != nullptr);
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
        bool saw_tight_offset_38 = false;
        for (const auto& l : logs) {
            if (l.find("coastal_seg=onnx") != std::string::npos) saw_onnx_seg = true;
            if (l.find("贴岸目标偏移=38px") != std::string::npos) saw_tight_offset_38 = true;
            EXPECT_EQ(l.find("离线地图自动寻路"), std::string::npos);
            EXPECT_EQ(l.find("启用地图寻路返回海边"), std::string::npos);
        }
        EXPECT_TRUE(saw_onnx_seg);
        EXPECT_TRUE(saw_tight_offset_38);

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
// 7. 缺陷 #4 回归（纯合成自包含，CI 永可跑）：
//    - 7a: 脚贴白浪浅滩（raw 深海距 ~190px 且内陆背景有草地）-> 0 次误触发沙滩守护、0 次无故松杆、保持外圈满推前行；
//    - 7b: 安全暖沙滩走廊轻中度偏离（~155px、无草雪）-> 走 S4 连续外圈平滑向海偏航收敛，0 次 release_move 断触；
//    - 7c: 真正误入内陆绿草地 -> 严格拦截并向海拉回（防越界零放宽）；
//    - 7d: 真正误入内陆冷雪地且顶墙卡滞 -> 严格拦截且绝不清零 stall_ticks 掩盖卡死（必定掉头脱困）。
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

namespace {

// 在合成帧上绘制右下角跑步图标（未开启=深灰半透明圆底；开启=外围 360° 亮黄光环 + 外扩散淡波纹）。
void draw_sprint_button_overlay(Image& img, Point center, double scale, bool lit_yellow_ring) {
    const double s = std::max(0.25, scale);
    const int half = static_cast<int>(std::lround(60.0 * s));
    const int x0 = std::max(0, center.x - half);
    const int y0 = std::max(0, center.y - half);
    const int x1 = std::min(img.width(), center.x + half + 1);
    const int y1 = std::min(img.height(), center.y + half + 1);
    for (int y = y0; y < y1; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = x0; x < x1; ++x) {
            const double d = std::hypot(static_cast<double>(x - center.x), static_cast<double>(y - center.y)) / s;
            std::uint8_t* p = row + static_cast<std::size_t>(x) * 3;
            if (d <= 30.0) {
                // 半透明暗灰按钮底盘（未开/已开中央均暗于亮黄环）。
                p[0] = static_cast<std::uint8_t>((static_cast<int>(p[0]) * 6 + 40 * 4) / 10);
                p[1] = static_cast<std::uint8_t>((static_cast<int>(p[1]) * 6 + 52 * 4) / 10);
                p[2] = static_cast<std::uint8_t>((static_cast<int>(p[2]) * 6 + 55 * 4) / 10);
                if (d <= 11.0) {
                    p[0] = 225;
                    p[1] = 236;
                    p[2] = 232; // 中央白色小人剪影
                }
            } else if (lit_yellow_ring && d >= 32.5 && d <= 44.5) {
                // 实机校准明黄光环（H≈30, S≈160, V≈235）。
                p[0] = 68;
                p[1] = 224;
                p[2] = 234;
            } else if (lit_yellow_ring && d > 47.0 && d <= 55.0) {
                // 外扩散淡黄绿光波（弱于主亮环）。
                p[0] = static_cast<std::uint8_t>(std::min(255, static_cast<int>(p[0]) + 10));
                p[1] = static_cast<std::uint8_t>(std::min(255, static_cast<int>(p[1]) + 28));
                p[2] = static_cast<std::uint8_t>(std::min(255, static_cast<int>(p[2]) + 18));
            }
        }
    }
}

Image make_scrolling_patrol_frame(int frame_idx,
                                  const CoordMapper& mapper,
                                  bool has_ocean,
                                  bool sprint_lit) {
    Image img(mapper.frame_width(), mapper.frame_height(), PixelFormat::BGR24, 0);
    const double s = std::max(0.25, mapper.scale());
    const int ocean_end_x = static_cast<int>(std::lround(570.0 * s));
    for (int y = 0; y < img.height(); ++y) {
        std::uint8_t* row = img.row(y);
        const int band = ((y + frame_idx * static_cast<int>(std::lround(26.0 * s))) /
                          std::max(1, static_cast<int>(std::lround(36.0 * s)))) % 2;
        // 棋盘格滚动沙滩纹理：保证 4-DOF 里程计持续观测到真实向后光流而不误判卡死。
        for (int x = 0; x < img.width(); ++x) {
            if (has_ocean && x < ocean_end_x) {
                row[x * 3 + 0] = 192;
                row[x * 3 + 1] = 122;
                row[x * 3 + 2] = 22; // 左侧清晰深蓝海面（距中心 ~70px，贴岸无误触沙滩守护）
            } else if (has_ocean) {
                const int cx_tile = x / std::max(1, static_cast<int>(std::lround(42.0 * s)));
                const int checker = (band ^ (cx_tile & 1));
                row[x * 3 + 0] = static_cast<std::uint8_t>(checker ? 104 : 134);
                row[x * 3 + 1] = static_cast<std::uint8_t>(checker ? 148 : 178);
                row[x * 3 + 2] = static_cast<std::uint8_t>(checker ? 180 : 208); // 滚动棋盘格暖沙滩
            } else {
                row[x * 3 + 0] = 68;
                row[x * 3 + 1] = 148;
                row[x * 3 + 2] = 80; // 无海纯草地（触发丢海/松杆场景）
            }
        }
    }
    draw_sprint_button_overlay(img, mapper.point("sprint_button"), s, sprint_lit);
    return img;
}

} // namespace

// 9. SP-01 验证 detect_is_sprinting 在 720P / 1080P 下精准区分黄色光波正例与各类复杂背景负例（零误检零漏检）。
PETIT_TEST(v10_sp01_detect_is_sprinting_720p_and_1080p_yellow_ring_precision) {
    const std::filesystem::path res_dir(PETIT_REPO_RESOURCE_DIR);
    for (const auto& [w, h, preset_rel] : std::vector<std::tuple<int, int, std::filesystem::path>>{
             {1280, 720, res_dir / "presets" / "default_anchors.json"},
             {1920, 1080, res_dir.parent_path() / "resource_1080p" / "presets" / "default_anchors.json"},
         }) {
        CoordMapper mapper(w, h);
        EXPECT_TRUE(mapper.apply_profile_file(preset_rel).ok());
        const double s = mapper.scale();
        const Point btn = mapper.point("sprint_button");

        // 正例 1：标准锚点开启黄色光波 -> true（720P/1080P 均命中）。
        Image pos(w, h, PixelFormat::BGR24, 0);
        pos.fill_bgr(72, 148, 86);
        draw_sprint_button_overlay(pos, btn, s, true);
        EXPECT_TRUE(detect_is_sprinting(pos.view(), mapper));

        // 正例 2：锚点小幅偏差 (±6px@720p) -> 质心自对齐仍精准命中。
        Image pos_shifted(w, h, PixelFormat::BGR24, 0);
        pos_shifted.fill_bgr(72, 148, 86);
        draw_sprint_button_overlay(
            pos_shifted,
            Point{btn.x + static_cast<int>(std::lround(6.0 * s)),
                  btn.y + static_cast<int>(std::lround(6.0 * s))},
            s,
            true);
        EXPECT_TRUE(detect_is_sprinting(pos_shifted.view(), mapper));

        // 正例 3：未加载锚点预设的默认 CoordMapper (-320,-145) 对实机位置 (-318,-133) 纵偏兼容命中。
        CoordMapper default_mapper(w, h);
        EXPECT_TRUE(detect_is_sprinting(pos.view(), default_mapper));

        // 负例 1：未开启疾跑（暗灰圆底在暖沙滩上） -> false。
        Image neg_sand(w, h, PixelFormat::BGR24, 0);
        neg_sand.fill_bgr(110, 152, 185);
        draw_sprint_button_overlay(neg_sand, btn, s, false);
        EXPECT_FALSE(detect_is_sprinting(neg_sand.view(), mapper));

        // 负例 2：右侧局部亮黄草斑擦边（模拟主世界黄斑背景干扰） -> false。
        Image neg_patch(w, h, PixelFormat::BGR24, 0);
        neg_patch.fill_bgr(68, 142, 76);
        neg_patch.fill_rect_bgr(
            Rect{btn.x + static_cast<int>(std::lround(12.0 * s)),
                 btn.y - static_cast<int>(std::lround(45.0 * s)),
                 static_cast<int>(std::lround(90.0 * s)),
                 static_cast<int>(std::lround(90.0 * s))},
            68, 220, 232);
        draw_sprint_button_overlay(neg_patch, btn, s, false);
        EXPECT_FALSE(detect_is_sprinting(neg_patch.view(), mapper));

        // 负例 3：全屏纯亮黄背景 + 未开启暗灰按钮 -> 外环无亮度/黄色峰值对比度 -> false。
        Image neg_solid_yellow(w, h, PixelFormat::BGR24, 0);
        neg_solid_yellow.fill_bgr(62, 224, 236);
        draw_sprint_button_overlay(neg_solid_yellow, btn, s, false);
        EXPECT_FALSE(detect_is_sprinting(neg_solid_yellow.view(), mapper));

        // 负例 4：实心亮黄圆斑（非空心发光环） -> 内环无对比度 -> false。
        Image neg_filled_blob(w, h, PixelFormat::BGR24, 0);
        neg_filled_blob.fill_bgr(65, 138, 78);
        const int r_blob = static_cast<int>(std::lround(44.0 * s));
        for (int y = std::max(0, btn.y - r_blob); y < std::min(h, btn.y + r_blob + 1); ++y) {
            std::uint8_t* row = neg_filled_blob.row(y);
            for (int x = std::max(0, btn.x - r_blob); x < std::min(w, btn.x + r_blob + 1); ++x) {
                if (std::hypot(static_cast<double>(x - btn.x), static_cast<double>(y - btn.y)) <= r_blob) {
                    row[x * 3 + 0] = 65;
                    row[x * 3 + 1] = 222;
                    row[x * 3 + 2] = 235;
                }
            }
        }
        EXPECT_FALSE(detect_is_sprinting(neg_filled_blob.view(), mapper));

        // Issue #26 回归正例 4：强光亮沙滩 / 白浪背景（outer_l >= 180）下明黄光环仍通过色度跃升通道稳定检出。
        Image pos_bright_sand(w, h, PixelFormat::BGR24, 0);
        pos_bright_sand.fill_bgr(195, 225, 240);
        draw_sprint_button_overlay(pos_bright_sand, btn, s, true);
        EXPECT_TRUE(detect_is_sprinting(pos_bright_sand.view(), mapper));

        Image neg_bright_sand(w, h, PixelFormat::BGR24, 0);
        neg_bright_sand.fill_bgr(195, 225, 240);
        draw_sprint_button_overlay(neg_bright_sand, btn, s, false);
        EXPECT_FALSE(detect_is_sprinting(neg_bright_sand.view(), mapper));

        // Issue #26 回归正例 5：黄昏/夜间偏暗光环（V=145 < 旧硬编码 165）仍通过零色值相对环检测命中。
        Image pos_dusk(w, h, PixelFormat::BGR24, 0);
        pos_dusk.fill_bgr(42, 46, 54);
        const int half_d = static_cast<int>(std::lround(60.0 * s));
        for (int y = std::max(0, btn.y - half_d); y < std::min(h, btn.y + half_d + 1); ++y) {
            std::uint8_t* row = pos_dusk.row(y);
            for (int x = std::max(0, btn.x - half_d); x < std::min(w, btn.x + half_d + 1); ++x) {
                const double d = std::hypot(static_cast<double>(x - btn.x), static_cast<double>(y - btn.y)) / s;
                if (d <= 30.0) {
                    row[x * 3 + 0] = 32;
                    row[x * 3 + 1] = 34;
                    row[x * 3 + 2] = 36;
                } else if (d >= 34.0 && d <= 45.0) {
                    row[x * 3 + 0] = 52;
                    row[x * 3 + 1] = 132;
                    row[x * 3 + 2] = 145;
                }
            }
        }
        EXPECT_TRUE(detect_is_sprinting(pos_dusk.view(), mapper));
    }

    // 若本地留存实机 720P/1080P 脱敏截图，顺带执行离线零回归核验（无 artifacts 的干净 CI 自动跳过）。
    const std::filesystem::path repo_root = res_dir.parent_path().parent_path();
    const std::filesystem::path live_root = repo_root / "artifacts" / "Next-Live-20261213";
    struct LiveCheck {
        std::filesystem::path rel;
        std::filesystem::path preset;
        bool expected;
    };
    const std::vector<LiveCheck> live_checks = {
        {live_root / "720p" / "720p_patrol_t40_masked.png", res_dir / "presets" / "default_anchors.json", true},
        {live_root / "720p" / "720p_after_startapp_masked.png", res_dir / "presets" / "default_anchors.json", false},
        {live_root / "retest-4cbb220" / "720p" / "rt720_patrol_t135_masked.png",
         res_dir / "presets" / "default_anchors.json", false},
        {live_root / "retest-4cbb220" / "1080p" / "rt1080_patrol_t45_masked.png",
         res_dir.parent_path() / "resource_1080p" / "presets" / "default_anchors.json", true},
        {live_root / "retest-4cbb220" / "1080p" / "rt1080_patrol_t75_masked.png",
         res_dir.parent_path() / "resource_1080p" / "presets" / "default_anchors.json", false},
    };
    for (const auto& lc : live_checks) {
        if (!std::filesystem::is_regular_file(lc.rel)) continue;
        auto loaded = load_png_file(lc.rel);
        EXPECT_TRUE(loaded.ok() && !loaded.value.empty());
        CoordMapper live_mapper(loaded.value.width(), loaded.value.height());
        EXPECT_TRUE(live_mapper.apply_profile_file(lc.preset).ok());
        EXPECT_EQ(detect_is_sprinting(loaded.value.view(), live_mapper), lc.expected);
    }
}

// 10. SP-01 持续疾跑闭环状态机全生命周期回归测试：
//     - 子测 A：continuous_sprint=false 全程 0 次点击 sprint_button；
//     - 子测 B：continuous_sprint=true 满推拉满无黄光 -> 触发 1 次副触点点击（期间左指不断触且外圈 >=96%）；
//               黄光出现后连续多帧 (>5s) 0 次重复误关；中途松杆且黄光灭再重新拉满 -> 自动重开 1 次后保持 0 误关；
//     - 子测 C：VirtualJoystick 掉出外圈/松杆代次追踪验证。
PETIT_TEST(v10_sp01_continuous_sprint_state_machine_full_lifecycle) {
    const std::filesystem::path res_dir(PETIT_REPO_RESOURCE_DIR);
    const std::filesystem::path preset_720 = res_dir / "presets" / "default_anchors.json";

    auto is_sprint_tap_event = [](const TouchEvent& ev, Point sprint_pt) {
        const bool is_tap = (ev.kind == "down" || ev.kind == "click");
        const bool near_btn = std::hypot(static_cast<double>(ev.x - sprint_pt.x),
                                         static_cast<double>(ev.y - sprint_pt.y)) <= 16.0;
        return is_tap && (ev.contact == VirtualJoystick::kActionContact || near_btn);
    };

    // 子测 A：continuous_sprint=false 全程 0 次点击 sprint_button。
    {
        RecordingClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());
        AlwaysIdleHudProbe hud;

        class OffFrameSource final : public IFrameSource {
        public:
            explicit OffFrameSource(const CoordMapper& m) : mapper_(m) {}
            Result<Image> capture() override {
                const int idx = static_cast<int>(calls_++);
                return Result<Image>::success(make_scrolling_patrol_frame(idx, mapper_, true, false));
            }
            std::size_t calls() const { return calls_; }

        private:
            const CoordMapper& mapper_;
            std::size_t calls_ = 0;
        };
        OffFrameSource frames(mapper);
        std::vector<std::string> logs;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
        ctx.is_stopping = [&]() { return frames.calls() >= 36u; };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_TRUE(frames.calls() >= 25u);
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);

        const Point sp = mapper.point("sprint_button");
        int sprint_taps = 0;
        bool saw_move_push = false;
        for (const auto& ev : backend.events) {
            if (is_sprint_tap_event(ev, sp)) ++sprint_taps;
            if (ev.contact == VirtualJoystick::kMoveContact && ev.kind == "move") saw_move_push = true;
        }
        EXPECT_TRUE(saw_move_push);
        EXPECT_EQ(sprint_taps, 0);
    }

    // 子测 B：continuous_sprint=true 完整闭环（首开 -> 持续黄光零误关 -> 中途松杆灭灯重拉满自动重开 -> 再次稳态零误关）。
    {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());
        const Point sprint_pt = mapper.point("sprint_button");
        const Point joy_center = mapper.point("joystick_center");
        const double outer_r = VirtualJoystick::kDefaultRadius720 * mapper.scale();

        struct SimState {
            bool move_down = false;
            Point last_move_pt{};
            bool yellow_lit = false;
            int sprint_taps = 0;
            int move_ups_before_first_tap = 0;
            int move_ups_after_first_tap = 0;
            bool move_held_during_all_taps = true;
            double min_outer_ratio_at_tap = 2.0;
            double first_tap_t = -1.0;
            double second_tap_t = -1.0;
            bool injected_drop_phase = false;
            int drop_frames_left = 0;
        } sim;

        class ReactiveTouchBackend final : public ITouchBackend {
        public:
            ReactiveTouchBackend(SimState& s, const RecordingClock& clk, Point sp, Point jc, double orad)
                : sim_(s), clock_(clk), sprint_pt_(sp), joy_center_(jc), outer_r_(orad) {}

            bool click(int x, int y, int contact, int) override {
                events.push_back({"click", contact, x, y, x, y});
                handle_tap(contact, x, y);
                return true;
            }
            bool swipe(int x1, int y1, int x2, int y2, int, int contact, int) override {
                events.push_back({"swipe", contact, x1, y1, x2, y2});
                return true;
            }
            bool touch_down(int contact, int x, int y, int) override {
                events.push_back({"down", contact, x, y, x, y});
                if (contact == VirtualJoystick::kMoveContact) {
                    sim_.move_down = true;
                    sim_.last_move_pt = {x, y};
                } else {
                    handle_tap(contact, x, y);
                }
                return true;
            }
            bool touch_move(int contact, int x, int y, int) override {
                events.push_back({"move", contact, x, y, x, y});
                if (contact == VirtualJoystick::kMoveContact) {
                    sim_.last_move_pt = {x, y};
                }
                return true;
            }
            bool touch_up(int contact) override {
                events.push_back({"up", contact, 0, 0, 0, 0});
                if (contact == VirtualJoystick::kMoveContact && sim_.move_down) {
                    sim_.move_down = false;
                    // 游戏规则：摇杆松开下来后疾跑自动熄灭。
                    sim_.yellow_lit = false;
                    if (sim_.sprint_taps == 0) {
                        ++sim_.move_ups_before_first_tap;
                    } else {
                        ++sim_.move_ups_after_first_tap;
                    }
                }
                return true;
            }

            std::vector<TouchEvent> events;

        private:
            void handle_tap(int contact, int x, int y) {
                const bool near_sp = std::hypot(static_cast<double>(x - sprint_pt_.x),
                                                static_cast<double>(y - sprint_pt_.y)) <= 16.0;
                if (contact == VirtualJoystick::kActionContact && near_sp) {
                    ++sim_.sprint_taps;
                    if (sim_.sprint_taps == 1) sim_.first_tap_t = clock_.now_s();
                    if (sim_.sprint_taps == 2) sim_.second_tap_t = clock_.now_s();
                    if (!sim_.move_down) {
                        sim_.move_held_during_all_taps = false;
                    } else {
                        const double r = std::hypot(static_cast<double>(sim_.last_move_pt.x - joy_center_.x),
                                                    static_cast<double>(sim_.last_move_pt.y - joy_center_.y));
                        sim_.min_outer_ratio_at_tap = std::min(sim_.min_outer_ratio_at_tap, r / outer_r_);
                    }
                    // 模拟手游真实开关语义：满推按一次开黄光，再误点一次会熄灭！
                    sim_.yellow_lit = !sim_.yellow_lit;
                }
            }

            SimState& sim_;
            const RecordingClock& clock_;
            Point sprint_pt_;
            Point joy_center_;
            double outer_r_;
        };

        class ReactiveFrameSource final : public IFrameSource {
        public:
            ReactiveFrameSource(const CoordMapper& m, const RecordingClock& clk, SimState& s)
                : mapper_(m), clock_(clk), sim_(s) {}

            Result<Image> capture() override {
                const int idx = static_cast<int>(calls_++);
                // 第 1 次开启疾跑并稳定保持 >= 4.2s（跨越多次原 2.8s 盲点周期）后，
                // 喂 7 帧无海画面（超过多指 lost_peek 保活窗口 soft_keep_max_streak=5）触发松杆（release_move），
                // 随后恢复正常海岸帧检验自动重开。
                if (!sim_.injected_drop_phase && sim_.sprint_taps == 1 && sim_.first_tap_t > 0.0 &&
                    (clock_.now_s() - sim_.first_tap_t) >= 4.2) {
                    sim_.injected_drop_phase = true;
                    sim_.drop_frames_left = 7;
                }
                bool has_ocean = true;
                if (sim_.drop_frames_left > 0) {
                    --sim_.drop_frames_left;
                    has_ocean = false;
                }
                return Result<Image>::success(
                    make_scrolling_patrol_frame(idx, mapper_, has_ocean, sim_.yellow_lit));
            }
            std::size_t calls() const { return calls_; }

        private:
            const CoordMapper& mapper_;
            const RecordingClock& clock_;
            SimState& sim_;
            std::size_t calls_ = 0;
        };

        ReactiveTouchBackend backend(sim, clock, sprint_pt, joy_center, outer_r);
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        ReactiveFrameSource frames(mapper, clock, sim);
        std::vector<std::string> logs;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
        // 等待完成：第 1 次开 -> 4.2s 稳定 0 误关 -> 丢海松杆 -> 重拉满第 2 次开 -> 再稳跑 3.2s 0 误关。
        ctx.is_stopping = [&]() {
            if (frames.calls() >= 220u) return true;
            return sim.sprint_taps >= 2 && sim.second_tap_t > 0.0 &&
                   (clock.now_s() - sim.second_tap_t) >= 3.2;
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0,"pier_tuning":{"pure_yaw_steer_enabled":false}})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        // 核心断言：
        // 1) 全程精确点击 2 次 sprint_button（首开 1 次 + 松杆重拉满重开 1 次），亮黄光期间 0 次重复误关；
        // 2) 每次点击 sprint_button 时左指均持续按住不断触，且处于外圈满推 (>=96%)；
        // 3) 中途确实触发过松杆事件，且第 2 次开启后黄光依然保持点亮（未被再次双击误关）。
        EXPECT_EQ(sim.sprint_taps, 2);
        EXPECT_TRUE(sim.injected_drop_phase);
        EXPECT_TRUE(sim.move_ups_after_first_tap >= 1);
        EXPECT_TRUE(sim.move_held_during_all_taps);
        EXPECT_TRUE(sim.min_outer_ratio_at_tap >= 0.96);
        EXPECT_TRUE(sim.second_tap_t > sim.first_tap_t + 4.2);
    }

    // 子测 C：VirtualJoystick 外圈满推持杆、多指点击不中断与掉回内圈/松杆重武装代次追踪。
    {
        RecordingClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VirtualJoystick stick(touch, mapper, clock);

        EXPECT_FALSE(stick.is_move_held());
        EXPECT_FALSE(stick.is_move_outer_ring_held(0.96));
        EXPECT_TRUE(stick.move_full_outer_since_s() < 0.0);

        CruiseControlOptions opts{};
        opts.enforce_outer_ring = true;
        opts.min_outer_ratio = 0.96;
        EXPECT_TRUE(stick.drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0, opts));
        EXPECT_TRUE(stick.is_move_held());
        EXPECT_TRUE(stick.is_move_outer_ring_held(0.96));
        const std::uint64_t gen1 = stick.move_hold_generation();
        const double since1 = stick.move_full_outer_since_s();
        EXPECT_TRUE(gen1 >= 1u);
        EXPECT_TRUE(since1 >= 100.0);

        // 多指副触点点击 sprint_button 绝不中断左指持杆或刷新满推起始时间。
        clock.advance(0.40);
        EXPECT_TRUE(stick.tap_slot("sprint_button", 0.04, true));
        EXPECT_TRUE(stick.is_move_outer_ring_held(0.96));
        EXPECT_EQ(stick.move_hold_generation(), gen1);
        EXPECT_EQ(stick.move_full_outer_since_s(), since1);

        // 摇杆掉回内圈（mag=0.50）立即失活满推并递增代次；再推满重新计时。
        clock.advance(0.20);
        EXPECT_TRUE(stick.push(-VirtualJoystick::kPi * 0.5, 0.50));
        EXPECT_TRUE(stick.is_move_held());
        EXPECT_FALSE(stick.is_move_outer_ring_held(0.96));
        EXPECT_TRUE(stick.move_full_outer_since_s() < 0.0);
        const std::uint64_t gen_drop = stick.move_hold_generation();
        EXPECT_TRUE(gen_drop > gen1);

        clock.advance(0.25);
        EXPECT_TRUE(stick.drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0, opts));
        EXPECT_TRUE(stick.is_move_outer_ring_held(0.96));
        EXPECT_TRUE(stick.move_full_outer_since_s() > since1 + 0.50);

        // 显式 release_move 释放左指并再次递增代次。
        const std::uint64_t gen_before_rel = stick.move_hold_generation();
        stick.release_move(TouchReleaseReason::SharpTurn);
        EXPECT_FALSE(stick.is_move_held());
        EXPECT_FALSE(stick.is_move_outer_ring_held(0.96));
        EXPECT_TRUE(stick.move_hold_generation() > gen_before_rel);
        EXPECT_EQ(touch.active_count(), 0);
    }
}

// 11. 阶段 G 缺陷 A 回归：持续疾跑高移速下，木码头深内陆绕桥遇草地边界立即早停、控速降幅不冲入纵深、
//     可靠向海回退且严守 0 踩码头 / 0 抛竿 / 0 开图，同时保留常规宽沙滩绕码头有效性。
// 12. 阶段 G 缺陷 B 回归：scan_360_in_place 面对「下方草地 + 中上大片暖沙滩 + 顶部地平线远海 (y∈[12%,34%])」
//     能精准锁定大海方向并压回俯视走回海岸，同时纯蓝天（浅/中/深蓝天 + 草地/雪地/纯天/无海沙滩）0 误报；
//     若本地留存 stage-g-720p_t0256s/t0306s/t0288s/t0342s 脱敏截图，追加真实 coastal_seg.onnx 离线回放核验。
PETIT_TEST(v10_stage_g_horizon_scan_ocean_sand_lock_and_zero_sky_false_positive) {
    CoordMapper mapper(1280, 720);

    // 12a. 白盒验证 detail::evaluate_horizon_coast_candidate 正负例矩阵（不依赖本地 artifacts）。
    {
        // 正例 1：下方草地 + 中上暖沙滩 + 顶部地平线远海 y∈[12%, 34%] + 顶部浅蓝天 y∈[0%, 12%]。
        Image pos_mid(1280, 720, PixelFormat::BGR24, 0);
        pos_mid.fill_bgr(45, 165, 55);
        pos_mid.fill_rect_bgr({0, 0, 1280, 86}, 230, 228, 198);
        pos_mid.fill_rect_bgr({0, 86, 1280, 158}, 205, 165, 75);
        pos_mid.fill_rect_bgr({0, 244, 1280, 170}, 125, 185, 225);
        const CoastalSceneSegment sc_pos = segment_coastal_scene(pos_mid.view(), nullptr, &mapper, false);
        const auto hc_pos = detail::evaluate_horizon_coast_candidate(pos_mid.view(), sc_pos, &mapper);
        EXPECT_TRUE(hc_pos.has_horizon_ocean);
        EXPECT_TRUE(hc_pos.supported_ocean_cols >= 0.80);
        EXPECT_TRUE(hc_pos.score >= 0.45);

        // 正例 2：极顶部雾化远海条带 y∈[6%, 12%] + 紧邻宽暖沙滩 y∈[12%, 30%] + 下方草地（贴近实机 t0306s）。
        Image pos_top(1280, 720, PixelFormat::BGR24, 0);
        pos_top.fill_bgr(45, 165, 55);
        pos_top.fill_rect_bgr({0, 0, 1280, 44}, 229, 229, 196);
        pos_top.fill_rect_bgr({0, 44, 1280, 44}, 215, 206, 140);
        pos_top.fill_rect_bgr({0, 88, 1280, 130}, 135, 188, 224);
        const CoastalSceneSegment sc_top = segment_coastal_scene(pos_top.view(), nullptr, &mapper, false);
        const auto hc_top = detail::evaluate_horizon_coast_candidate(pos_top.view(), sc_top, &mapper);
        EXPECT_TRUE(hc_top.has_horizon_ocean);
        EXPECT_TRUE(hc_top.score >= 0.20);

        // 负例 1：高亮度浅天蓝 + 绿草地（对应既有 7b 天空过滤用例）。
        Image neg_light_sky(1280, 720, PixelFormat::BGR24, 0);
        neg_light_sky.fill_bgr(45, 165, 55);
        neg_light_sky.fill_rect_bgr({0, 0, 1280, 328}, 240, 225, 195);
        const auto hc_neg1 = detail::evaluate_horizon_coast_candidate(
            neg_light_sky.view(), segment_coastal_scene(neg_light_sky.view(), nullptr, &mapper, false), &mapper);
        EXPECT_FALSE(hc_neg1.has_horizon_ocean);
        EXPECT_FALSE(hc_neg1.has_open_beach_band);
        EXPECT_NEAR(hc_neg1.score, 0.0, 1e-9);

        // 负例 2：高饱和深蓝纯天空 + 绿草地（无暖沙滩支撑，0 误报）。
        Image neg_deep_sky(1280, 720, PixelFormat::BGR24, 0);
        neg_deep_sky.fill_bgr(45, 165, 55);
        neg_deep_sky.fill_rect_bgr({0, 0, 1280, 260}, 215, 155, 65);
        const auto hc_neg2 = detail::evaluate_horizon_coast_candidate(
            neg_deep_sky.view(), segment_coastal_scene(neg_deep_sky.view(), nullptr, &mapper, false), &mapper);
        EXPECT_FALSE(hc_neg2.has_horizon_ocean);
        EXPECT_FALSE(hc_neg2.has_open_beach_band);
        EXPECT_NEAR(hc_neg2.score, 0.0, 1e-9);

        // 负例 3：纯蓝天 + 冬季雪地（无暖沙滩，0 误报）。
        Image neg_sky_snow(1280, 720, PixelFormat::BGR24, 0);
        neg_sky_snow.fill_bgr(235, 232, 228);
        neg_sky_snow.fill_rect_bgr({0, 0, 1280, 260}, 220, 165, 80);
        const auto hc_neg3 = detail::evaluate_horizon_coast_candidate(
            neg_sky_snow.view(), segment_coastal_scene(neg_sky_snow.view(), nullptr, &mapper, false), &mapper);
        EXPECT_FALSE(hc_neg3.has_horizon_ocean);
        EXPECT_FALSE(hc_neg3.has_open_beach_band);
        EXPECT_NEAR(hc_neg3.score, 0.0, 1e-9);

        // 负例 4：纯淡蓝天紧贴暖沙滩但无远海条带（必须 0 误判为远海）。
        Image neg_pale_sky_sand(1280, 720, PixelFormat::BGR24, 0);
        neg_pale_sky_sand.fill_bgr(140, 190, 222);
        neg_pale_sky_sand.fill_rect_bgr({0, 0, 1280, 220}, 235, 228, 198);
        const auto hc_neg4 = detail::evaluate_horizon_coast_candidate(
            neg_pale_sky_sand.view(), segment_coastal_scene(neg_pale_sky_sand.view(), nullptr, &mapper, false), &mapper);
        EXPECT_FALSE(hc_neg4.has_horizon_ocean);
        EXPECT_NEAR(hc_neg4.score, 0.0, 1e-9);

        // 负例 5：全屏仰天纯蓝天。
        Image neg_pure_sky(1280, 720, PixelFormat::BGR24, 0);
        neg_pure_sky.fill_bgr(225, 175, 95);
        const auto hc_neg5 = detail::evaluate_horizon_coast_candidate(
            neg_pure_sky.view(), segment_coastal_scene(neg_pure_sky.view(), nullptr, &mapper, false), &mapper);
        EXPECT_FALSE(hc_neg5.has_horizon_ocean);
        EXPECT_FALSE(hc_neg5.has_open_beach_band);
        EXPECT_NEAR(hc_neg5.score, 0.0, 1e-9);
    }

    // 12b. 端到端平视扫描回归：身处草地纵深，仅 yaw∈[560, 760] 处可见顶部 y∈[12%,34%] 远海 + 中上暖沙滩，
    //      其余所有方向皆为纯蓝天 + 绿草地；验证零天空误锁、精准锁定大海朝向并压回俯视走回真实海岸！
    {
        struct HorizonSim {
            double cam_yaw_px = 0.0;
            double cam_pitch_px = 0.0;
            bool cam_down = false;
            int cam_last_x = 0;
            int cam_last_y = 0;
            bool move_down = false;
            int fwd_steps_toward_ocean = 0;
            bool walked_on_wrong_sky_heading = false;
            bool saw_recovered_coast = false;
            int frames = 0;
        } sim;

        RecordingClock clock;
        const Point joy_center = mapper.point("joystick_center");

        class HorizonTouchBackend final : public ITouchBackend {
        public:
            HorizonTouchBackend(HorizonSim& s, Point jc) : sim_(s), jc_(jc) {}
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
                if (contact == 1) {
                    sim_.cam_down = true;
                    sim_.cam_last_x = x;
                    sim_.cam_last_y = y;
                } else if (contact == 0) {
                    sim_.move_down = true;
                    check_walk(x, y);
                }
                return true;
            }
            bool touch_move(int contact, int x, int y, int) override {
                events.push_back({"move", contact, x, y, x, y});
                if (contact == 1 && sim_.cam_down) {
                    sim_.cam_yaw_px += static_cast<double>(x - sim_.cam_last_x);
                    sim_.cam_pitch_px = std::min(0.0, sim_.cam_pitch_px + static_cast<double>(y - sim_.cam_last_y));
                    sim_.cam_last_x = x;
                    sim_.cam_last_y = y;
                } else if (contact == 0) {
                    sim_.move_down = true;
                    check_walk(x, y);
                }
                return true;
            }
            bool touch_up(int contact) override {
                events.push_back({"up", contact, 0, 0, 0, 0});
                if (contact == 1) sim_.cam_down = false;
                if (contact == 0) sim_.move_down = false;
                return true;
            }
            std::vector<TouchEvent> events;

        private:
            static double norm_yaw(double yaw) {
                double m = std::fmod(yaw, 3440.0);
                if (m < 0.0) m += 3440.0;
                return m;
            }
            void check_walk(int x, int y) {
                const double dy = static_cast<double>(y - jc_.y);
                const double dx = static_cast<double>(x - jc_.x);
                if (dy < -15.0 && std::abs(dy) >= std::abs(dx)) {
                    const double ym = norm_yaw(sim_.cam_yaw_px);
                    // 只有锁定在真实大海方向（容忍小幅居中微调）才算向海推进；若在纯蓝天方向直行立即记错！
                    if (ym >= 480.0 && ym <= 840.0) {
                        ++sim_.fwd_steps_toward_ocean;
                    } else if (!sim_.saw_recovered_coast) {
                        sim_.walked_on_wrong_sky_heading = true;
                    }
                }
            }
            HorizonSim& sim_;
            Point jc_;
        };

        bool stop_flag = false;
        class HorizonFrameSource final : public IFrameSource {
        public:
            HorizonFrameSource(HorizonSim& s, bool& stop) : sim_(s), stop_(stop) {}
            Result<Image> capture() override {
                ++sim_.frames;
                if (sim_.frames >= 220) stop_ = true;

                // 压回俯视并持续朝锁定大海方向直行 >= 2 步后，走出草地穿过沙滩到达真实海岸。
                if (sim_.fwd_steps_toward_ocean >= 2 && sim_.cam_pitch_px >= -40.0) {
                    sim_.saw_recovered_coast = true;
                    if (sim_.fwd_steps_toward_ocean >= 4) stop_ = true;
                    Image coast(320, 180, PixelFormat::BGR24, 0);
                    coast.fill_bgr(145, 188, 218);
                    coast.fill_rect_bgr({0, 0, 125, 180}, 195, 125, 18); // 左侧深蓝海面
                    return Result<Image>::success(std::move(coast));
                }

                if (sim_.fwd_steps_toward_ocean == 1 && sim_.cam_pitch_px >= -40.0) {
                    // 中途已走出草地踏上宽沙滩（验证分段进展推进继续走向海边）。
                    Image sand(320, 180, PixelFormat::BGR24, 0);
                    sand.fill_bgr(145, 188, 218);
                    return Result<Image>::success(std::move(sand));
                }

                Image img(320, 180, PixelFormat::BGR24, 0);
                img.fill_bgr(45, 165, 55); // 默认绿草地
                if (sim_.cam_pitch_px <= -150.0) {
                    double ym = std::fmod(sim_.cam_yaw_px, 3440.0);
                    if (ym < 0.0) ym += 3440.0;
                    if (ym >= 560.0 && ym <= 760.0) {
                        // 正对大海朝向：顶部浅蓝天 y∈[0,12%] + 地平线远海 y∈[12%,34%] + 暖沙滩 y∈[34%,58%] + 下方绿草。
                        img.fill_rect_bgr({0, 0, 320, 22}, 230, 228, 198);
                        img.fill_rect_bgr({0, 22, 320, 39}, 205, 165, 75);
                        img.fill_rect_bgr({0, 61, 320, 44}, 125, 185, 225);
                    } else {
                        // 其余全向：交替纯浅天蓝与深蓝天 + 绿草地（绝不可误锁！）。
                        if ((sim_.frames % 2) == 0) {
                            img.fill_rect_bgr({0, 0, 320, 76}, 240, 225, 195);
                        } else {
                            img.fill_rect_bgr({0, 0, 320, 66}, 215, 155, 65);
                        }
                    }
                }
                return Result<Image>::success(std::move(img));
            }

        private:
            HorizonSim& sim_;
            bool& stop_;
        };

        HorizonTouchBackend backend(sim, joy_center);
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        HorizonFrameSource frames(sim, stop_flag);
        std::vector<std::string> logs;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
        ctx.is_stopping = [&]() { return stop_flag; };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");

        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_FALSE(sim.walked_on_wrong_sky_heading);
        EXPECT_TRUE(sim.saw_recovered_coast);
        for (const auto& l : logs) {
            EXPECT_EQ(l.find("启用地图寻路返回海边"), std::string::npos);
        }
        for (const auto& ev : backend.events) {
            if (ev.kind == "click" || ev.kind == "down") {
                EXPECT_FALSE(ev.x >= 1060 && ev.y <= 180);
            }
        }
    }

    // 12c. 可选本地真实 coastal_seg.onnx 实机脱敏截图离线回放验证（无 artifacts 时自动跳过，不影响干净 CI）。
    const std::filesystem::path res_dir(PETIT_REPO_RESOURCE_DIR);
    const std::filesystem::path seg_model = res_dir / "model" / "coastal" / "coastal_seg.onnx";
    const std::filesystem::path repo_root = res_dir.parent_path().parent_path();
    const std::filesystem::path stage_g_frames =
        repo_root / "artifacts" / "Next-Live-20261213" / "stage-g-720p" / "frames";
    const std::filesystem::path t0256_path = stage_g_frames / "stage-g-720p_t0256s_masked.png";
    const std::filesystem::path t0306_path = stage_g_frames / "stage-g-720p_t0306s_masked.png";
    const std::filesystem::path t0288_path = stage_g_frames / "stage-g-720p_t0288s_masked.png";
    const std::filesystem::path t0342_path = stage_g_frames / "stage-g-720p_t0342s_masked.png";
    if (std::filesystem::is_regular_file(seg_model) && OrtRuntime::instance().available() &&
        std::filesystem::is_regular_file(t0256_path) && std::filesystem::is_regular_file(t0306_path)) {
        CoastalAiBundle ai_bundle;
        std::string err;
        EXPECT_TRUE(ai_bundle.segmenter.load(seg_model, 2, &err));
        EXPECT_TRUE(ai_bundle.segmenter.ready());

        auto img256 = load_png_file(t0256_path);
        auto img306 = load_png_file(t0306_path);
        EXPECT_TRUE(img256.ok() && !img256.value.empty());
        EXPECT_TRUE(img306.ok() && !img306.value.empty());

        const auto sc256 = segment_coastal_scene(img256.value.view(), &ai_bundle.segmenter, &mapper, true);
        const auto hc256 = detail::evaluate_horizon_coast_candidate(img256.value.view(), sc256, &mapper);
        EXPECT_TRUE(sc256.used_coastal_seg_onnx);
        EXPECT_TRUE(hc256.has_horizon_ocean);
        EXPECT_TRUE(hc256.ocean_center_x_norm < 0.45); // 自动偏向左侧开阔沙滩避开中间果树

        const auto sc306 = segment_coastal_scene(img306.value.view(), &ai_bundle.segmenter, &mapper, true);
        const auto hc306 = detail::evaluate_horizon_coast_candidate(img306.value.view(), sc306, &mapper);
        EXPECT_TRUE(sc306.used_coastal_seg_onnx);
        EXPECT_TRUE(hc306.has_horizon_ocean);
        EXPECT_TRUE(hc306.score >= hc256.score); // 正对开阔大海与沙滩的 t0306s 得分更高

        if (std::filesystem::is_regular_file(t0288_path)) {
            auto img288 = load_png_file(t0288_path);
            EXPECT_TRUE(img288.ok() && !img288.value.empty());
            const auto sc288 = segment_coastal_scene(img288.value.view(), &ai_bundle.segmenter, &mapper, true);
            const auto hc288 = detail::evaluate_horizon_coast_candidate(img288.value.view(), sc288, &mapper);
            EXPECT_FALSE(hc288.has_horizon_ocean);
            EXPECT_FALSE(hc288.has_open_beach_band);
        }
        if (std::filesystem::is_regular_file(t0342_path)) {
            auto img342 = load_png_file(t0342_path);
            EXPECT_TRUE(img342.ok() && !img342.value.empty());
            const auto sc342 = segment_coastal_scene(img342.value.view(), &ai_bundle.segmenter, &mapper, true);
            const auto hc342 = detail::evaluate_horizon_coast_candidate(img342.value.view(), sc342, &mapper);
            EXPECT_FALSE(hc342.has_horizon_ocean);
            EXPECT_FALSE(hc342.has_open_beach_band);
        }
    }
}

// 13. 木栈桥左右镜像对称回归：同一合成木栈桥场景严格水平镜像翻转，
//     覆盖 OceanSide::Left vs Right、左->右 vs 右->左、2D 轮廓 / 障碍分析 / S3 跟踪器 /
//     微切片运行器 / 主循环实机绕桥（含真实非对称移动 HUD 遮罩），双侧均精准绕桥且 0 踩桥 0 扎草地。
// 14. 疾跑点按三指防断触与原地零位移 <=4.5s 自愈回归：
//     - 子测 A：contact 0 + contact 1 持握期间调用 tap_slot("sprint_button") 必须先释放 contact 1，
//       全程并发手指 <= 2（0 次 0+1+2 三指并发），且 contact 0 保持满推不断触并补发保活 MOVE；
//     - 子测 B：同 gen 连续 2 次点按疾跑仍 vis_spr=0 时必须停止盲点并主动松杆校准重按自愈（绝不连点 3~7 次）；
//     - 子测 C：关闭疾跑下左摇杆静默断触原地零推进，必须在 <= 4.5s（远低于 10s A.4 红线）内自动重按自愈。
// 15. R4 根因 A 纯合成离线回归：绿松石海葵浅滩 vs 真内陆草地/隔沙草坪/雪地 + 严格左右水平镜像对称。
PETIT_TEST(v10_r4_anemone_tidal_flat_vs_inland_grass_and_lr_symmetry) {
    CoordMapper mapper(1280, 720);
    auto flip_h = [](const ImageView& src) {
        Image out(src.width(), src.height(), PixelFormat::BGR24, 0);
        for (int y = 0; y < src.height(); ++y) {
            const std::uint8_t* sr = src.row(y);
            std::uint8_t* dr = out.row(y);
            for (int x = 0; x < src.width(); ++x) {
                const int rx = src.width() - 1 - x;
                dr[rx * 3 + 0] = sr[x * 3 + 0];
                dr[rx * 3 + 1] = sr[x * 3 + 1];
                dr[rx * 3 + 2] = sr[x * 3 + 2];
            }
        }
        return out;
    };

    // 子测 A：连通深海 -> 绿松石浅水 -> 冷翡翠藻带 -> 橙点海葵浅滩（L/R 严格镜像对称，均识别为浅滩且不触发内陆早停）。
    {
        Image flat_l(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = flat_l.row(y);
            for (int x = 0; x < 1280; ++x) {
                std::uint8_t b = 74, g = 170, r = 84; // 连续亮翠绿海藻浅滩主体
                if (x < 220) {
                    b = 192; g = 124; r = 20;         // 深海蓝
                } else if (x < 500) {
                    b = 165; g = 186; r = 46;         // 绿松石浅水带（H≈86, B-R>110, G-R>130）
                } else if (x < 680) {
                    b = 112; g = 178; r = 62;         // 冷翡翠藻类过渡带（H≈72, B-R=50）
                }
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = r;
            }
        }
        // 在海葵浅滩区点缀橙色海葵斑点，复现实拍浅滩观感。
        for (int gy = 180; gy <= 620; gy += 90) {
            for (int gx = 540; gx <= 1140; gx += 120) {
                flat_l.fill_rect_bgr({gx, gy, 18, 18}, 52, 134, 218);
            }
        }
        const Image flat_r = flip_h(flat_l.view());

        const CoastalSceneSegment sc_l = segment_coastal_scene(flat_l.view(), nullptr, &mapper, true);
        const CoastalSceneSegment sc_r = segment_coastal_scene(flat_r.view(), nullptr, &mapper, true);

        EXPECT_TRUE(sc_l.on_tidal_flat);
        EXPECT_TRUE(sc_r.on_tidal_flat);
        EXPECT_TRUE(sc_l.tidal_ratio >= 0.45);
        EXPECT_TRUE(sc_r.tidal_ratio >= 0.45);
        EXPECT_TRUE(std::abs(sc_l.tidal_ratio - sc_r.tidal_ratio) <= 0.12);
        EXPECT_TRUE(sc_l.inland_grass_ratio < 0.25);
        EXPECT_TRUE(sc_r.inland_grass_ratio < 0.25);
        EXPECT_FALSE(detail::should_abort_inland_bypass_for_terrain(flat_l.view(), sc_l, 0.08, true));
        EXPECT_FALSE(detail::should_abort_inland_bypass_for_terrain(flat_r.view(), sc_r, 0.08, true));
        EXPECT_FALSE(coastal::is_inland_boundary_exceeded(sc_l, 0.08, 0.0));
        EXPECT_FALSE(coastal::is_inland_boundary_exceeded(sc_r, 0.08, 0.0));
    }

    // 子测 B1：真实内陆果树草坪（无海面）必须 0 误豁免，L/R 均严格早停拦截。
    {
        Image grass_l(1280, 720, PixelFormat::BGR24, 0);
        grass_l.fill_bgr(48, 152, 62);
        grass_l.fill_rect_bgr({180, 140, 260, 180}, 36, 128, 44);   // 树冠暗绿
        grass_l.fill_rect_bgr({620, 380, 120, 90}, 110, 215, 240);  // 地面花纹
        const Image grass_r = flip_h(grass_l.view());

        const CoastalSceneSegment sc_l = segment_coastal_scene(grass_l.view(), nullptr, &mapper, true);
        const CoastalSceneSegment sc_r = segment_coastal_scene(grass_r.view(), nullptr, &mapper, true);

        EXPECT_FALSE(sc_l.on_tidal_flat);
        EXPECT_FALSE(sc_r.on_tidal_flat);
        EXPECT_TRUE(sc_l.tidal_ratio < 0.02);
        EXPECT_TRUE(sc_r.tidal_ratio < 0.02);
        EXPECT_TRUE(sc_l.inland_grass_ratio >= 0.65);
        EXPECT_TRUE(sc_r.inland_grass_ratio >= 0.65);
        EXPECT_TRUE(detail::should_abort_inland_bypass_for_terrain(grass_l.view(), sc_l, 0.0, true));
        EXPECT_TRUE(detail::should_abort_inland_bypass_for_terrain(grass_r.view(), sc_r, 0.0, true));
        EXPECT_TRUE(coastal::is_inland_boundary_exceeded(sc_l, 0.0, 0.0));
        EXPECT_TRUE(coastal::is_inland_boundary_exceeded(sc_r, 0.0, 0.0));
    }

    // 子测 B2：关键抗泄漏校验——海面 + 浅水带 + 暖干沙滩隔离带 + 背后内陆草坪（L/R 对称）：
    // 暖干沙滩必须彻底阻断测地泛洪，严禁将干沙滩后的内陆草坪误判为浅滩。
    {
        Image sand_sep_l(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = sand_sep_l.row(y);
            for (int x = 0; x < 1280; ++x) {
                std::uint8_t b = 48, g = 152, r = 62; // 干沙背后的真内陆绿草坪
                if (x < 100) {
                    b = 192; g = 124; r = 20;         // 远侧深海蓝（<8%，未豁免草地早停）
                } else if (x < 220) {
                    b = 165; g = 186; r = 46;         // 近岸绿松石浅水带
                } else if (x < 390) {
                    b = 148; g = 188; r = 216;        // 宽暖干沙滩隔离带
                }
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = r;
            }
        }
        const Image sand_sep_r = flip_h(sand_sep_l.view());

        const CoastalSceneSegment sc_l = segment_coastal_scene(sand_sep_l.view(), nullptr, &mapper, true);
        const CoastalSceneSegment sc_r = segment_coastal_scene(sand_sep_r.view(), nullptr, &mapper, true);

        EXPECT_FALSE(sc_l.on_tidal_flat);
        EXPECT_FALSE(sc_r.on_tidal_flat);
        EXPECT_TRUE(sc_l.inland_grass_ratio >= 0.45);
        EXPECT_TRUE(sc_r.inland_grass_ratio >= 0.45);
        EXPECT_TRUE(detail::should_abort_inland_bypass_for_terrain(
            sand_sep_l.view(), sc_l, sc_l.ocean.ocean_ratio, true));
        EXPECT_TRUE(detail::should_abort_inland_bypass_for_terrain(
            sand_sep_r.view(), sc_r, sc_r.ocean.ocean_ratio, true));
    }

    // 子测 B3：内陆雪地仍严格拦截（L/R 对称）。
    {
        Image snow_l(1280, 720, PixelFormat::BGR24, 0);
        snow_l.fill_bgr(232, 224, 218);
        const Image snow_r = flip_h(snow_l.view());
        const CoastalSceneSegment sc_l = segment_coastal_scene(snow_l.view(), nullptr, &mapper, true);
        const CoastalSceneSegment sc_r = segment_coastal_scene(snow_r.view(), nullptr, &mapper, true);
        EXPECT_FALSE(sc_l.on_tidal_flat);
        EXPECT_FALSE(sc_r.on_tidal_flat);
        EXPECT_TRUE(detail::should_abort_inland_bypass_for_terrain(snow_l.view(), sc_l, 0.0, true));
        EXPECT_TRUE(detail::should_abort_inland_bypass_for_terrain(snow_r.view(), sc_r, 0.0, true));
    }
}

// 16. R4 根因 B1/B2 纯合成离线回归：左摇杆起步驻留防吞指 + 空圈视觉识别 + 码头旁禁疾跑场景重按自愈。
PETIT_TEST(v10_r4_joystick_start_dwell_and_idle_circle_pier_self_heal) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::is_regular_file(preset_720));

    auto draw_idle_joystick_disc = [](Image& img, Point center, double scale, bool displaced_thumb) {
        const double s = std::max(0.25, scale);
        const int r_lim = static_cast<int>(std::ceil(52.0 * s));
        for (int y = std::max(0, center.y - r_lim); y < std::min(img.height(), center.y + r_lim + 1); ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = std::max(0, center.x - r_lim); x < std::min(img.width(), center.x + r_lim + 1); ++x) {
                const double d = std::hypot(static_cast<double>(x - center.x), static_cast<double>(y - center.y)) / s;
                if (!displaced_thumb && d <= 29.5) {
                    row[x * 3 + 0] = 206;
                    row[x * 3 + 1] = 206;
                    row[x * 3 + 2] = 206; // 静止灰白空圈圆盘（相对周边暗沙/海面形成清晰径向阶跃）
                }
            }
        }
        if (displaced_thumb) {
            const Point thumb{center.x, center.y - static_cast<int>(std::lround(120.0 * s))};
            const int rt = static_cast<int>(std::ceil(30.0 * s));
            for (int y = std::max(0, thumb.y - rt); y < std::min(img.height(), thumb.y + rt + 1); ++y) {
                std::uint8_t* row = img.row(y);
                for (int x = std::max(0, thumb.x - rt); x < std::min(img.width(), thumb.x + rt + 1); ++x) {
                    const double d = std::hypot(static_cast<double>(x - thumb.x), static_cast<double>(y - thumb.y)) / s;
                    if (d <= 29.0) {
                        row[x * 3 + 0] = 212;
                        row[x * 3 + 1] = 212;
                        row[x * 3 + 2] = 212;
                    }
                }
            }
        }
    };

    // 子测 A：drive_cruise / push / SharpTurn 三条起步路径在 down(0) 与首帧 move(0) 之间必须具备 >=15ms 驻留。
    {
        RecordingClock clock;
        struct TimedEvent {
            double t = 0.0;
            std::string kind;
            int contact = 0;
        };
        struct TimedBackend final : public ITouchBackend {
            explicit TimedBackend(const RecordingClock& c) : clk(c) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int ct, int, int, int) override {
                evs.push_back({clk.now_s(), "down", ct});
                return true;
            }
            bool touch_move(int ct, int, int, int) override {
                evs.push_back({clk.now_s(), "move", ct});
                return true;
            }
            bool touch_up(int ct) override {
                evs.push_back({clk.now_s(), "up", ct});
                return true;
            }
            const RecordingClock& clk;
            std::vector<TimedEvent> evs;
        } hw(clock);

        TouchGuard touch(hw, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VirtualJoystick stick(touch, mapper, clock);

        CruiseControlOptions opts{};
        opts.enforce_outer_ring = true;
        EXPECT_TRUE(stick.drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0, opts));
        // SharpTurn 反向重建
        EXPECT_TRUE(stick.drive_cruise(VirtualJoystick::kPi * 0.5, 1.0, opts));
        stick.release_move(TouchReleaseReason::NormalHold);
        // push 满推起步
        EXPECT_TRUE(stick.push(-VirtualJoystick::kPi * 0.5, 1.0));
        stick.release_all();

        int down_move_pairs = 0;
        for (std::size_t i = 0; i + 1 < hw.evs.size(); ++i) {
            if (hw.evs[i].contact == VirtualJoystick::kMoveContact && hw.evs[i].kind == "down" &&
                hw.evs[i + 1].contact == VirtualJoystick::kMoveContact && hw.evs[i + 1].kind == "move") {
                ++down_move_pairs;
                EXPECT_TRUE((hw.evs[i + 1].t - hw.evs[i].t) >= 0.015);
            }
        }
        EXPECT_EQ(down_move_pairs, 3);
    }

    // 子测 B：is_hud_joystick_idle 在 720p 与 1080p 下精准识别静止空圈，并在推起外圈或无圆盘时返回 false。
    {
        for (const auto& [w, h] : std::vector<std::pair<int, int>>{{1280, 720}, {1920, 1080}}) {
            CoordMapper mapper(w, h);
            const Point jc = mapper.point("joystick_center");

            Image idle_img(w, h, PixelFormat::BGR24, 0);
            idle_img.fill_bgr(112, 138, 124);
            draw_idle_joystick_disc(idle_img, jc, mapper.scale(), /*displaced_thumb=*/false);
            EXPECT_TRUE(VirtualJoystick::is_hud_joystick_idle(idle_img.view(), mapper));

            Image active_img(w, h, PixelFormat::BGR24, 0);
            active_img.fill_bgr(112, 138, 124);
            draw_idle_joystick_disc(active_img, jc, mapper.scale(), /*displaced_thumb=*/true);
            EXPECT_FALSE(VirtualJoystick::is_hud_joystick_idle(active_img.view(), mapper));

            Image bare_img(w, h, PixelFormat::BGR24, 0);
            bare_img.fill_bgr(112, 138, 124);
            EXPECT_FALSE(VirtualJoystick::is_hud_joystick_idle(bare_img.view(), mapper));
        }
    }

    // 子测 C：端到端码头旁（pier_ahead=true 致疾跑门控禁用）左摇杆空圈未推起，2 拍内自动抬镜并重按自愈（<=2.5s）。
    {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct PierIdleSim {
            bool stick_dropped = false;
            bool recovered = false;
            int move_downs = 0;
            double drop_t = -1.0;
            double recover_t = -1.0;
            int frames = 0;
            int scroll_idx = 0;
        } sim;

        struct PierIdleBackend final : public ITouchBackend {
            PierIdleBackend(PierIdleSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int ct, int, int, int) override {
                if (ct == VirtualJoystick::kMoveContact) {
                    ++sim_.move_downs;
                    if (sim_.stick_dropped && !sim_.recovered) {
                        sim_.stick_dropped = false;
                        sim_.recovered = true;
                        sim_.recover_t = clk_.now_s();
                    }
                }
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            PierIdleSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct PierIdleFrames final : public IFrameSource {
            PierIdleFrames(const CoordMapper& m, const RecordingClock& c, PierIdleSim& s,
                           std::function<void(Image&, Point, double, bool)> draw_disc)
                : mapper_(m), clk_(c), sim_(s), draw_disc_(std::move(draw_disc)) {}
            Result<Image> capture() override {
                ++sim_.frames;
                if (!sim_.stick_dropped && !sim_.recovered && sim_.move_downs >= 1 && sim_.frames >= 8) {
                    sim_.stick_dropped = true;
                    sim_.drop_t = clk_.now_s();
                }
                if (!sim_.stick_dropped) {
                    ++sim_.scroll_idx;
                }
                Image img = make_scrolling_patrol_frame(sim_.scroll_idx, mapper_, true, false);
                // 画面左上侧放置可见木码头（不阻塞正中路线，但 pier_state.total_px >= 3500 使 pier_ahead=true 禁用疾跑盲点自愈）。
                img.fill_rect_bgr({430, 120, 160, 140}, 56, 106, 168);
                // 叠加与实机一致的左下角摇杆视觉状态：断触时呈中心空圈，恢复后呈外圈偏移圆盘。
                draw_disc_(img, mapper_.point("joystick_center"), mapper_.scale(), !sim_.stick_dropped);
                return Result<Image>::success(std::move(img));
            }
            const CoordMapper& mapper_;
            const RecordingClock& clk_;
            PierIdleSim& sim_;
            std::function<void(Image&, Point, double, bool)> draw_disc_;
        } frames(mapper, clock, sim, draw_idle_joystick_disc);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        std::vector<std::string> logs;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };
        ctx.is_stopping = [&]() {
            return sim.frames >= 160 || (sim.recovered && (clock.now_s() - sim.recover_t) >= 1.0);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.recovered);
        EXPECT_TRUE(sim.drop_t > 0.0 && sim.recover_t > sim.drop_t);
        EXPECT_TRUE((sim.recover_t - sim.drop_t) <= 2.5);
        bool saw_idle_heal_log = false;
        for (const auto& l : logs) {
            if (l.find("左摇杆视觉呈空圈未推起") != std::string::npos) {
                saw_idle_heal_log = true;
            }
        }
        EXPECT_TRUE(saw_idle_heal_log);
    }
}

// 17. R4 根因 B3/B4 纯合成离线回归：海浪抖动+摆镜原地停滞 <8s 必检出、绕桥静止浪花不空耗 14s、掉头 180° 防 248° 过转。
// 18. R5 纯合成离线回归（正例防误杀）：光滑低纹理沙滩 + 弧线微转弯 + vis_spr=1 连续推进 >=15s，
//     以及非疾跑但左摇杆满推 (!idle) 且无正向停滞证据的高 MAD 平滑滩面推进 >=10s，均须 0 次误触发无推进看门狗或掉头。
PETIT_TEST(v10_r5_low_texture_curved_beach_sprint_15s_zero_false_watchdog) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::is_regular_file(preset_720));

    auto draw_active_thumb_hud = [](Image& img, Point center, double scale) {
        const double s = std::max(0.25, scale);
        // 绘制静态左下推起态摇杆外圈圆盘（thumb 上推至外圈，不呈中心空圈），同时复现实机静态 HUD 干扰。
        const Point thumb{center.x, center.y - static_cast<int>(std::lround(120.0 * s))};
        const int rt = static_cast<int>(std::ceil(30.0 * s));
        for (int y = std::max(0, thumb.y - rt); y < std::min(img.height(), thumb.y + rt + 1); ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = std::max(0, thumb.x - rt); x < std::min(img.width(), thumb.x + rt + 1); ++x) {
                const double d = std::hypot(static_cast<double>(x - thumb.x), static_cast<double>(y - thumb.y)) / s;
                if (d <= 29.0) {
                    row[x * 3 + 0] = 212;
                    row[x * 3 + 1] = 222;
                    row[x * 3 + 2] = 230;
                }
            }
        }
    };

    // 子测 A：L/R 双侧光滑低纹理棕色沙滩 + 弧线微转弯（持续触发 slew_camera / had_cam_yaw=true）+ vis_spr=1 推进 >=15s。
    for (const OceanSide test_side : {OceanSide::Left, OceanSide::Right}) {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct SmoothSprintSim {
            int frames = 0;
            int move_downs = 0;
            int cam_moves = 0;
            double walk_start_t = -1.0;
        } sim;

        struct SmoothSprintBackend final : public ITouchBackend {
            SmoothSprintBackend(SmoothSprintSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int ct, int, int, int) override {
                if (ct == VirtualJoystick::kMoveContact) {
                    ++sim_.move_downs;
                    if (sim_.walk_start_t < 0.0) sim_.walk_start_t = clk_.now_s();
                }
                return true;
            }
            bool touch_move(int ct, int, int, int) override {
                if (ct == VirtualJoystick::kCameraContact) ++sim_.cam_moves;
                return true;
            }
            bool touch_up(int) override { return true; }
            SmoothSprintSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct SmoothSprintFrames final : public IFrameSource {
            SmoothSprintFrames(const CoordMapper& m, OceanSide side, SmoothSprintSim& s,
                               std::function<void(Image&, Point, double)> draw_thumb)
                : mapper_(m), side_(side), sim_(s), draw_thumb_(std::move(draw_thumb)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                Image img(1280, 720, PixelFormat::BGR24, 0);
                // 弧形平滑海岸线（随帧微摆 ±14° 诱发连续行进转镜）+ 极低纹理平滑暖棕沙滩
                // （无纵向角点特征使 shift=(0,0)，同时任意 1..6 帧间隔陆地 MAD >= 5 模拟真实行进动态而非冻结顶墙）。
                const double slope = 0.24 * std::sin(static_cast<double>(f) * 0.25);
                const int shimmer = ((f * 11) % 49) - 24;
                for (int y = 0; y < 720; ++y) {
                    std::uint8_t* row = img.row(y);
                    const int shore_offset = static_cast<int>(std::lround((static_cast<double>(y) - 360.0) * slope));
                    const int shore_x = (side_ == OceanSide::Left) ? (565 + shore_offset) : (715 - shore_offset);
                    for (int x = 0; x < 1280; ++x) {
                        const bool in_ocean = (side_ == OceanSide::Left) ? (x < shore_x) : (x > shore_x);
                        if (in_ocean) {
                            row[x * 3 + 0] = 192;
                            row[x * 3 + 1] = 122;
                            row[x * 3 + 2] = 22;
                        } else {
                            // 光滑低纹理暖棕沙滩（对齐实拍棕色湿沙色域，避免落入疾跑明黄环或木板色域，且无纵向角点特征）
                            const int dist = std::abs(x - shore_x);
                            const int grad = std::min(16, dist / 32);
                            row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(132 + grad + shimmer, 0, 255));
                            row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(150 + grad + shimmer, 0, 255));
                            row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(166 + grad / 2 + shimmer, 0, 255));
                        }
                    }
                }
                draw_thumb_(img, mapper_.point("joystick_center"), mapper_.scale());
                draw_sprint_button_overlay(img, mapper_.point("sprint_button"), mapper_.scale(), true);
                return Result<Image>::success(std::move(img));
            }
            const CoordMapper& mapper_;
            OceanSide side_;
            SmoothSprintSim& sim_;
            std::function<void(Image&, Point, double)> draw_thumb_;
        } frames(mapper, test_side, sim, draw_active_thumb_hud);

        // 确认合成帧的黄圈疾跑与非空圈摇杆均被真实视觉函数精准识别（零伪造状态）。
        {
            auto probe_cap = frames.capture();
            EXPECT_TRUE(probe_cap.ok() && !probe_cap.value.empty());
            EXPECT_TRUE(detect_is_sprinting(probe_cap.value.view(), mapper));
            EXPECT_FALSE(VirtualJoystick::is_hud_joystick_idle(probe_cap.value.view(), mapper));
            sim.frames = 0;
        }

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        std::vector<std::string> logs;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };
        ctx.is_stopping = [&]() {
            return sim.frames >= 400 || (sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 15.5);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(res.turnarounds, 0);
        EXPECT_EQ(res.obstacle_bypass_attempts, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 15.0);
        // 全程 15s+ 不断触、0 次看门狗重按、0 次掉头！
        EXPECT_EQ(sim.move_downs, 1);
        for (const auto& l : logs) {
            EXPECT_EQ(l.find("未检出有效前向推进"), std::string::npos);
            EXPECT_EQ(l.find("强制触发绕障/掉头脱困"), std::string::npos);
            EXPECT_EQ(l.find("左摇杆视觉呈空圈未推起"), std::string::npos);
        }
    }

    // 子测 B：关闭疾跑 (vis_spr=0) 且左摇杆非空圈 (!idle) 的光滑沙滩高速推进 10s+（shift=(0,0) 但 land_mad 呈高速动态且无正向停滞）：
    // 严禁仅因低纹理算不出 |sdy|>=8.0 而触发 3.2s 重按或 5.2s 强制掉头！
    {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct SmoothWalkSim {
            int frames = 0;
            int move_downs = 0;
            double walk_start_t = -1.0;
        } sim;

        struct SmoothWalkBackend final : public ITouchBackend {
            SmoothWalkBackend(SmoothWalkSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int ct, int, int, int) override {
                if (ct == VirtualJoystick::kMoveContact) {
                    ++sim_.move_downs;
                    if (sim_.walk_start_t < 0.0) sim_.walk_start_t = clk_.now_s();
                }
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            SmoothWalkSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct SmoothWalkFrames final : public IFrameSource {
            SmoothWalkFrames(const CoordMapper& m, SmoothWalkSim& s,
                             std::function<void(Image&, Point, double)> draw_thumb)
                : mapper_(m), sim_(s), draw_thumb_(std::move(draw_thumb)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                Image img(1280, 720, PixelFormat::BGR24, 0);
                // 高速过滩：宽带纹理大跨度平移使任意 1..6 帧间隔的纯陆地 MAD >= 5（无静止帧），
                // 同时均匀平滑沙滩使块匹配返回 (0,0) 且无 ORB 角点，精准测试“非疾跑但满推且无正向停滞证据”0 误杀。
                const int shade = ((f * 11) % 49) - 24;
                for (int y = 0; y < 720; ++y) {
                    std::uint8_t* row = img.row(y);
                    for (int x = 0; x < 1280; ++x) {
                        if (x < 565) {
                            row[x * 3 + 0] = 192;
                            row[x * 3 + 1] = 122;
                            row[x * 3 + 2] = 22;
                        } else {
                            row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(138 + shade, 0, 255));
                            row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(158 + shade, 0, 255));
                            row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(176 + shade, 0, 255));
                        }
                    }
                }
                draw_thumb_(img, mapper_.point("joystick_center"), mapper_.scale());
                draw_sprint_button_overlay(img, mapper_.point("sprint_button"), mapper_.scale(), false);
                return Result<Image>::success(std::move(img));
            }
            const CoordMapper& mapper_;
            SmoothWalkSim& sim_;
            std::function<void(Image&, Point, double)> draw_thumb_;
        } frames(mapper, sim, draw_active_thumb_hud);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        std::vector<std::string> logs;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };
        ctx.is_stopping = [&]() {
            return sim.frames >= 260 || (sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 10.5);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(res.turnarounds, 0);
        EXPECT_EQ(res.obstacle_bypass_attempts, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 10.0);
        EXPECT_EQ(sim.move_downs, 1);
        for (const auto& l : logs) {
            EXPECT_EQ(l.find("未检出有效前向推进"), std::string::npos);
            EXPECT_EQ(l.find("强制触发绕障/掉头脱困"), std::string::npos);
        }
    }
}

// 19. R5 纯合成离线回归（反例铁拳拦截 + 独立重按观察窗）：
//     A) R3 原地摆镜 + 拍岸浪花 + vis_spr=0 + 左摇杆空圈 -> <4s 重按、<8s 脱困；
//     B) 真顶墙/岩壁满推不动（vis_spr=0 + 非空圈 + 浪花翻涌 + 静态地标）-> <8s 必检出重按并绕障/掉头；
//     C) 3.2s 重按分支独立观察窗验证：重按后 0.8s 内恢复前向推进绝不误撞强制掉头；持续卡滞则满独立观察窗后 <8s 脱困。
// 20. R6 根因 1 纯合成离线回归：黄昏暖红晚霞偏色连通浅滩识别 + 干沙阻隔黄星真草地严格拒识（严格 L/R 对称，0 本地截图依赖）。
PETIT_TEST(v10_r6_dusk_connected_tidal_flat_and_yellow_star_grass_guard) {
    CoordMapper mapper(1280, 720);
    auto flip_h = [](const ImageView& src) {
        Image out(src.width(), src.height(), PixelFormat::BGR24, 0);
        for (int y = 0; y < src.height(); ++y) {
            const std::uint8_t* sr = src.row(y);
            std::uint8_t* dr = out.row(y);
            for (int x = 0; x < src.width(); ++x) {
                const int rx = src.width() - 1 - x;
                dr[rx * 3 + 0] = sr[x * 3 + 0];
                dr[rx * 3 + 1] = sr[x * 3 + 1];
                dr[rx * 3 + 2] = sr[x * 3 + 2];
            }
        }
        return out;
    };

    // 子测 A：黄昏暖红棕海面 -> 同色近岸浅水过渡带 -> 直接连通的暗橄榄绿海葵浅滩（含粉红海葵点与湿水洼），
    // L/R 水平镜像双侧均必须稳定检出 on_tidal_flat=true、低草地占比且不误触发内陆草地早停。
    {
        Image dusk_shoal_l(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = dusk_shoal_l.row(y);
            for (int x = 0; x < 1280; ++x) {
                std::uint8_t b = 48, g = 98, r = 92; // 暗橄榄绿海葵浅滩主体（H≈33, G>R>B, 与黄昏实拍一致）
                if (x < 410) {
                    b = 53; g = 67; r = 93;          // 黄昏暖红棕/咖啡棕深海（CoffeeMirror 色域）
                } else if (x < 465) {
                    b = 51; g = 65; r = 88;          // 紧贴海面的同色暗红棕近岸浅水过渡带
                }
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = r;
            }
        }
        // 在浅滩中点缀粉红海葵小点与暗红棕湿水洼，复现黄昏海葵浅滩真实质感。
        for (int gy = 180; gy <= 600; gy += 95) {
            for (int gx = 520; gx <= 1140; gx += 125) {
                dusk_shoal_l.fill_rect_bgr({gx, gy, 16, 16}, 96, 108, 184);
            }
        }
        dusk_shoal_l.fill_rect_bgr({720, 360, 76, 56}, 52, 66, 88);
        const Image dusk_shoal_r = flip_h(dusk_shoal_l.view());

        const CoastalSceneSegment sc_l = segment_coastal_scene(dusk_shoal_l.view(), nullptr, &mapper, false);
        const CoastalSceneSegment sc_r = segment_coastal_scene(dusk_shoal_r.view(), nullptr, &mapper, false);

        EXPECT_TRUE(sc_l.ocean.ocean_ratio >= 0.15);
        EXPECT_TRUE(sc_r.ocean.ocean_ratio >= 0.15);
        EXPECT_TRUE(sc_l.on_tidal_flat);
        EXPECT_TRUE(sc_r.on_tidal_flat);
        EXPECT_TRUE(sc_l.tidal_ratio >= 0.45);
        EXPECT_TRUE(sc_r.tidal_ratio >= 0.45);
        // 纯 C++ 回退路径中左侧 HUD 屏蔽略多导致 ocean_ratio L/R 有恒定偏移，但海面+浅滩总覆盖率严格镜像守恒。
        EXPECT_TRUE(std::abs((sc_l.ocean.ocean_ratio + sc_l.tidal_ratio) -
                             (sc_r.ocean.ocean_ratio + sc_r.tidal_ratio)) <= 0.05);
        EXPECT_TRUE(sc_l.inland_grass_ratio < 0.18);
        EXPECT_TRUE(sc_r.inland_grass_ratio < 0.18);
        EXPECT_FALSE(detail::should_abort_inland_bypass_for_terrain(dusk_shoal_l.view(), sc_l, 0.08, true));
        EXPECT_FALSE(detail::should_abort_inland_bypass_for_terrain(dusk_shoal_r.view(), sc_r, 0.08, true));
        EXPECT_FALSE(coastal::is_inland_boundary_exceeded(sc_l, 0.08, 0.0));
        EXPECT_FALSE(coastal::is_inland_boundary_exceeded(sc_r, 0.08, 0.0));
    }

    // 子测 B：黄昏端点 A 抗泄漏校验——暖红棕海面 + 贴海窄绿水边 + 宽暖红棕干沙滩隔离带 + 背后黄星真草地（L/R 对称）：
    // 干沙滩隔离带必须彻底阻断测地泛洪，严禁将干沙背后的黄星真草地误判为潮间带浅滩！
    {
        Image end_a_grass_l(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = end_a_grass_l.row(y);
            for (int x = 0; x < 1280; ++x) {
                std::uint8_t b = 46, g = 88, r = 52; // 干沙背后的黄昏真内陆草地（H≈55, G>R, G>B）
                if (x < 440) {
                    b = 53; g = 67; r = 93;          // 黄昏暖红棕深海（CoffeeMirror）
                } else if (x < 490) {
                    b = 54; g = 92; r = 74;          // 礁石脚下窄近岸绿水边（~4%，非宽浅滩）
                } else if (x < 750) {
                    b = 64; g = 78; r = 132;         // 宽暖红棕干沙滩隔离带（R-G=+54, V=132，天然断路器）
                }
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = r;
            }
        }
        // 在真草地区域绘制亮黄星标图案，复现端点 A 黄星草地外观。
        end_a_grass_l.fill_rect_bgr({820, 210, 72, 72}, 68, 174, 224);
        end_a_grass_l.fill_rect_bgr({960, 380, 84, 84}, 68, 174, 224);
        end_a_grass_l.fill_rect_bgr({1100, 240, 64, 64}, 68, 174, 224);
        const Image end_a_grass_r = flip_h(end_a_grass_l.view());

        const CoastalSceneSegment sc_l = segment_coastal_scene(end_a_grass_l.view(), nullptr, &mapper, false);
        const CoastalSceneSegment sc_r = segment_coastal_scene(end_a_grass_r.view(), nullptr, &mapper, false);

        EXPECT_TRUE(sc_l.ocean.ocean_ratio >= 0.15);
        EXPECT_TRUE(sc_r.ocean.ocean_ratio >= 0.15);
        EXPECT_FALSE(sc_l.on_tidal_flat);
        EXPECT_FALSE(sc_r.on_tidal_flat);
        EXPECT_TRUE(sc_l.tidal_ratio < 0.02);
        EXPECT_TRUE(sc_r.tidal_ratio < 0.02);
        EXPECT_TRUE(sc_l.inland_grass_ratio >= 0.28);
        EXPECT_TRUE(sc_r.inland_grass_ratio >= 0.28);
        // 偏离水线 (200px) 时内陆草地边界守卫必须严格拦截，严禁被误当浅滩放行！
        EXPECT_TRUE(coastal::is_inland_boundary_exceeded(sc_l, 0.0, 200.0));
        EXPECT_TRUE(coastal::is_inland_boundary_exceeded(sc_r, 0.0, 200.0));
        // 深处黄星草坪（视野失海）必须严格触发内陆绕障早停（L/R 对称）。
        Image deep_star_grass(1280, 720, PixelFormat::BGR24, 0);
        deep_star_grass.fill_bgr(46, 88, 52);
        deep_star_grass.fill_rect_bgr({260, 200, 96, 96}, 68, 174, 224);
        deep_star_grass.fill_rect_bgr({760, 340, 108, 108}, 68, 174, 224);
        const CoastalSceneSegment sc_deep_l = segment_coastal_scene(deep_star_grass.view(), nullptr, &mapper, false);
        const CoastalSceneSegment sc_deep_r =
            segment_coastal_scene(flip_h(deep_star_grass.view()).view(), nullptr, &mapper, false);
        EXPECT_FALSE(sc_deep_l.on_tidal_flat);
        EXPECT_FALSE(sc_deep_r.on_tidal_flat);
        EXPECT_TRUE(detail::should_abort_inland_bypass_for_terrain(deep_star_grass.view(), sc_deep_l, 0.0, true));
        EXPECT_TRUE(detail::should_abort_inland_bypass_for_terrain(
            flip_h(deep_star_grass.view()).view(), sc_deep_r, 0.0, true));
    }
}

// 21. R6 根因 2 纯合成离线回归：端点 A 黄昏巨石端壁斜滑 + 沙滩守护高频回切循环死锁 <8.0s 破局（含 vis_spr=1 亮黄圈与 L/R 对称）。
// 22. R7 根因 1 纯合成离线回归：SmoothTurnServo 转满 1980px 未锁进 scan_360_in_place 且命中原侧时，
//     严禁再同向硬补 +1600px 合成 3580px (401°) 整圈过转回撞原侧；总净偏航须严格受控在半圈附近 (<=2020px≈226°)，L/R 双侧对称。
// 23. R7 根因 2 纯合成离线回归：
//     A) 夜间蓝灰立体巨石 b3d.detected (area=32k..48k, center=27%..42%, 不满足 dusk_or_large_boulder)
//        + 浪花晃动高 mot/shift + 单帧 det=0 边界抖动 -> L/R 双侧均须 <8.0s 优雅掉头脱困；
//     B) 开阔干沙滩 + 侧边可绕行小礁石高速滚动 10s+ -> 0 误报巨石、0 掉头、0 看门狗误触发。
// 24. R7 根因 3 纯合成离线回归：place_stag 慢爬伴随大横向微晃 (dx≈42..46, dy≈18..20, hypot>44)
//     必须命中速率兜底 / A.4 硬底线，在 <8.0s 内强制脱困（含首遇 warned=0 场景），同时高速正常推进 0 误触发！
PETIT_TEST(v10_r7_place_stag_slow_creep_dx42_dy20_hard_pinned_under_8s) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::is_regular_file(preset_720));

    struct Mark { int x, y, w, h; std::uint8_t b, g, r; };
    static constexpr Mark kMarks[] = {
        {640, 155, 38, 28, 76, 94, 118},  {725, 190, 50, 32, 62, 80, 104},
        {815, 150, 32, 40, 88, 106, 130}, {895, 198, 52, 28, 56, 74, 98},
        {665, 255, 44, 34, 70, 88, 112},  {760, 272, 30, 26, 94, 112, 136},
        {845, 248, 46, 36, 60, 78, 102},  {930, 260, 34, 42, 82, 100, 124},
        {635, 338, 50, 30, 66, 84, 108},  {730, 355, 38, 34, 90, 108, 132},
        {820, 335, 32, 42, 54, 72, 96},   {905, 348, 44, 28, 74, 92, 116},
        {675, 425, 40, 32, 80, 98, 122},  {780, 438, 52, 26, 64, 82, 106},
        {875, 422, 34, 36, 86, 104, 128}, {705, 495, 42, 28, 58, 76, 100},
    };

    auto draw_pushed_joystick = [](Image& img, Point center, double scale) {
        const double s = std::max(0.25, scale);
        const Point thumb{center.x, center.y - static_cast<int>(std::lround(120.0 * s))};
        const int r_lim = static_cast<int>(std::ceil(32.0 * s));
        for (int y = std::max(0, thumb.y - r_lim); y < std::min(img.height(), thumb.y + r_lim + 1); ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = std::max(0, thumb.x - r_lim); x < std::min(img.width(), thumb.x + r_lim + 1); ++x) {
                const double d = std::hypot(static_cast<double>(x - thumb.x), static_cast<double>(y - thumb.y)) / s;
                if (d <= 29.0) {
                    row[x * 3 + 0] = 208;
                    row[x * 3 + 1] = 208;
                    row[x * 3 + 2] = 208;
                }
            }
        }
    };

    // 子测 A：精确复现 R6 all-logs.txt:60（dx=+44, dy=+20, hypot=48.33>44 且首遇 warned=0, reseated=0）：
    // 开局 elapsed<1.60s 仅写入初始锚点 (0,0)（越过起步宽限且绝不触发早期重按），随后模拟失配至 reveal_s：
    // - reveal_s=4.6（stag_dt≈4.2s ∈ [3.5,6.0)）：验证速率兜底 rate_pinned 首遇 warned=0 即判 hard_pinned 触发重按，随后 <8.0s 脱困；
    // - reveal_s=6.6（stag_dt≈6.2s >= 6.0）：验证 A.4 硬底线首遇 warned=0 跳过重按直接强制脱困，且日志实证横向 44px、总耗时 <8.0s！
    for (const double reveal_s : {4.6, 6.6}) {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct SlowCreepSim {
            int frames = 0;
            double walk_start_t = -1.0;
            double reseat_t = -1.0;
            double escape_t = -1.0;
            bool saw_place_escape = false;
            bool saw_large_dx_escape = false;
            bool saw_sprint_stall_escape = false;
        } sim;

        struct SlowCreepBackend final : public ITouchBackend {
            SlowCreepBackend(SlowCreepSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int ct, int, int, int) override {
                if (ct == VirtualJoystick::kMoveContact && sim_.walk_start_t < 0.0) {
                    sim_.walk_start_t = clk_.now_s();
                }
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            SlowCreepSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct SlowCreepFrames final : public IFrameSource {
            SlowCreepFrames(const CoordMapper& m, const RecordingClock& c, SlowCreepSim& s, double rev_s,
                            std::function<void(Image&, Point, double)> draw_joy)
                : mapper_(m), clk_(c), sim_(s), reveal_s_(rev_s), draw_joy_(std::move(draw_joy)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                const double elapsed = (sim_.walk_start_t > 0.0) ? (clk_.now_s() - sim_.walk_start_t) : 0.0;
                Image img(1280, 720, PixelFormat::BGR24, 0);
                // 高闪烁白浪（V>=196 保持纯白浪泡沫不落入灰岩色域，确保 boulder_blocking_front=false）+ 暖干沙光影脉动保持高 mot 与高 land_mad！
                // 使用 5 周期素数波浪防止 2/3 帧采样步长混叠成零帧差。
                static constexpr std::uint8_t kSurfCycle[5] = {250, 196, 238, 208, 226};
                static constexpr std::uint8_t kOceanBCycle[5] = {210, 170, 200, 178, 192};
                static constexpr std::uint8_t kOceanGCycle[5] = {140, 98, 130, 106, 120};
                const int wph = f % 5;
                const std::uint8_t surf = kSurfCycle[wph];
                const int shimmer =
                    (elapsed >= 1.60 && elapsed < reveal_s_) ? (((f * 13) % 37) - 18) : ((f % 2 == 0) ? 4 : -4);
                for (int y = 0; y < 720; ++y) {
                    std::uint8_t* row = img.row(y);
                    for (int x = 0; x < 1280; ++x) {
                        if (x < 500) {
                            row[x * 3 + 0] = kOceanBCycle[wph];
                            row[x * 3 + 1] = kOceanGCycle[wph];
                            row[x * 3 + 2] = 20;
                        } else if (x < 580) {
                            row[x * 3 + 0] = surf;
                            row[x * 3 + 1] = surf;
                            row[x * 3 + 2] = static_cast<std::uint8_t>(std::max(0, static_cast<int>(surf) - 6));
                        } else {
                            row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(164 + shimmer, 0, 255));
                            row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(184 + shimmer, 0, 255));
                            row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(202 + shimmer, 0, 255));
                        }
                    }
                }
                // t<1.60s：绘制初始基准地标 (dx=0, dy=0)，写入 place_history 且绝不触发早期同地重按；
                // 1.60s<=t<reveal_s_：不绘地标（模拟顶墙期间 ORB 失配，保证 warned=0 且 reseated=0）；
                // t>=reveal_s_：重现地标并施加 (dx=+44, dy=+20) -> hypot=48.33>44（4x 降采样网格精确对齐），验证速率/硬底线首遇立判 hard_pinned！
                if (elapsed < 1.60 || elapsed >= reveal_s_) {
                    const int ox = (elapsed >= reveal_s_) ? 44 : 0;
                    const int oy = (elapsed >= reveal_s_) ? 20 : 0;
                    for (const auto& mk : kMarks) {
                        img.fill_rect_bgr({mk.x + ox, mk.y + oy, mk.w, mk.h}, mk.b, mk.g, mk.r);
                        img.fill_rect_bgr({mk.x + ox + 6, mk.y + oy + 5, mk.w / 3, mk.h / 3},
                                          static_cast<std::uint8_t>(std::min(255, mk.b + 48)),
                                          static_cast<std::uint8_t>(std::min(255, mk.g + 48)),
                                          static_cast<std::uint8_t>(std::min(255, mk.r + 48)));
                    }
                }
                draw_joy_(img, mapper_.point("joystick_center"), mapper_.scale());
                draw_sprint_button_overlay(img, mapper_.point("sprint_button"), mapper_.scale(), true);
                return Result<Image>::success(std::move(img));
            }
            const CoordMapper& mapper_;
            const RecordingClock& clk_;
            SlowCreepSim& sim_;
            double reveal_s_;
            std::function<void(Image&, Point, double)> draw_joy_;
        } frames(mapper, clock, sim, reveal_s, draw_pushed_joystick);

        // 先独立核验 match_shore_progress 确实检出 dx≈44, dy≈20, hypot>44, inliers>=10！
        {
            sim.walk_start_t = clock.now_s();
            auto f0 = frames.capture();
            clock.advance(reveal_s + 0.1);
            auto f1 = frames.capture();
            EXPECT_TRUE(f0.ok() && f1.ok());
            const auto sc0 = segment_coastal_scene(f0.value.view(), nullptr, &mapper, false);
            const auto sc1 = segment_coastal_scene(f1.value.view(), nullptr, &mapper, false);
            const auto feat0 = extract_shore_features(f0.value.view(), sc0.ocean.mask_small.view());
            const auto feat1 = extract_shore_features(f1.value.view(), sc1.ocean.mask_small.view());
            const ShoreMatchResult sm = match_shore_progress(feat0, feat1);
            EXPECT_TRUE(sm.matched);
            EXPECT_TRUE(sm.inliers >= 10);
            EXPECT_TRUE(std::hypot(sm.dx_1280, sm.dy_1280) > 44.0);
            EXPECT_TRUE(std::abs(sm.dy_1280) <= 24.0);
            sim.frames = 0;
            sim.walk_start_t = -1.0;
        }

        RecordingClock run_clock;
        SlowCreepBackend run_backend(sim, run_clock);
        SlowCreepFrames run_frames(mapper, run_clock, sim, reveal_s, draw_pushed_joystick);
        TouchGuard touch(run_backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &run_frames;
        ctx.touch = &touch;
        ctx.clock = &run_clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (sim.reseat_t < 0.0 && l.find("视觉地标检出原地零推进") != std::string::npos) {
                sim.reseat_t = run_clock.now_s();
            }
            if (l.find("视觉地标持续未前进") != std::string::npos) {
                sim.saw_place_escape = true;
                if (l.find("横向 4") != std::string::npos) {
                    sim.saw_large_dx_escape = true;
                }
            }
            if (l.find("黄圈疾跑态累计 3.2s 检出正向停滞") != std::string::npos) {
                sim.saw_sprint_stall_escape = true;
            }
            if (sim.escape_t < 0.0 &&
                (l.find("视觉地标持续未前进") != std::string::npos ||
                 l.find("黄圈疾跑态累计 3.2s 检出正向停滞") != std::string::npos ||
                 l.find("执行 S-curve 掉头") != std::string::npos ||
                 l.find("阶梯内陆绕障") != std::string::npos)) {
                sim.escape_t = run_clock.now_s();
            }
        };
        ctx.is_stopping = [&]() {
            return sim.frames >= 280 || (sim.escape_t > 0.0 && (run_clock.now_s() - sim.escape_t) >= 0.4) ||
                   (sim.walk_start_t > 0.0 && (run_clock.now_s() - sim.walk_start_t) >= 13.0);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.walk_start_t > 0.0);
        // 总脱困耗时严格 <8.0s！
        EXPECT_TRUE(sim.escape_t > sim.walk_start_t && (sim.escape_t - sim.walk_start_t) < 8.0);
        if (reveal_s >= 6.0) {
            // A.4 硬底线或更早命中的停滞看门狗：必须跳过视觉地标重按直接强制脱困 (<8.0s)！
            EXPECT_TRUE(sim.reseat_t < 0.0);
            EXPECT_TRUE(sim.escape_t > sim.walk_start_t && (sim.escape_t - sim.walk_start_t) < 8.0);
            if (sim.saw_place_escape) {
                EXPECT_TRUE(sim.saw_large_dx_escape);
            }
        } else {
            // >=3.5s 速率兜底首遇 warned=0 即判 hard_pinned 触发重按（reveal_s=4.6 后 <=1.4s 内），随后 <8.0s 脱困！
            EXPECT_TRUE(sim.reseat_t > sim.walk_start_t + 4.4 && (sim.reseat_t - sim.walk_start_t) < 6.0);
            EXPECT_TRUE(sim.escape_t > sim.reseat_t);
        }
    }

    // 子测 B：正常高速推进（dy ≈ 110 px/s，即使伴随横向微摆）持续 >=8.0s，严保 0 次 place_stag 误脱困与 0 误掉头！
    {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct FastRunSim {
            int frames = 0;
            double walk_start_t = -1.0;
            int place_escape_logs = 0;
        } sim;

        struct FastRunBackend final : public ITouchBackend {
            FastRunBackend(FastRunSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int ct, int, int, int) override {
                if (ct == VirtualJoystick::kMoveContact && sim_.walk_start_t < 0.0) {
                    sim_.walk_start_t = clk_.now_s();
                }
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            FastRunSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct FastRunFrames final : public IFrameSource {
            FastRunFrames(const CoordMapper& m, const RecordingClock& c, FastRunSim& s,
                          std::function<void(Image&, Point, double)> draw_joy)
                : mapper_(m), clk_(c), sim_(s), draw_joy_(std::move(draw_joy)) {}
            Result<Image> capture() override {
                ++sim_.frames;
                const double elapsed = (sim_.walk_start_t > 0.0) ? (clk_.now_s() - sim_.walk_start_t) : 0.0;
                Image img(1280, 720, PixelFormat::BGR24, 0);
                for (int y = 0; y < 720; ++y) {
                    std::uint8_t* row = img.row(y);
                    for (int x = 0; x < 1280; ++x) {
                        if (x < 500) {
                            row[x * 3 + 0] = 196;
                            row[x * 3 + 1] = 124;
                            row[x * 3 + 2] = 20;
                        } else {
                            row[x * 3 + 0] = 164;
                            row[x * 3 + 1] = 184;
                            row[x * 3 + 2] = 202;
                        }
                    }
                }
                // 真实高速向下滚动（110 px/s，循环卷绕模拟绵长沙滩地标）+ 轻微横向弧线漂移
                const int dy_scroll = static_cast<int>(std::lround(elapsed * 110.0));
                const int dx_curve = static_cast<int>(std::lround(14.0 * std::sin(elapsed * 0.9)));
                for (const auto& mk : kMarks) {
                    const int my = 80 + ((mk.y - 80 + dy_scroll) % 520);
                    const int mx = std::clamp(mk.x + dx_curve, 560, 1140);
                    img.fill_rect_bgr({mx, my, mk.w, mk.h}, mk.b, mk.g, mk.r);
                    img.fill_rect_bgr({mx + 6, my + 5, mk.w / 3, mk.h / 3},
                                      static_cast<std::uint8_t>(std::min(255, mk.b + 48)),
                                      static_cast<std::uint8_t>(std::min(255, mk.g + 48)),
                                      static_cast<std::uint8_t>(std::min(255, mk.r + 48)));
                }
                draw_joy_(img, mapper_.point("joystick_center"), mapper_.scale());
                draw_sprint_button_overlay(img, mapper_.point("sprint_button"), mapper_.scale(), true);
                return Result<Image>::success(std::move(img));
            }
            const CoordMapper& mapper_;
            const RecordingClock& clk_;
            FastRunSim& sim_;
            std::function<void(Image&, Point, double)> draw_joy_;
        } frames(mapper, clock, sim, draw_pushed_joystick);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (l.find("视觉地标持续未前进") != std::string::npos) ++sim.place_escape_logs;
        };
        ctx.is_stopping = [&]() {
            return sim.frames >= 240 || (sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 8.5);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(res.turnarounds, 0);
        EXPECT_EQ(sim.place_escape_logs, 0);
        EXPECT_TRUE(sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 8.0);
    }
}

// 25. R8 根因 1 纯合成离线回归：
//     A) 夜间深蓝灰平滑开阔沙滩（luma≈70、干湿滩渐变+角色投影、低局部棱面梯度、持续前移）L/R 双侧 12s+ 巡逻 0 巨石误判、0 假掉头；
//     B) 同夜间光照带强局部 3D 棱面梯度的真巨石顶墙（L/R 双侧）<8.0s 迅速脱困；
//     C) 前向推进抑制双保险：确认 ORB+光流持续真实前向巡航期间即使出现岩石纹理亦不于 1.2s 内误打断，撞墙停滞后 <8.0s 必脱困。
// 26. R8 根因 2 纯合成离线回归：recovery_level>=2 阶梯退让掉头完成 ±1600px 后命中 post_b3d.detected，
//     无论复核帧海面为 None 或仍在原侧，均严禁反向倒扣压低至 need_px*0.9 以下、严禁触发 0px≈0° 全量回正，
//     且总净偏航与物理触控累计严格受 <=2020px (<=226°) 封顶（L/R 双侧对称）。
PETIT_TEST(v10_r8_stepped_recovery_post_b3d_no_reverse_unwind_to_zero) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::is_regular_file(preset_720));

    auto make_coast_or_post_b3d = [](OceanSide ocean_side, bool with_3d_boulder) {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 1280; ++x) {
                const bool is_ocean =
                    (ocean_side == OceanSide::Left) ? (x < 420)
                    : (ocean_side == OceanSide::Right) ? (x >= 860)
                                                       : false;
                if (is_ocean) {
                    row[x * 3 + 0] = 200;
                    row[x * 3 + 1] = 124;
                    row[x * 3 + 2] = 20;
                } else {
                    row[x * 3 + 0] = 48;
                    row[x * 3 + 1] = 148;
                    row[x * 3 + 2] = 56; // 纯草地（用于无海面诱发短距掉头与 post_b3d 死角背景）
                }
            }
        }
        if (with_3d_boulder) {
            for (int y = 96; y < 376; ++y) {
                std::uint8_t* row = img.row(y);
                for (int x = 400; x < 880; ++x) {
                    const int facet = ((x + y) / 24) % 4;
                    row[x * 3 + 0] = static_cast<std::uint8_t>(facet == 0 ? 74 : (facet == 1 ? 104 : (facet == 2 ? 128 : 162)));
                    row[x * 3 + 1] = static_cast<std::uint8_t>(facet == 0 ? 60 : (facet == 1 ? 86 : (facet == 2 ? 106 : 136)));
                    row[x * 3 + 2] = static_cast<std::uint8_t>(facet == 0 ? 50 : (facet == 1 ? 72 : (facet == 2 ? 90 : 118)));
                }
            }
        }
        return img;
    };

    // 前置核验：post_b3d 测试帧在 OceanSide::None 与 OceanSide::Right/Left 下均真实命中 post_b3d.detected=true！
    {
        CoordMapper pm(1280, 720);
        EXPECT_TRUE(pm.apply_profile_file(preset_720).ok());
        for (const OceanSide os : {OceanSide::None, OceanSide::Right, OceanSide::Left}) {
            Image pf = make_coast_or_post_b3d(os, true);
            const auto sc = segment_coastal_scene(pf.view(), nullptr, &pm, false);
            const auto hit = detect_close_3d_boulder_block(pf.view(), sc.ocean.mask_small.view(), sc.pier_mask_small.view());
            EXPECT_TRUE(hit.detected);
        }
    }

    // 遍历 L/R 双侧 × 两种复核海面（None / 原侧），逐一验证 recovery_level>=2 + post_b3d 绝不倒扣归零！
    for (const OceanSide start_side : {OceanSide::Right, OceanSide::Left}) {
        for (const bool same_side_post_ocean : {false, true}) {
            RecordingClock clock;
            CoordMapper mapper(1280, 720);
            EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

            struct SteppedSim {
                int frames = 0;
                int uturn_count = 0;
                bool in_uturn = false;
                bool in_stepped_turn = false;
                bool saw_stepped_recovery = false;
                bool stepped_turn_done = false;
                bool saw_zero_deg_unwind = false;
                OceanSide expected_side = OceanSide::None;
                bool cam_down = false;
                int cam_last_x = 0;
                double stepped_net_dx = 0.0;
                int reported_yaw_px = -1;
                int reported_yaw_deg = -1;
            } sim;
            sim.expected_side = start_side;

            struct SteppedBackend final : public ITouchBackend {
                explicit SteppedBackend(SteppedSim& s) : sim_(s) {}
                bool click(int, int, int, int) override { return true; }
                bool swipe(int, int, int, int, int, int, int) override { return true; }
                bool touch_down(int ct, int x, int, int) override {
                    if (ct == VirtualJoystick::kCameraContact) {
                        sim_.cam_down = true;
                        sim_.cam_last_x = x;
                    }
                    return true;
                }
                bool touch_move(int ct, int x, int, int) override {
                    if (ct == VirtualJoystick::kCameraContact && sim_.cam_down) {
                        const double dx = static_cast<double>(x - sim_.cam_last_x);
                        if (sim_.in_stepped_turn) {
                            sim_.stepped_net_dx += dx;
                        }
                        sim_.cam_last_x = x;
                    }
                    return true;
                }
                bool touch_up(int ct) override {
                    if (ct == VirtualJoystick::kCameraContact) {
                        sim_.cam_down = false;
                    }
                    return true;
                }
                SteppedSim& sim_;
            } backend(sim);

            struct SteppedFrames final : public IFrameSource {
                SteppedFrames(SteppedSim& s, bool same_post, std::function<Image(OceanSide, bool)> mk)
                    : sim_(s), same_post_(same_post), mk_(std::move(mk)) {}
                Result<Image> capture() override {
                    const int f = sim_.frames++;
                    if (f < 2) {
                        return Result<Image>::success(mk_(sim_.expected_side, false));
                    }
                    if (sim_.in_stepped_turn) {
                        // recovery_level>=2 执行完 ±1600px 后，复核帧同时出现正前真巨石 (post_b3d.detected=true)
                        // 以及无海面 (None) 或原侧海面 (pre_turn_side)，精准复现 R7 L65/L90 诱因！
                        const OceanSide post_os = same_post_ ? sim_.expected_side : OceanSide::None;
                        return Result<Image>::success(mk_(post_os, true));
                    }
                    if (sim_.in_uturn) {
                        // 前两次普通掉头快速返回目标对侧海面使其秒锁完成，确保 14s 内连触发 3 次进入 recovery_level>=2！
                        const OceanSide opp = (sim_.expected_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
                        return Result<Image>::success(mk_(opp, false));
                    }
                    // 巡海阶段立即喂纯草地，在 <2s 内诱发下一次短距掉头。
                    return Result<Image>::success(mk_(OceanSide::None, false));
                }
                SteppedSim& sim_;
                bool same_post_;
                std::function<Image(OceanSide, bool)> mk_;
            } frames(sim, same_side_post_ocean, make_coast_or_post_b3d);

            TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
            AlwaysIdleHudProbe hud;
            TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &touch;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.log = [&](std::string_view l) {
                if (l.find("视野内彻底无海面") != std::string::npos) {
                    sim.in_uturn = true;
                }
                if (l.find("执行阶梯退让脱困并掉头") != std::string::npos) {
                    sim.saw_stepped_recovery = true;
                    sim.in_stepped_turn = true;
                    sim.stepped_net_dx = 0.0;
                }
                if (l.find("净偏航 0px≈0°") != std::string::npos) {
                    sim.saw_zero_deg_unwind = true;
                }
                if (l.find("海岸掉头完成") != std::string::npos) {
                    sim.in_uturn = false;
                    ++sim.uturn_count;
                    if (sim.in_stepped_turn) {
                        sim.in_stepped_turn = false;
                        sim.stepped_turn_done = true;
                        const std::string s(l);
                        const auto p = s.find("净偏航 ");
                        if (p != std::string::npos) {
                            const std::size_t num_start = p + std::string("净偏航 ").size();
                            const auto px_pos = s.find("px", num_start);
                            if (px_pos != std::string::npos) {
                                sim.reported_yaw_px = std::stoi(s.substr(num_start, px_pos - num_start));
                            }
                            const auto deg_start = s.find("≈", px_pos);
                            const auto deg_end = s.find("°", deg_start);
                            if (deg_start != std::string::npos && deg_end != std::string::npos) {
                                const std::size_t off = deg_start + std::string("≈").size();
                                sim.reported_yaw_deg = std::stoi(s.substr(off, deg_end - off));
                            }
                        }
                    }
                    sim.expected_side = (sim.expected_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
                }
            };
            ctx.is_stopping = [&]() { return sim.frames >= 420 || sim.stepped_turn_done || sim.saw_zero_deg_unwind; };

            const auto res = run_coastal_fishing_from_json(
                ctx,
                R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
            EXPECT_EQ(res.casts_attempted, 0);
            EXPECT_EQ(touch.active_count(), 0);
            EXPECT_TRUE(sim.saw_stepped_recovery);
            EXPECT_FALSE(sim.saw_zero_deg_unwind);
            EXPECT_TRUE(sim.stepped_turn_done);
            // R71 起多指 180° 半圈标定为 ~760px（旧 1600px 对应 360°），按比例对齐 760px 区间 [680, 1050]。
            EXPECT_TRUE(sim.reported_yaw_px >= 680 && sim.reported_yaw_px <= 1050);
            EXPECT_TRUE(sim.reported_yaw_deg >= 162 && sim.reported_yaw_deg <= 245);
            EXPECT_TRUE(std::abs(sim.stepped_net_dx) >= 680.0 && std::abs(sim.stepped_net_dx) <= 1080.0);
        }
    }
}

// 27. R9 根因 1 纯合成离线回归：
//     do_turn_around 在 SmoothTurnServo 未转足 (<80%) 且 scan_360 无海后将视角回正归零至 0px，
//     随后后退一步在角落重新见到海面 (still_sees_ocean=true 且 fallback_side == opp_side != pre_turn_side)：
//     严禁 0px 不调用 drag_camera 就宣称“直接补转并锁对侧”，必须产生真实有效转镜 (>=480px)
//     且总净偏航严格受控 <=2020px (<=226°)，同时压缩失海扫圈空转时间（L/R 双侧对称）。
PETIT_TEST(v10_r9_uturn_still_sees_ocean_no_zero_px_fake_flip_lr) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::is_regular_file(preset_720));

    auto make_frame = [](OceanSide full_side, OceanSide corner_ocean_side) {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 1280; ++x) {
                if (full_side != OceanSide::None) {
                    const bool is_ocean = (full_side == OceanSide::Left) ? (x < 460) : (x >= 820);
                    if (is_ocean) {
                        row[x * 3 + 0] = 202;
                        row[x * 3 + 1] = 126;
                        row[x * 3 + 2] = 20;
                    } else {
                        row[x * 3 + 0] = 142;
                        row[x * 3 + 1] = 178;
                        row[x * 3 + 2] = 208;
                    }
                } else if (corner_ocean_side != OceanSide::None) {
                    // 复现星草角退步后仅在顶部一侧边角露海（ocean_ratio≈8% 且 fallback_side==opp_side），其余为草坡。
                    const bool in_corner_sea =
                        (y < 210) && ((corner_ocean_side == OceanSide::Left) ? (x < 560) : (x >= 720));
                    if (in_corner_sea) {
                        row[x * 3 + 0] = 202;
                        row[x * 3 + 1] = 126;
                        row[x * 3 + 2] = 20;
                    } else {
                        row[x * 3 + 0] = 48;
                        row[x * 3 + 1] = 148;
                        row[x * 3 + 2] = 56;
                    }
                } else {
                    row[x * 3 + 0] = 48;
                    row[x * 3 + 1] = 148;
                    row[x * 3 + 2] = 56;
                }
            }
        }
        return img;
    };

    for (const OceanSide start_side : {OceanSide::Right, OceanSide::Left}) {
        const OceanSide opp_side = (start_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct ZeroPxSim {
            int frames = 0;
            bool in_uturn = false;
            bool forced_servo_timeout = false;
            bool saw_raise_scan = false;
            bool saw_unwind_to_zero = false;
            bool saw_zero_px_fake_log = false;
            bool saw_recovery_flip_log = false;
            bool cam_down = false;
            int cam_last_x = 0;
            int cam_last_y = 0;
            double cam_pitch_dy = 0.0;
            double uturn_start_t = -1.0;
            double scan_start_t = -1.0;
            double scan_end_t = -1.0;
            double uturn_end_t = -1.0;
            double uturn_net_dx = 0.0;
            double peak_before_unwind = 0.0;
            double post_unwind_abs_dx = 0.0;
            int reported_yaw_px = -1;
        } sim;

        struct ZeroPxBackend final : public ITouchBackend {
            ZeroPxBackend(ZeroPxSim& s, RecordingClock& c) : sim_(s), clk_(c) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int ct, int x, int y, int) override {
                if (ct == VirtualJoystick::kCameraContact) {
                    sim_.cam_down = true;
                    sim_.cam_last_x = x;
                    sim_.cam_last_y = y;
                }
                return true;
            }
            bool touch_move(int ct, int x, int y, int) override {
                if (ct == VirtualJoystick::kCameraContact && sim_.cam_down) {
                    const double dx = static_cast<double>(x - sim_.cam_last_x);
                    const double dy = static_cast<double>(y - sim_.cam_last_y);
                    sim_.cam_pitch_dy += dy;
                    if (sim_.in_uturn) {
                        sim_.uturn_net_dx += dx;
                        if (!sim_.saw_raise_scan && sim_.cam_pitch_dy <= -90.0) {
                            sim_.saw_raise_scan = true;
                            sim_.scan_start_t = clk_.now_s();
                        }
                        if (sim_.saw_raise_scan && sim_.scan_end_t < 0.0 && sim_.cam_pitch_dy >= 0.0) {
                            sim_.scan_end_t = clk_.now_s();
                        }
                        if (!sim_.saw_unwind_to_zero) {
                            sim_.peak_before_unwind = std::max(sim_.peak_before_unwind, std::abs(sim_.uturn_net_dx));
                            // r71 half_turn_px=760px：当 SmoothTurnServo 转到 ~260px (~34% < 80%) 时推进模拟时钟越过 5.0s 超时退出，
                            // 制造未转足进入 scan_360 + 原地补转/回正恢复的精确复现路径。
                            if (!sim_.forced_servo_timeout && sim_.peak_before_unwind >= 260.0) {
                                sim_.forced_servo_timeout = true;
                                clk_.advance(5.1);
                            }
                            if (sim_.saw_raise_scan && sim_.peak_before_unwind >= 220.0 &&
                                std::abs(sim_.uturn_net_dx) <= 45.0) {
                                sim_.saw_unwind_to_zero = true;
                                sim_.post_unwind_abs_dx = 0.0;
                            }
                        } else {
                            sim_.post_unwind_abs_dx += std::abs(dx);
                        }
                    }
                    sim_.cam_last_x = x;
                    sim_.cam_last_y = y;
                }
                return true;
            }
            bool touch_up(int ct) override {
                if (ct == VirtualJoystick::kCameraContact) {
                    sim_.cam_down = false;
                }
                return true;
            }
            ZeroPxSim& sim_;
            RecordingClock& clk_;
        } backend(sim, clock);

        struct ZeroPxFrames final : public IFrameSource {
            ZeroPxFrames(OceanSide start_s, OceanSide opp_s, ZeroPxSim& s, RecordingClock& c,
                         std::function<Image(OceanSide, OceanSide)> mk)
                : start_(start_s), opp_(opp_s), sim_(s), clk_(c), mk_(std::move(mk)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                if (!sim_.in_uturn) {
                    return Result<Image>::success(mk_(f < 2 ? start_ : OceanSide::None, OceanSide::None));
                }
                if (sim_.saw_raise_scan && sim_.scan_end_t < 0.0) {
                    // scan_360 期间持续无海，按真机 ~0.45s/帧（含 ONNX 推理+截屏）推进验证 max_sweep_s=2.8s 快速结束。
                    clk_.advance(0.45);
                    return Result<Image>::success(mk_(OceanSide::None, OceanSide::None));
                }
                if (sim_.scan_end_t > 0.0) {
                    // scan_360 结束后：先呈现对侧角落露海（触发闭环补转路径）；
                    // 仅在后端实发 >=340px (r71 760px 半圈标定下的 kMinEffectiveTurnPx) 真实转镜后才切为完整对侧开阔海岸使闭环收敛。
                    if (sim_.post_unwind_abs_dx >= 340.0) {
                        return Result<Image>::success(mk_(opp_, OceanSide::None));
                    }
                    return Result<Image>::success(mk_(OceanSide::None, opp_));
                }
                return Result<Image>::success(mk_(OceanSide::None, OceanSide::None));
            }
            OceanSide start_;
            OceanSide opp_;
            ZeroPxSim& sim_;
            RecordingClock& clk_;
            std::function<Image(OceanSide, OceanSide)> mk_;
        } frames(start_side, opp_side, sim, clock, make_frame);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (l.find("视野内彻底无海面") != std::string::npos) {
                sim.in_uturn = true;
                sim.uturn_start_t = clock.now_s();
                sim.uturn_net_dx = 0.0;
                sim.peak_before_unwind = 0.0;
                sim.cam_pitch_dy = 0.0;
            }
            if (l.find("净偏航 0px≈0°") != std::string::npos &&
                l.find("直接补转并锁") != std::string::npos) {
                sim.saw_zero_px_fake_log = true;
            }
            if (l.find("跳过地图寻路直接补转并锁") != std::string::npos ||
                l.find("原地直接补转完成 180° 掉头") != std::string::npos ||
                l.find("海岸掉头完成（") != std::string::npos) {
                sim.saw_recovery_flip_log = true;
                sim.in_uturn = false;
                sim.uturn_end_t = clock.now_s();
                const std::string s(l);
                const auto p = s.find("净偏航 ");
                if (p != std::string::npos) {
                    const std::size_t ns = p + std::string("净偏航 ").size();
                    const auto pe = s.find("px", ns);
                    if (pe != std::string::npos) {
                        sim.reported_yaw_px = std::stoi(s.substr(ns, pe - ns));
                    }
                }
            }
        };
        ctx.is_stopping = [&]() {
            return sim.frames >= 320 || sim.saw_recovery_flip_log || sim.saw_zero_px_fake_log;
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_FALSE(sim.saw_zero_px_fake_log);
        EXPECT_TRUE(sim.saw_recovery_flip_log);
        // r71 多指原地 180° 补转 (760px) 严禁 0px 假翻侧，实发净偏航必须落在 [480, 2020] 区间。
        EXPECT_TRUE(sim.reported_yaw_px >= 480 && sim.reported_yaw_px <= 2020);
        EXPECT_TRUE(std::abs(sim.uturn_net_dx) <= 2050.0);
        // 验证 scan_360 失海兜底本身被严格压缩在 <5.0s 内（彻底消灭原 32 步 >12s 空转），
        // 且扣除人为注入的 5.1s Servo 超时跳跃后整次掉头+回正+闭环补转总耗时 <12.0s。
        EXPECT_TRUE(sim.scan_end_t > sim.scan_start_t && (sim.scan_end_t - sim.scan_start_t) < 5.0);
        EXPECT_TRUE(sim.uturn_end_t > sim.uturn_start_t && (sim.uturn_end_t - sim.uturn_start_t - 5.1) < 12.0);
    }
}

// 28. R9 根因 2a 纯合成离线回归：
//     place_stag 命中时：
//     A) vis_sprinting_now==true（黄圈常亮证明左摇杆未断触）且无巨石 -> 严禁徒劳重按并清空 place_history，0 重按 <8.0s 脱困；
//     B) vis_sprinting_now==false 但近 4.5s..5.5s (∈(3.5s, 6.5s] 扩大窗) 内有夜间蓝灰真礁压力 ->
//        严禁浪费重按清空 place_history，0 重按 <8.0s 脱困（并同步验证 S≈140 夜间石板蓝灰礁石被正确检出）。
// 29. R9 根因 2b 纯合成离线回归：
//     A) place_reseated_since_progress==true 后在拍岸白浪假 mot/shift 干扰 + ORB 中间帧失配下，
//        >=4.0s 无真实 ORB 进展必须触发硬墙钟熔断脱困（<8.0s，绝不拖至 11.4s 或 38s）；
//     B) dt_wall>=6.0s 且累计推杆时间 dt_w 显著低于墙钟时，a4_hard_floor 直接受真实墙钟约束跳过重按 (<8.0s)；
//     C) 正常高速巡海推进 >=9.0s 持续 0 误触发、0 假掉头。
PETIT_TEST(v10_r9_post_reseat_hard_wall_fuse_and_normal_cruise_zero_fp) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::is_regular_file(preset_720));

    struct Mark { int x, y, w, h; std::uint8_t b, g, r; };
    static constexpr Mark kMarks[] = {
        {640, 155, 38, 28, 76, 94, 118},  {725, 190, 50, 32, 62, 80, 104},
        {815, 150, 32, 40, 88, 106, 130}, {895, 198, 52, 28, 56, 74, 98},
        {665, 255, 44, 34, 70, 88, 112},  {760, 272, 30, 26, 94, 112, 136},
        {845, 248, 46, 36, 60, 78, 102},  {930, 260, 34, 42, 82, 100, 124},
        {635, 338, 50, 30, 66, 84, 108},  {730, 355, 38, 34, 90, 108, 132},
        {820, 335, 32, 42, 54, 72, 96},   {905, 348, 44, 28, 74, 92, 116},
        {675, 425, 40, 32, 80, 98, 122},  {780, 438, 52, 26, 64, 82, 106},
        {875, 422, 34, 36, 86, 104, 128}, {705, 495, 42, 28, 58, 76, 100},
    };

    auto draw_pushed_joy = [](Image& img, Point center, double scale) {
        const double s = std::max(0.25, scale);
        const Point thumb{center.x, center.y - static_cast<int>(std::lround(120.0 * s))};
        const int rl = static_cast<int>(std::ceil(32.0 * s));
        for (int y = std::max(0, thumb.y - rl); y < std::min(img.height(), thumb.y + rl + 1); ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = std::max(0, thumb.x - rl); x < std::min(img.width(), thumb.x + rl + 1); ++x) {
                if (std::hypot(static_cast<double>(x - thumb.x), static_cast<double>(y - thumb.y)) / s <= 29.0) {
                    row[x * 3 + 0] = 208;
                    row[x * 3 + 1] = 208;
                    row[x * 3 + 2] = 208;
                }
            }
        }
    };

    // 子测 A：place_reseated_since_progress==true 后叠加拍岸白浪高 mot/MAD 与 ORB 失配 -> >=4.0s 硬墙钟熔断 (<8.0s)
    {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct FuseSim {
            int frames = 0;
            double walk_start_t = -1.0;
            double reseat_t = -1.0;
            double fuse_t = -1.0;
        } sim;

        struct FuseBackend final : public ITouchBackend {
            FuseBackend(FuseSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int ct, int, int, int) override {
                if (ct == VirtualJoystick::kMoveContact && sim_.walk_start_t < 0.0) {
                    sim_.walk_start_t = clk_.now_s();
                }
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            FuseSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct FuseFrames final : public IFrameSource {
            FuseFrames(const CoordMapper& m, FuseSim& s, std::function<void(Image&, Point, double)> dj)
                : mapper_(m), sim_(s), dj_(std::move(dj)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                Image img(1280, 720, PixelFormat::BGR24, 0);
                const std::uint8_t surf = static_cast<std::uint8_t>((f % 2 == 0) ? 248 : 194);
                const int shimmer = ((f * 17) % 39) - 19; // 高陆地光影脉动屏蔽 land_stationary 与 mot<thr
                for (int y = 0; y < 720; ++y) {
                    std::uint8_t* row = img.row(y);
                    for (int x = 0; x < 1280; ++x) {
                        if (x < 500) {
                            row[x * 3 + 0] = static_cast<std::uint8_t>((f % 2 == 0) ? 202 : 170);
                            row[x * 3 + 1] = static_cast<std::uint8_t>((f % 2 == 0) ? 132 : 98);
                            row[x * 3 + 2] = 20;
                        } else if (x < 580) {
                            row[x * 3 + 0] = surf;
                            row[x * 3 + 1] = surf;
                            row[x * 3 + 2] = static_cast<std::uint8_t>(std::max(0, static_cast<int>(surf) - 6));
                        } else {
                            row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(164 + shimmer, 0, 255));
                            row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(184 + shimmer, 0, 255));
                            row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(202 + shimmer, 0, 255));
                        }
                    }
                }
                // 重按前绘制静态地标确保首次 place_stag 触发重按；重按后隐藏地标模拟斜顶晃动 ORB 失配，
                // 验证 post_reseat 硬墙钟熔断绝不被拍岸白浪高 mot/MAD 豁免，4.0s 准时熔断！
                if (sim_.reseat_t < 0.0) {
                    for (const auto& mk : kMarks) {
                        img.fill_rect_bgr({mk.x, mk.y, mk.w, mk.h}, mk.b, mk.g, mk.r);
                        img.fill_rect_bgr({mk.x + 6, mk.y + 5, mk.w / 3, mk.h / 3},
                                          static_cast<std::uint8_t>(std::min(255, mk.b + 48)),
                                          static_cast<std::uint8_t>(std::min(255, mk.g + 48)),
                                          static_cast<std::uint8_t>(std::min(255, mk.r + 48)));
                    }
                }
                dj_(img, mapper_.point("joystick_center"), mapper_.scale());
                draw_sprint_button_overlay(img, mapper_.point("sprint_button"), mapper_.scale(), false);
                return Result<Image>::success(std::move(img));
            }
            const CoordMapper& mapper_;
            FuseSim& sim_;
            std::function<void(Image&, Point, double)> dj_;
        } frames(mapper, sim, draw_pushed_joy);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (sim.reseat_t < 0.0 && l.find("视觉地标检出原地零推进") != std::string::npos) {
                sim.reseat_t = clock.now_s();
            }
            if (sim.fuse_t < 0.0 && l.find("重按后墙钟") != std::string::npos) {
                sim.fuse_t = clock.now_s();
            }
        };
        ctx.is_stopping = [&]() {
            return sim.frames >= 280 || (sim.fuse_t > 0.0 && (clock.now_s() - sim.fuse_t) >= 0.4) ||
                   (sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 12.0);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.walk_start_t > 0.0);
        EXPECT_TRUE(sim.reseat_t > sim.walk_start_t && (sim.reseat_t - sim.walk_start_t) < 3.6);
        EXPECT_TRUE(sim.fuse_t >= sim.reseat_t + 3.9 && (sim.fuse_t - sim.reseat_t) < 5.0);
        EXPECT_TRUE((sim.fuse_t - sim.walk_start_t) < 8.0);
    }

    // 子测 B：dt_wall>=6.0s 而累计推杆时间 dt_w 明显偏低（模拟原 0.55*dt_wall 迟滞致 11.4s 漏判）：
    // 真实墙钟一到 6.0s+ 且纵向推进 <=12px/s，a4_hard_floor 必须立刻跳过重按直接强制脱困 (<8.0s)！
    {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct WallFloorSim {
            int frames = 0;
            double walk_start_t = -1.0;
            int reseat_logs = 0;
            bool saw_place_escape = false;
            double escape_t = -1.0;
            bool injected_wall_gap = false;
        } sim;

        struct WallFloorBackend final : public ITouchBackend {
            WallFloorBackend(WallFloorSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int ct, int, int, int) override {
                if (ct == VirtualJoystick::kMoveContact && sim_.walk_start_t < 0.0) {
                    sim_.walk_start_t = clk_.now_s();
                }
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            WallFloorSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct WallFloorFrames final : public IFrameSource {
            WallFloorFrames(const CoordMapper& m, RecordingClock& c, WallFloorSim& s,
                            std::function<void(Image&, Point, double)> dj)
                : mapper_(m), clk_(c), sim_(s), dj_(std::move(dj)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                double el = (sim_.walk_start_t > 0.0) ? (clk_.now_s() - sim_.walk_start_t) : 0.0;
                // 写入初始锚点 (el≈1.4s) 后推进一段真实墙钟间隙 (3.5s)，使 dt_wall≈6.3s 而 dt_w≈3.2s，
                // 在旧代码 eff_dt=max(3.2, 0.55*6.3)=3.46s 下根本达不到 a4_hard_floor (6.0s)，会误重按拖延至 11.4s！
                if (!sim_.injected_wall_gap && el >= 2.0) {
                    sim_.injected_wall_gap = true;
                    clk_.advance(3.6);
                    el = clk_.now_s() - sim_.walk_start_t;
                }
                Image img(1280, 720, PixelFormat::BGR24, 0);
                const std::uint8_t surf = static_cast<std::uint8_t>((f % 2 == 0) ? 246 : 196);
                const int shimmer = (f % 2 == 0) ? 10 : -10;
                for (int y = 0; y < 720; ++y) {
                    std::uint8_t* row = img.row(y);
                    for (int x = 0; x < 1280; ++x) {
                        if (x < 500) {
                            row[x * 3 + 0] = static_cast<std::uint8_t>((f % 2 == 0) ? 200 : 172);
                            row[x * 3 + 1] = static_cast<std::uint8_t>((f % 2 == 0) ? 130 : 100);
                            row[x * 3 + 2] = 20;
                        } else if (x < 580) {
                            row[x * 3 + 0] = surf;
                            row[x * 3 + 1] = surf;
                            row[x * 3 + 2] = static_cast<std::uint8_t>(std::max(0, static_cast<int>(surf) - 6));
                        } else {
                            row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(164 + shimmer, 0, 255));
                            row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(184 + shimmer, 0, 255));
                            row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(202 + shimmer, 0, 255));
                        }
                    }
                }
                if (el < 1.50 || el >= 6.30) {
                    const int ox = (el >= 6.30) ? 44 : 0;
                    const int oy = (el >= 6.30) ? 16 : 0;
                    for (const auto& mk : kMarks) {
                        img.fill_rect_bgr({mk.x + ox, mk.y + oy, mk.w, mk.h}, mk.b, mk.g, mk.r);
                        img.fill_rect_bgr({mk.x + ox + 6, mk.y + oy + 5, mk.w / 3, mk.h / 3},
                                          static_cast<std::uint8_t>(std::min(255, mk.b + 48)),
                                          static_cast<std::uint8_t>(std::min(255, mk.g + 48)),
                                          static_cast<std::uint8_t>(std::min(255, mk.r + 48)));
                    }
                }
                dj_(img, mapper_.point("joystick_center"), mapper_.scale());
                draw_sprint_button_overlay(img, mapper_.point("sprint_button"), mapper_.scale(), false);
                return Result<Image>::success(std::move(img));
            }
            const CoordMapper& mapper_;
            RecordingClock& clk_;
            WallFloorSim& sim_;
            std::function<void(Image&, Point, double)> dj_;
        } frames(mapper, clock, sim, draw_pushed_joy);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (l.find("视觉地标检出原地零推进") != std::string::npos) ++sim.reseat_logs;
            if (l.find("视觉地标持续未前进") != std::string::npos) {
                sim.saw_place_escape = true;
                if (sim.escape_t < 0.0) sim.escape_t = clock.now_s();
            }
        };
        ctx.is_stopping = [&]() {
            return sim.frames >= 260 || (sim.escape_t > 0.0 && (clock.now_s() - sim.escape_t) >= 0.4) ||
                   (sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 10.0);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.walk_start_t > 0.0);
        EXPECT_EQ(sim.reseat_logs, 0);
        EXPECT_TRUE(sim.saw_place_escape);
        EXPECT_TRUE(sim.escape_t > sim.walk_start_t && (sim.escape_t - sim.walk_start_t) < 8.0);
    }

    // 子测 C：正常高速推进（110 px/s 向下滚动 + continuous_sprint=true）持续 >=9.0s，0 次误触发与 0 假掉头！
    {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct CruiseSim {
            int frames = 0;
            double walk_start_t = -1.0;
            int fuse_or_place_logs = 0;
        } sim;

        struct CruiseBackend final : public ITouchBackend {
            CruiseBackend(CruiseSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int ct, int, int, int) override {
                if (ct == VirtualJoystick::kMoveContact && sim_.walk_start_t < 0.0) {
                    sim_.walk_start_t = clk_.now_s();
                }
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            CruiseSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct CruiseFrames final : public IFrameSource {
            CruiseFrames(const CoordMapper& m, const RecordingClock& c, CruiseSim& s,
                         std::function<void(Image&, Point, double)> dj)
                : mapper_(m), clk_(c), sim_(s), dj_(std::move(dj)) {}
            Result<Image> capture() override {
                ++sim_.frames;
                const double el = (sim_.walk_start_t > 0.0) ? (clk_.now_s() - sim_.walk_start_t) : 0.0;
                Image img(1280, 720, PixelFormat::BGR24, 0);
                for (int y = 0; y < 720; ++y) {
                    std::uint8_t* row = img.row(y);
                    for (int x = 0; x < 1280; ++x) {
                        if (x < 500) {
                            row[x * 3 + 0] = 196; row[x * 3 + 1] = 124; row[x * 3 + 2] = 20;
                        } else {
                            row[x * 3 + 0] = 164; row[x * 3 + 1] = 184; row[x * 3 + 2] = 202;
                        }
                    }
                }
                const int dy_scroll = static_cast<int>(std::lround(el * 110.0));
                const int dx_curve = static_cast<int>(std::lround(12.0 * std::sin(el * 0.85)));
                for (const auto& mk : kMarks) {
                    const int my = 80 + ((mk.y - 80 + dy_scroll) % 520);
                    const int mx = std::clamp(mk.x + dx_curve, 560, 1140);
                    img.fill_rect_bgr({mx, my, mk.w, mk.h}, mk.b, mk.g, mk.r);
                    img.fill_rect_bgr({mx + 6, my + 5, mk.w / 3, mk.h / 3},
                                      static_cast<std::uint8_t>(std::min(255, mk.b + 48)),
                                      static_cast<std::uint8_t>(std::min(255, mk.g + 48)),
                                      static_cast<std::uint8_t>(std::min(255, mk.r + 48)));
                }
                dj_(img, mapper_.point("joystick_center"), mapper_.scale());
                draw_sprint_button_overlay(img, mapper_.point("sprint_button"), mapper_.scale(), true);
                return Result<Image>::success(std::move(img));
            }
            const CoordMapper& mapper_;
            const RecordingClock& clk_;
            CruiseSim& sim_;
            std::function<void(Image&, Point, double)> dj_;
        } frames(mapper, clock, sim, draw_pushed_joy);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (l.find("视觉地标持续未前进") != std::string::npos ||
                l.find("重按后墙钟") != std::string::npos) {
                ++sim.fuse_or_place_logs;
            }
        };
        ctx.is_stopping = [&]() {
            return sim.frames >= 280 || (sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 9.2);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(res.turnarounds, 0);
        EXPECT_EQ(sim.fuse_or_place_logs, 0);
        EXPECT_TRUE(sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 9.0);
    }
}

PETIT_TEST(v10_r10_deadcode_revived_peek_and_return_seaward_when_glide_true) {
    // R10 根因 1 纯合成回归：
    // 失海且 evaluate_bridge_glide 置 glide.should_glide==true 时（非真草/雪内陆），
    // 第 1..2 拍向海轻偏探视 (peek_sea_dx) 与第 3 拍向海切入归岸 (return_seaward_after_bypass)
    // 必须真实执行并重连海岸线（不再被 !glide.should_glide 锁死导致 1.5s 内误掉头）。
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::exists(preset_720));

    auto make_ocean_frame = [](OceanSide side) {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 1280; ++x) {
                const bool is_ocean = (side == OceanSide::Left) ? (x < 570) : (x >= 710);
                if (is_ocean) {
                    row[x * 3 + 0] = 205; row[x * 3 + 1] = 132; row[x * 3 + 2] = 24;
                } else {
                    row[x * 3 + 0] = 152; row[x * 3 + 1] = 186; row[x * 3 + 2] = 212;
                }
            }
        }
        return img;
    };
    auto make_dry_sand_frame = []() {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 1280; ++x) {
                row[x * 3 + 0] = 150; row[x * 3 + 1] = 184; row[x * 3 + 2] = 210;
            }
        }
        return img;
    };

    // 前置证明：纯干沙滩丢海帧下 evaluate_bridge_glide 确实置 should_glide == true（旧版死代码触发前提）。
    {
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());
        const auto sc_sand = segment_coastal_scene(make_dry_sand_frame().view(), nullptr, &mapper, false);
        const auto coast_sand = analyze_coastline(sc_sand.ocean.mask_small.view(), OceanSide::Left, 165.0);
        const auto glide = evaluate_bridge_glide(coast_sand, std::optional<double>(570.0));
        EXPECT_TRUE(glide.should_glide);
        EXPECT_TRUE(glide.coast_lost);
    }

    // 子测 A（第 1..2 拍 peek_sea_dx 探视即找回海面）+ 子测 B（第 3 拍 return_seaward_after_bypass 切回海岸），L/R 对称覆盖。
    for (const bool require_tick3_return : {false, true}) {
        for (const OceanSide side : {OceanSide::Left, OceanSide::Right}) {
            RecordingClock clock;
            CoordMapper mapper(1280, 720);
            EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

            struct Sim {
                OceanSide side = OceanSide::Left;
                bool require_tick3 = false;
                int frames = 0;
                bool lost_injected = false;
                bool recovered = false;
                int seaward_peek_drags = 0;
                int return_seaward_logs = 0;
                bool in_return_seaward = false;
                int cam_start_x = 0;
                bool cam_down = false;
                int move_x = 0;
                int move_y = 0;
                bool move_down = false;
                double recovered_t = -1.0;
            } sim;
            sim.side = side;
            sim.require_tick3 = require_tick3_return;

            struct Backend final : public ITouchBackend {
                Backend(Sim& s, const CoordMapper& m, const RecordingClock& c) : sim_(s), mapper_(m), clk_(c) {}
                bool click(int, int, int, int) override { return true; }
                bool swipe(int x0, int, int x1, int, int, int, int) override {
                    on_cam_drag(x1 - x0);
                    return true;
                }
                bool touch_down(int ct, int x, int y, int) override {
                    if (ct == VirtualJoystick::kCameraContact) {
                        sim_.cam_down = true;
                        sim_.cam_start_x = x;
                    } else if (ct == VirtualJoystick::kMoveContact) {
                        sim_.move_down = true;
                        sim_.move_x = x;
                        sim_.move_y = y;
                    }
                    return true;
                }
                bool touch_move(int ct, int x, int y, int) override {
                    if (ct == VirtualJoystick::kCameraContact && sim_.cam_down) {
                        on_cam_drag(x - sim_.cam_start_x);
                    } else if (ct == VirtualJoystick::kMoveContact) {
                        sim_.move_x = x;
                        sim_.move_y = y;
                        check_seaward_move();
                    }
                    return true;
                }
                bool touch_up(int ct) override {
                    if (ct == VirtualJoystick::kCameraContact) sim_.cam_down = false;
                    if (ct == VirtualJoystick::kMoveContact) sim_.move_down = false;
                    return true;
                }
                void on_cam_drag(int dx) {
                    if (!sim_.lost_injected || sim_.recovered) return;
                    const bool seaward = (sim_.side == OceanSide::Left) ? (dx <= -80) : (dx >= 80);
                    if (seaward) {
                        ++sim_.seaward_peek_drags;
                        if (!sim_.require_tick3) {
                            sim_.recovered = true;
                            sim_.recovered_t = clk_.now_s();
                        }
                    }
                }
                void check_seaward_move() {
                    if (!sim_.lost_injected || sim_.recovered || !sim_.require_tick3 || !sim_.in_return_seaward) return;
                    const Point jc = mapper_.point("joystick_center");
                    const int dx = sim_.move_x - jc.x;
                    const bool seaward = (sim_.side == OceanSide::Left) ? (dx <= -25) : (dx >= 25);
                    if (seaward) {
                        sim_.recovered = true;
                        sim_.recovered_t = clk_.now_s();
                    }
                }
                Sim& sim_;
                const CoordMapper& mapper_;
                const RecordingClock& clk_;
            } backend(sim, mapper, clock);

            struct Frames final : public IFrameSource {
                Frames(Sim& s, const CoordMapper& m, Image ocean_f, Image sand_f)
                    : sim_(s), mapper_(m), ocean_(std::move(ocean_f)), sand_(std::move(sand_f)) {}
                Result<Image> capture() override {
                    ++sim_.frames;
                    if (sim_.frames >= 5 && !sim_.recovered) {
                        sim_.lost_injected = true;
                    }
                    Image img = (sim_.lost_injected && !sim_.recovered) ? sand_.clone() : ocean_.clone();
                    draw_sprint_button_overlay(img, mapper_.point("sprint_button"), mapper_.scale(), false);
                    return Result<Image>::success(std::move(img));
                }
                Sim& sim_;
                const CoordMapper& mapper_;
                Image ocean_;
                Image sand_;
            } frames(sim, mapper, make_ocean_frame(side), make_dry_sand_frame());

            TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
            AlwaysIdleHudProbe hud;
            TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &touch;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.log = [&](std::string_view l) {
                if (l.find("主动向海侧/浅滩切入重锁海岸") != std::string::npos ||
                    l.find("向深水侧轻切重锁水线") != std::string::npos) {
                    ++sim.return_seaward_logs;
                    sim.in_return_seaward = true;
                }
            };
            ctx.is_stopping = [&]() {
                return sim.frames >= 80 ||
                       (sim.recovered && sim.recovered_t > 0.0 && (clock.now_s() - sim.recovered_t) >= 0.8);
            };

            const auto res = run_coastal_fishing_from_json(
                ctx,
                R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
            EXPECT_TRUE(sim.lost_injected);
            EXPECT_TRUE(sim.recovered);
            EXPECT_TRUE(sim.seaward_peek_drags >= 1);
            if (require_tick3_return) {
                EXPECT_TRUE(sim.return_seaward_logs >= 1);
            }
            EXPECT_EQ(res.turnarounds, 0);
        }
    }
}

PETIT_TEST(v10_r10_night_cool_sand_vs_true_inland_star_grass_and_snow) {
    // R10 根因 2 纯合成回归：
    // 1) 夜间冷蓝灰平滑干沙滩 -> beach_sand_ratio >= 0.45，失海原因为 LowOceanRatio（严禁误判 InlandNoWater）；
    // 2) 夜间青绿星草内陆谷（青绿暗草 + 黄星簇）、白天真绿草、纯雪地 -> 精准判 InlandNoWater 并快速触发 180° 折返！
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::exists(preset_720));
    CoordMapper mapper(1280, 720);
    EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

    auto make_night_cool_sand = []() {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 1280; ++x) {
                const double t = static_cast<double>(y) / 720.0;
                row[x * 3 + 0] = static_cast<std::uint8_t>(std::lround(112.0 - 14.0 * t));
                row[x * 3 + 1] = static_cast<std::uint8_t>(std::lround(96.0 - 12.0 * t));
                row[x * 3 + 2] = static_cast<std::uint8_t>(std::lround(88.0 - 10.0 * t));
            }
        }
        return img;
    };

    auto make_night_star_grass_valley = []() {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 1280; ++x) {
                // 夜间树林星草谷底色：青绿冷色草地（H≈94, B≈94, G≈92, R≈48）
                row[x * 3 + 0] = 94;
                row[x * 3 + 1] = 92;
                row[x * 3 + 2] = 48;
            }
        }
        // 在安全中心与双侧散落发光黄星地被簇（BGR=42,188,225），L/R 完全对称
        const int star_xs[] = {240, 420, 560, 720, 860, 1040};
        const int star_ys[] = {210, 320, 440, 530};
        for (int sy : star_ys) {
            for (int sx : star_xs) {
                img.fill_rect_bgr({sx - 18, sy - 14, 36, 28}, 42, 188, 225);
            }
        }
        return img;
    };

    auto make_sunny_green_grass = []() {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        img.fill_rect_bgr({0, 0, 1280, 720}, 44, 152, 68);
        return img;
    };

    auto make_snow_inland = []() {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        img.fill_rect_bgr({0, 0, 1280, 720}, 232, 232, 232);
        return img;
    };

    // 1) 夜间冷蓝灰干沙滩：beach_sand_ratio 高且绝不误判 InlandNoWater
    for (const OceanSide side : {OceanSide::Left, OceanSide::Right}) {
        const Image night_sand = make_night_cool_sand();
        const CoastalSceneSegment sc = segment_coastal_scene(night_sand.view(), nullptr, &mapper, false);
        EXPECT_TRUE(sc.beach_sand_ratio >= 0.45);
        EXPECT_TRUE(sc.inland_grass_ratio < 0.05);
        EXPECT_TRUE(sc.inland_snow_ratio < 0.05);

        petit::coastal::CoastalContourTracker tracker(petit::coastal::PatrolTrackerConfig::tight_shore());
        tracker.reset(side);
        const auto dec = tracker.step_from_scene(sc, {}, {}, &mapper);
        EXPECT_TRUE(dec.ocean_lost);
        EXPECT_TRUE(dec.ocean_lost_reason != petit::coastal::CoastalOceanLostReason::InlandNoWater);
    }

    // 1b) 通用防误报回归：白天/黄昏近岸翠绿浅海 (H≈84, S≈130, V≈120) + 暖灰米黄沙滩/木板 (S≈100, V≈125, R-B≈48)
    //     严禁被 is_night_star_grass_inland 误判为夜间星草内陆（否则整片浅海被计入 grass>=40% 触发 deep_inland 误杀）。
    {
        Image daytime_emerald_shore(1280, 720, PixelFormat::BGR24, 0);
        daytime_emerald_shore.fill_bgr(145, 175, 198); // 上半屏明亮沙滩/海天背景 (V≈198)
        daytime_emerald_shore.fill_rect_bgr({0, 260, 1280, 280}, 106, 122, 62); // 近岸翠绿浅海 (H≈84, S≈125, V≈122)
        daytime_emerald_shore.fill_rect_bgr({0, 540, 1280, 180}, 74, 114, 124); // 低饱和暖米黄沙滩/木板 (S≈103, V≈124, R-B=50)
        const CoastalSceneSegment sc_day = segment_coastal_scene(daytime_emerald_shore.view(), nullptr, &mapper, false);
        EXPECT_TRUE(sc_day.inland_grass_ratio < 0.10);
    }

    // 1c) 通用连通海域核心门控回归：ONNX 海面掩膜中与真实蓝/青深海无缝连通的黄昏金绿浅海 (H≈42, BGR=75,160,123)
    //     必须完整保留不挖空且不计入 inland_grass_ratio；被沙滩隔离的孤立纯绿草坪误检块仍必须剔除。
    {
        Image sunset_bay(1280, 720, PixelFormat::BGR24, 0);
        sunset_bay.fill_bgr(48, 86, 146); // 下半屏黄昏暖橙湿沙滩
        sunset_bay.fill_rect_bgr({0, 0, 640, 360}, 75, 160, 123);   // 左上黄昏金绿浅海 (H=42)
        sunset_bay.fill_rect_bgr({640, 0, 640, 360}, 125, 118, 68); // 右上真实青蓝深海
        sunset_bay.fill_rect_bgr({80, 500, 260, 140}, 44, 152, 68); // 沙滩下方孤立纯绿草坪

        petit::CoastalSegResult cseg{};
        cseg.ocean_mask = Image(320, 180, 1, 0);
        cseg.pier_mask = Image(320, 180, 1, 0);
        // 连续海面分量（覆盖整个上半屏：左上金绿浅海 + 右上深海）
        for (int y = 0; y < 90; ++y) {
            std::uint8_t* r = cseg.ocean_mask.row(y);
            std::fill_n(r, 320, std::uint8_t{255});
        }
        // 孤立假绿草误检分量（被沙滩隔开的底部纯绿块）
        for (int y = 125; y < 160; ++y) {
            std::uint8_t* r = cseg.ocean_mask.row(y);
            std::fill_n(r + 20, 65, std::uint8_t{255});
        }
        const CoastalSceneSegment sc_sun =
            petit::build_coastal_scene_from_onnx_seg(sunset_bay.view(), cseg, &mapper, nullptr);
        EXPECT_TRUE(sc_sun.ocean.ocean_ratio >= 0.42);
        EXPECT_TRUE(sc_sun.inland_grass_ratio < 0.15);
        // 孤立草坪误检分量必须已被剔除（不再留在 ocean_mask 中）
        EXPECT_EQ(sc_sun.ocean.mask_small.row(140)[45], std::uint8_t{0});
        // 连通黄昏金绿浅海必须保留在 ocean_mask 中（避开左上备忘录 HUD 屏蔽区 x<100,y<92）
        EXPECT_EQ(sc_sun.ocean.mask_small.row(60)[120], std::uint8_t{255});
    }

    // 2) 夜间星草谷、晴天绿草、雪地内陆：全部可靠判 InlandNoWater，且夜间星草谷不误标 tidal_flat
    for (const OceanSide side : {OceanSide::Left, OceanSide::Right}) {
        const Image star_grass = make_night_star_grass_valley();
        const CoastalSceneSegment sc_star = segment_coastal_scene(star_grass.view(), nullptr, &mapper, false);
        EXPECT_FALSE(sc_star.on_tidal_flat);
        EXPECT_TRUE(sc_star.tidal_ratio < 0.05);
        EXPECT_TRUE(sc_star.inland_grass_ratio >= 0.30);
        {
            petit::coastal::CoastalContourTracker trk(petit::coastal::PatrolTrackerConfig::tight_shore());
            trk.reset(side);
            const auto dec = trk.step_from_scene(sc_star, {}, {}, &mapper);
            EXPECT_TRUE(dec.ocean_lost);
            EXPECT_EQ(static_cast<int>(dec.ocean_lost_reason),
                      static_cast<int>(petit::coastal::CoastalOceanLostReason::InlandNoWater));
        }

        const CoastalSceneSegment sc_green = segment_coastal_scene(make_sunny_green_grass().view(), nullptr, &mapper, false);
        EXPECT_TRUE(sc_green.inland_grass_ratio >= 0.50);
        {
            petit::coastal::CoastalContourTracker trk(petit::coastal::PatrolTrackerConfig::tight_shore());
            trk.reset(side);
            const auto dec = trk.step_from_scene(sc_green, {}, {}, &mapper);
            EXPECT_EQ(static_cast<int>(dec.ocean_lost_reason),
                      static_cast<int>(petit::coastal::CoastalOceanLostReason::InlandNoWater));
        }

        const CoastalSceneSegment sc_snow = segment_coastal_scene(make_snow_inland().view(), nullptr, &mapper, false);
        EXPECT_TRUE(sc_snow.inland_snow_ratio >= 0.50);
        {
            petit::coastal::CoastalContourTracker trk(petit::coastal::PatrolTrackerConfig::tight_shore());
            trk.reset(side);
            const auto dec = trk.step_from_scene(sc_snow, {}, {}, &mapper);
            EXPECT_EQ(static_cast<int>(dec.ocean_lost_reason),
                      static_cast<int>(petit::coastal::CoastalOceanLostReason::InlandNoWater));
        }
    }

    // 3) 端到端巡逻反例验证：踏入夜间星草内陆谷（L/R）快速触发 completely_inland 180° 折返
    for (const OceanSide side : {OceanSide::Left, OceanSide::Right}) {
        RecordingClock clock;
        struct Sim {
            int frames = 0;
            double inland_start_t = -1.0;
            double uturn_t = -1.0;
            int inland_uturn_logs = 0;
            bool uturn_done = false;
            double yaw_accum = 0.0;
            int cam_start_x = 0;
            bool cam_down = false;
        } sim;

        struct Backend final : public ITouchBackend {
            explicit Backend(Sim& s) : sim_(s) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int x0, int, int x1, int, int, int, int) override {
                sim_.yaw_accum += std::abs(x1 - x0);
                return true;
            }
            bool touch_down(int ct, int x, int, int) override {
                if (ct == VirtualJoystick::kCameraContact) { sim_.cam_down = true; sim_.cam_start_x = x; }
                return true;
            }
            bool touch_move(int ct, int x, int, int) override {
                if (ct == VirtualJoystick::kCameraContact && sim_.cam_down) {
                    sim_.yaw_accum += std::abs(x - sim_.cam_start_x);
                    sim_.cam_start_x = x;
                }
                return true;
            }
            bool touch_up(int ct) override {
                if (ct == VirtualJoystick::kCameraContact) sim_.cam_down = false;
                return true;
            }
            Sim& sim_;
        } backend(sim);

        Image ocean_img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = ocean_img.row(y);
            for (int x = 0; x < 1280; ++x) {
                const bool is_oc = (side == OceanSide::Left) ? (x < 570) : (x >= 710);
                if (is_oc) { row[x * 3 + 0] = 200; row[x * 3 + 1] = 126; row[x * 3 + 2] = 22; }
                else { row[x * 3 + 0] = 152; row[x * 3 + 1] = 186; row[x * 3 + 2] = 212; }
            }
        }
        Image opp_ocean_img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = opp_ocean_img.row(y);
            for (int x = 0; x < 1280; ++x) {
                const bool is_oc = (side == OceanSide::Left) ? (x >= 710) : (x < 570);
                if (is_oc) { row[x * 3 + 0] = 200; row[x * 3 + 1] = 126; row[x * 3 + 2] = 22; }
                else { row[x * 3 + 0] = 152; row[x * 3 + 1] = 186; row[x * 3 + 2] = 212; }
            }
        }
        Image star_img = make_night_star_grass_valley();

        struct Frames final : public IFrameSource {
            Frames(Sim& s, const RecordingClock& c, Image oc, Image opp, Image st)
                : sim_(s), clk_(c), oc_(std::move(oc)), opp_(std::move(opp)), st_(std::move(st)) {}
            Result<Image> capture() override {
                ++sim_.frames;
                if (sim_.frames <= 4) return Result<Image>::success(oc_.clone());
                if (sim_.inland_start_t < 0.0) sim_.inland_start_t = clk_.now_s();
                if (sim_.yaw_accum >= 900.0) return Result<Image>::success(opp_.clone());
                return Result<Image>::success(st_.clone());
            }
            Sim& sim_;
            const RecordingClock& clk_;
            Image oc_;
            Image opp_;
            Image st_;
        } frames(sim, clock, std::move(ocean_img), std::move(opp_ocean_img), std::move(star_img));

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (l.find("视野内彻底无海面") != std::string::npos) {
                ++sim.inland_uturn_logs;
                if (sim.uturn_t < 0.0) sim.uturn_t = clock.now_s();
            }
            if (l.find("掉头完成") != std::string::npos ||
                l.find("新海侧锁定") != std::string::npos) {
                sim.uturn_done = true;
            }
        };
        ctx.is_stopping = [&]() {
            return sim.frames >= 160 || sim.uturn_done ||
                   (sim.uturn_t > 0.0 && (clock.now_s() - sim.uturn_t) >= 7.0);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_TRUE(sim.inland_uturn_logs >= 1);
        EXPECT_TRUE(res.turnarounds >= 1);
        EXPECT_TRUE(sim.uturn_t >= sim.inland_start_t && (sim.uturn_t - sim.inland_start_t) <= 3.5);
    }
}

PETIT_TEST(v10_r10_inland_uturn_side_lock_no_silent_rebound) {
    // R10 根因 3 纯合成回归（L->R 与 R->L 双侧验证）：
    // 无海面 do_turn_around() 完成 180° 翻侧后，即便后置复核帧瞬时为干沙滩或带原侧干扰水块，
    // L6095/L6103 也严禁把 side 静默覆写回掉头前原侧，亦不得触发多余 scan_360 回弹！
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::exists(preset_720));

    auto make_side_ocean = [](OceanSide sd) {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 1280; ++x) {
                const bool is_oc = (sd == OceanSide::Left) ? (x < 570) : (x >= 710);
                if (is_oc) { row[x * 3 + 0] = 202; row[x * 3 + 1] = 130; row[x * 3 + 2] = 24; }
                else { row[x * 3 + 0] = 152; row[x * 3 + 1] = 186; row[x * 3 + 2] = 212; }
            }
        }
        return img;
    };
    Image grass_img(1280, 720, PixelFormat::BGR24, 0);
    grass_img.fill_rect_bgr({0, 0, 1280, 720}, 44, 152, 68);
    Image dry_sand_img(1280, 720, PixelFormat::BGR24, 0);
    dry_sand_img.fill_rect_bgr({0, 0, 1280, 720}, 150, 184, 210);

    for (const bool inject_false_old_side_probe : {false, true}) {
        for (const OceanSide init_side : {OceanSide::Left, OceanSide::Right}) {
            const OceanSide new_side = (init_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
            const std::string init_cn = (init_side == OceanSide::Left) ? "海面在左侧" : "海面在右侧";
            const std::string new_cn = (new_side == OceanSide::Left) ? "海面在左侧" : "海面在右侧";

            RecordingClock clock;
            CoordMapper mapper(1280, 720);
            EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

            struct Sim {
                int frames = 0;
                double yaw_accum = 0.0;
                bool in_uturn = false;
                bool uturn_logged_done = false;
                int post_turn_probes = 0;
                int locked_new_side_logs = 0;
                int rebound_old_side_logs = 0;
                int cam_start_x = 0;
                bool cam_down = false;
                double done_t = -1.0;
            } sim;

            struct Backend final : public ITouchBackend {
                explicit Backend(Sim& s) : sim_(s) {}
                bool click(int, int, int, int) override { return true; }
                bool swipe(int x0, int, int x1, int, int, int, int) override {
                    if (sim_.in_uturn) sim_.yaw_accum += std::abs(x1 - x0);
                    return true;
                }
                bool touch_down(int ct, int x, int, int) override {
                    if (ct == VirtualJoystick::kCameraContact) { sim_.cam_down = true; sim_.cam_start_x = x; }
                    return true;
                }
                bool touch_move(int ct, int x, int, int) override {
                    if (ct == VirtualJoystick::kCameraContact && sim_.cam_down) {
                        if (sim_.in_uturn) sim_.yaw_accum += std::abs(x - sim_.cam_start_x);
                        sim_.cam_start_x = x;
                    }
                    return true;
                }
                bool touch_up(int ct) override {
                    if (ct == VirtualJoystick::kCameraContact) sim_.cam_down = false;
                    return true;
                }
                Sim& sim_;
            } backend(sim);

            struct Frames final : public IFrameSource {
                Frames(Sim& s, bool false_old, Image init_oc, Image new_oc, Image gr, Image sand)
                    : sim_(s), false_old_(false_old), init_oc_(std::move(init_oc)), new_oc_(std::move(new_oc)),
                      gr_(std::move(gr)), sand_(std::move(sand)) {}
                Result<Image> capture() override {
                    ++sim_.frames;
                    if (sim_.frames <= 4) return Result<Image>::success(init_oc_.clone());
                    if (!sim_.uturn_logged_done) {
                        if (sim_.in_uturn && sim_.yaw_accum >= 900.0) {
                            return Result<Image>::success(new_oc_.clone());
                        }
                        return Result<Image>::success(gr_.clone());
                    }
                    ++sim_.post_turn_probes;
                    if (sim_.post_turn_probes <= 2) {
                        // 后置复核首帧注入干沙滩（或原侧干扰水体），验证绝不回弹覆写 side
                        return Result<Image>::success(false_old_ ? init_oc_.clone() : sand_.clone());
                    }
                    return Result<Image>::success(new_oc_.clone());
                }
                Sim& sim_;
                bool false_old_;
                Image init_oc_;
                Image new_oc_;
                Image gr_;
                Image sand_;
            } frames(sim, inject_false_old_side_probe, make_side_ocean(init_side), make_side_ocean(new_side),
                     grass_img.clone(), dry_sand_img.clone());

            TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
            AlwaysIdleHudProbe hud;
            TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &touch;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.log = [&](std::string_view l) {
                if (l.find("视野内彻底无海面") != std::string::npos) {
                    sim.in_uturn = true;
                }
                if (l.find("掉头完成") != std::string::npos ||
                    l.find("折返已锁定") != std::string::npos) {
                    sim.uturn_logged_done = true;
                    if (sim.done_t < 0.0) sim.done_t = clock.now_s();
                }
                if (sim.uturn_logged_done) {
                    if (l.find("重新锁定") != std::string::npos ||
                        l.find("折返已锁定") != std::string::npos ||
                        l.find("新海侧锁定") != std::string::npos ||
                        l.find("新海面在") != std::string::npos) {
                        if (l.find(new_cn) != std::string::npos) ++sim.locked_new_side_logs;
                        if (l.find(init_cn) != std::string::npos) ++sim.rebound_old_side_logs;
                    }
                }
            };
            ctx.is_stopping = [&]() {
                return sim.frames >= 130 ||
                       (sim.uturn_logged_done && sim.post_turn_probes >= 5 && (clock.now_s() - sim.done_t) >= 1.2);
            };

            const auto res = run_coastal_fishing_from_json(
                ctx,
                R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
            EXPECT_EQ(res.turnarounds, 1);
            EXPECT_TRUE(sim.uturn_logged_done);
            EXPECT_TRUE(sim.locked_new_side_logs >= 1);
            EXPECT_EQ(sim.rebound_old_side_logs, 0);
        }
    }
}

// 34. R11 根因 1 纯合成回归（L/R 严格对称）：
//     海葵连通浅滩中 raw_ocean_dist_px≈180px、guard_ocean_dist_px≈44px (on_tidal_flat=true) 时：
//     - CoastalContourTracker::step_from_scene 与主巡海闭环严格禁止向海侧压弯 (should_converge_seaward=false)；
//     - 左摇杆绝不偏向海侧 10-11 点方向（seaward_deg <= 0°），保持沿海岸切线直行或微向陆保通，且 L/R 严格镜像对称。
// 35. R11 根因 2 纯合成回归：
//     Smart 疾跑在浅滩畅通段 (dist≈150px, gdist≈46px) 正常开跑并稳定维持；
//     步行态下遇急弯/大偏岸绝不徒劳调用 release_move 刷高摇杆代次；
//     真疾跑态下遇真急弯/大偏岸退跑遵循 >=2.5s 冷却滞回，且 release_move -> 下次 touch_down 间隔严格 >=55ms。
// 36. R11 根因 3 纯合成回归（L/R 严格对称）：
//     端点 A 阶梯退让 recovery_level>=2 完成 1600px 转向后，若现帧海面落在底侧且前侧紧贴黄星草窄角：
//     - 必须先微幅调镜把海面摆回预期新侧，绝不盲走 0.90s 切入黄星草窄角；
//     - 总净偏航严格受控 <=2020px (<=226°) 且 >=1480px；
//     - 当微调后画面转为开阔海滩线（海面稳落预期新侧且无星草）时才允许短步起步脱离死角。
PETIT_TEST(v10_r11_stepped_recovery_aligns_ocean_before_walk_no_star_grass) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::exists(preset_720));

    auto make_open_coast = [](OceanSide side, double shore_dist_px = 72.0) {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        const double edge_x = (side == OceanSide::Left) ? (640.0 - shore_dist_px) : (640.0 + shore_dist_px);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 1280; ++x) {
                const bool is_oc = (side == OceanSide::Left) ? (static_cast<double>(x) < edge_x)
                                                             : (static_cast<double>(x) >= edge_x);
                if (is_oc) {
                    row[x * 3 + 0] = 200; row[x * 3 + 1] = 124; row[x * 3 + 2] = 20;
                } else {
                    row[x * 3 + 0] = 148; row[x * 3 + 1] = 186; row[x * 3 + 2] = 214;
                }
            }
        }
        return img;
    };

    // 合成「底侧薄海面 + 紫色斜坡 + 前侧青绿黄星草窄角」帧（复现 R10 t0110s 几何结构，L/R 严格对称）。
    auto make_bottom_ocean_star_grass_corner = [](OceanSide grass_side) {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 1280; ++x) {
                if (y >= 540) {
                    row[x * 3 + 0] = 196; row[x * 3 + 1] = 126; row[x * 3 + 2] = 22; // 底侧海面
                } else {
                    row[x * 3 + 0] = 146; row[x * 3 + 1] = 132; row[x * 3 + 2] = 166; // 紫灰沙滩斜坡
                }
            }
        }
        // 在指定前侧绘制青绿草坪 + 暖黄五角星斑
        const int gx0 = (grass_side == OceanSide::Right) ? 760 : 40;
        const int gx1 = (grass_side == OceanSide::Right) ? 1240 : 520;
        img.fill_rect_bgr({gx0, 96, gx1 - gx0, 340}, 132, 134, 46); // 青绿星草底 (H≈90, S≈168, V≈134)
        for (int sy = 140; sy <= 340; sy += 85) {
            for (int sx = gx0 + 50; sx <= gx1 - 90; sx += 110) {
                img.fill_rect_bgr({sx, sy, 56, 48}, 74, 186, 204); // 暖黄星斑 (H≈26, S≈162, V≈204)
            }
        }
        return img;
    };

    Image pure_grass(1280, 720, PixelFormat::BGR24, 0);
    pure_grass.fill_rect_bgr({0, 0, 1280, 720}, 48, 148, 56);

    for (const OceanSide start_side : {OceanSide::Right, OceanSide::Left}) {
        for (const bool aligns_after_one_nudge : {false, true}) {
            RecordingClock clock;
            CoordMapper mapper(1280, 720);
            EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

            struct Sim {
                int frames = 0;
                bool in_uturn = false;
                bool in_stepped = false;
                bool saw_stepped = false;
                bool stepped_done = false;
                bool stepped_yaw_started = false;
                bool cam_down = false;
                int cam_last_x = 0;
                double stepped_net_dx = 0.0;
                int post_yaw_cam_nudges = 0;
                int post_yaw_move_downs = 0;
                int blind_walks_while_star_grass = 0;
                bool currently_star_grass_frame = false;
                int reported_yaw_px = -1;
                OceanSide expected_side = OceanSide::Right;
            } sim;
            sim.expected_side = start_side;
            const OceanSide opp_for_stepped =
                (start_side == OceanSide::Right) ? OceanSide::Left : OceanSide::Right;
            const Image star_corner = make_bottom_ocean_star_grass_corner(start_side);
            const Image aligned_coast = make_open_coast(opp_for_stepped);

            struct Backend final : public ITouchBackend {
                explicit Backend(Sim& s) : sim_(s) {}
                bool click(int, int, int, int) override { return true; }
                bool swipe(int, int, int, int, int, int, int) override { return true; }
                bool touch_down(int ct, int x, int, int) override {
                    if (ct == VirtualJoystick::kCameraContact) {
                        sim_.cam_down = true;
                        sim_.cam_last_x = x;
                        if (sim_.in_stepped) {
                            if (sim_.stepped_yaw_started) ++sim_.post_yaw_cam_nudges;
                            sim_.stepped_yaw_started = true;
                        }
                    }
                    if (ct == VirtualJoystick::kMoveContact && sim_.in_stepped && sim_.stepped_yaw_started) {
                        ++sim_.post_yaw_move_downs;
                        if (sim_.currently_star_grass_frame) ++sim_.blind_walks_while_star_grass;
                    }
                    return true;
                }
                bool touch_move(int ct, int x, int, int) override {
                    if (ct == VirtualJoystick::kCameraContact && sim_.cam_down) {
                        if (sim_.in_stepped) {
                            sim_.stepped_net_dx += static_cast<double>(x - sim_.cam_last_x);
                        }
                        sim_.cam_last_x = x;
                    }
                    return true;
                }
                bool touch_up(int ct) override {
                    if (ct == VirtualJoystick::kCameraContact) sim_.cam_down = false;
                    return true;
                }
                Sim& sim_;
            } backend(sim);

            const Image open_r = make_open_coast(OceanSide::Right);
            const Image open_l = make_open_coast(OceanSide::Left);
            struct Frames final : public IFrameSource {
                Frames(Sim& s, bool align_once, const Image& open_r_img, const Image& open_l_img,
                       const Image& star_c, const Image& aligned_c, const Image& grass)
                    : sim_(s), align_once_(align_once), open_r_(open_r_img), open_l_(open_l_img),
                      star_c_(star_c), aligned_c_(aligned_c), grass_(grass) {}
                Result<Image> capture() override {
                    const int f = sim_.frames++;
                    if (f < 2) {
                        sim_.currently_star_grass_frame = false;
                        return Result<Image>::success(
                            (sim_.expected_side == OceanSide::Right) ? open_r_.clone() : open_l_.clone());
                    }
                    if (sim_.in_stepped && sim_.stepped_yaw_started) {
                        // 1600px 转向后的首帧为「底侧海面+黄星草窄角」；若 align_once_=true，微调 1 步后转为开阔滩线。
                        if (align_once_ && sim_.post_yaw_cam_nudges >= 1) {
                            sim_.currently_star_grass_frame = false;
                            return Result<Image>::success(aligned_c_.clone());
                        }
                        sim_.currently_star_grass_frame = true;
                        return Result<Image>::success(star_c_.clone());
                    }
                    if (sim_.in_uturn) {
                        sim_.currently_star_grass_frame = false;
                        const OceanSide opp = (sim_.expected_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
                        return Result<Image>::success((opp == OceanSide::Right) ? open_r_.clone() : open_l_.clone());
                    }
                    sim_.currently_star_grass_frame = false;
                    return Result<Image>::success(grass_.clone());
                }
                Sim& sim_;
                bool align_once_;
                const Image& open_r_;
                const Image& open_l_;
                const Image& star_c_;
                const Image& aligned_c_;
                const Image& grass_;
            } frames(sim, aligns_after_one_nudge, open_r, open_l, star_corner, aligned_coast, pure_grass);

            TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
            AlwaysIdleHudProbe hud;
            TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &touch;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.log = [&](std::string_view l) {
                if (l.find("视野内彻底无海面") != std::string::npos) sim.in_uturn = true;
                if (l.find("执行阶梯退让脱困并掉头") != std::string::npos) {
                    sim.saw_stepped = true;
                    sim.in_stepped = true;
                    sim.stepped_yaw_started = false;
                    sim.post_yaw_cam_nudges = 0;
                    sim.post_yaw_move_downs = 0;
                    sim.blind_walks_while_star_grass = 0;
                    sim.stepped_net_dx = 0.0;
                }
                if (l.find("海岸掉头完成") != std::string::npos) {
                    sim.in_uturn = false;
                    if (sim.in_stepped) {
                        sim.in_stepped = false;
                        sim.stepped_done = true;
                        const std::string s(l);
                        const auto p = s.find("净偏航 ");
                        if (p != std::string::npos) {
                            const auto a = p + std::string("净偏航 ").size();
                            const auto b = s.find("px", a);
                            if (b != std::string::npos) {
                                sim.reported_yaw_px = std::stoi(s.substr(a, b - a));
                            }
                        }
                    }
                    sim.expected_side = (sim.expected_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
                }
            };
            ctx.is_stopping = [&]() { return sim.frames >= 420 || sim.stepped_done; };

            const auto res = run_coastal_fishing_from_json(
                ctx,
                R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
            EXPECT_EQ(res.casts_attempted, 0);
            EXPECT_EQ(touch.active_count(), 0);
            EXPECT_TRUE(sim.saw_stepped);
            EXPECT_TRUE(sim.stepped_done);
            EXPECT_TRUE(sim.post_yaw_cam_nudges >= 1);
            EXPECT_EQ(sim.blind_walks_while_star_grass, 0);
            if (!aligns_after_one_nudge) {
                EXPECT_EQ(sim.post_yaw_move_downs, 0);
            } else {
                EXPECT_TRUE(sim.post_yaw_move_downs >= 1);
            }
            // R71 起多指 180° 半圈标定为 ~760px，按比例对齐 [720, 1050]。
            EXPECT_TRUE(sim.reported_yaw_px >= 720 && sim.reported_yaw_px <= 1050);
            EXPECT_TRUE(std::abs(sim.stepped_net_dx) >= 720.0 && std::abs(sim.stepped_net_dx) <= 1080.0);
        }
    }
}

// R12 回归：拂晓/月光淡紫灰平沙滩绝不误判为雪地或触发绕桥误早停（L/R 对称），
// 同时真高亮冷白雪地、脚下冷白雪、真内陆绿草地/高草墙与高纹理灰石砖 0 放水。
PETIT_TEST(v10_r12_dawn_lavender_sand_no_false_snow_abort_and_true_snow_grass_guard) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::exists(preset_720));
    CoordMapper mapper(1280, 720);
    EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

    auto flip_h = [](const ImageView& src) {
        Image out(src.width(), src.height(), PixelFormat::BGR24, 0);
        for (int y = 0; y < src.height(); ++y) {
            const std::uint8_t* sr = src.row(y);
            std::uint8_t* dr = out.row(y);
            for (int x = 0; x < src.width(); ++x) {
                const int rx = src.width() - 1 - x;
                dr[rx * 3 + 0] = sr[x * 3 + 0];
                dr[rx * 3 + 1] = sr[x * 3 + 1];
                dr[rx * 3 + 2] = sr[x * 3 + 2];
            }
        }
        return out;
    };

    // 构造 R11 实测色域（BGR≈[152..188, 136..174, 141..178], V∈[165,188], S≈20..30）平滑淡紫灰平沙滩。
    auto make_dawn_lavender_sand = []() {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            const double t = static_cast<double>(y) / 719.0;
            const std::uint8_t b = static_cast<std::uint8_t>(std::lround(188.0 - 24.0 * t));
            const std::uint8_t g = static_cast<std::uint8_t>(std::lround(170.0 - 22.0 * t));
            const std::uint8_t r = static_cast<std::uint8_t>(std::lround(174.0 - 22.0 * t));
            for (int x = 0; x < 1280; ++x) {
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = r;
            }
        }
        return img;
    };

    // (a1) 拂晓/月光淡紫灰平沙滩 + 木码头遮海（ocean_ratio < 0.08）+ 右上角少量远端草边 -> L/R 对称通过不误早停。
    {
        Image beach_pier = make_dawn_lavender_sand();
        beach_pier.fill_rect_bgr({0, 140, 260, 420}, 52, 96, 152);   // 左侧宽木码头遮海
        beach_pier.fill_rect_bgr({980, 95, 290, 125}, 44, 156, 56);  // 右上角少量远端草边
        const Image beach_pier_flip = flip_h(beach_pier.view());

        for (const Image* cur : std::array<const Image*, 2>{&beach_pier, &beach_pier_flip}) {
            const CoastalSceneSegment sc = segment_coastal_scene(cur->view(), nullptr, &mapper, false);
            EXPECT_TRUE(sc.ocean.ocean_ratio < 0.08);
            EXPECT_TRUE(sc.inland_snow_ratio < 0.05);
            EXPECT_TRUE(sc.beach_sand_ratio >= 0.35);
            EXPECT_FALSE(coastal::is_inland_boundary_exceeded(sc, sc.ocean.ocean_ratio, 0.0));
            EXPECT_FALSE(detail::should_abort_inland_bypass_for_terrain(
                cur->view(), sc, sc.ocean.ocean_ratio, /*blind_bridge_mode=*/true));
            EXPECT_FALSE(detail::should_abort_inland_bypass_for_terrain(
                cur->view(), sc, 0.02, /*blind_bridge_mode=*/true));
        }
    }

    // (a2) 开阔淡紫灰平沙滩（beach_sand_ratio >= 0.35）+ 上缘中低远端草带（gr∈[0.16,0.30)，脚下无草无雪）：
    //      绕桥遮海窗口下经脚下复核豁免，不因远端草边误触发早停（L/R 对称）。
    {
        Image open_with_far_edge = make_dawn_lavender_sand();
        open_with_far_edge.fill_rect_bgr({0, 90, 1280, 150}, 44, 156, 56);
        const Image open_with_far_edge_flip = flip_h(open_with_far_edge.view());

        for (const Image* cur : std::array<const Image*, 2>{&open_with_far_edge, &open_with_far_edge_flip}) {
            const CoastalSceneSegment sc = segment_coastal_scene(cur->view(), nullptr, &mapper, false);
            EXPECT_TRUE(sc.beach_sand_ratio >= 0.35);
            EXPECT_TRUE(sc.inland_grass_ratio >= 0.16 && sc.inland_grass_ratio < 0.30);
            EXPECT_TRUE(sc.inland_snow_ratio < 0.05);
            EXPECT_FALSE(detail::should_abort_inland_bypass_for_terrain(
                cur->view(), sc, 0.02, /*blind_bridge_mode=*/true));
        }
    }

    // (b1) 真实高亮冷白雪地（V>=205, S<=25）-> 高 snow 识别、零沙滩误计、原图与镜像均严格拦截。
    for (const std::array<std::uint8_t, 3> snow_bgr :
         {std::array<std::uint8_t, 3>{226, 214, 208}, std::array<std::uint8_t, 3>{208, 198, 192}}) {
        Image snow(1280, 720, PixelFormat::BGR24, 0);
        snow.fill_bgr(snow_bgr[0], snow_bgr[1], snow_bgr[2]);
        const Image snow_flip = flip_h(snow.view());

        for (const Image* cur : std::array<const Image*, 2>{&snow, &snow_flip}) {
            const CoastalSceneSegment sc = segment_coastal_scene(cur->view(), nullptr, &mapper, false);
            EXPECT_TRUE(sc.inland_snow_ratio >= 0.65);
            EXPECT_TRUE(sc.beach_sand_ratio < 0.05);
            EXPECT_TRUE(coastal::is_inland_boundary_exceeded(sc, 0.0, 0.0));
            EXPECT_TRUE(detail::should_abort_inland_bypass_for_terrain(
                cur->view(), sc, 0.0, /*blind_bridge_mode=*/true));
            EXPECT_TRUE(detail::should_abort_inland_bypass_for_terrain(
                cur->view(), sc, 0.02, /*blind_bridge_mode=*/true));
        }
    }

    // (b2) 脚下踩入高亮冷白雪地（即便外围平沙滩仍 >=0.35）-> 脚下对称冷白雪检测立即早停，绝不误豁免！
    {
        Image feet_snow = make_dawn_lavender_sand();
        feet_snow.fill_rect_bgr({340, 320, 600, 240}, 218, 210, 206); // V=218, S=14 高亮冷白雪
        const Image feet_snow_flip = flip_h(feet_snow.view());

        for (const Image* cur : std::array<const Image*, 2>{&feet_snow, &feet_snow_flip}) {
            const CoastalSceneSegment sc = segment_coastal_scene(cur->view(), nullptr, &mapper, false);
            EXPECT_TRUE(sc.beach_sand_ratio >= 0.35);
            EXPECT_TRUE(sc.inland_snow_ratio < 0.35);
            EXPECT_TRUE(detail::should_abort_inland_bypass_for_terrain(
                cur->view(), sc, 0.02, /*blind_bridge_mode=*/true));
        }
    }

    // (b3) 脚下踩入真绿草地（即便外围平沙滩仍 >=0.35）与高草墙（半沙半草 gr>=0.35）-> 零放水严格早停！
    {
        Image feet_grass = make_dawn_lavender_sand();
        feet_grass.fill_rect_bgr({340, 320, 600, 240}, 45, 162, 54);
        const Image feet_grass_flip = flip_h(feet_grass.view());
        for (const Image* cur : std::array<const Image*, 2>{&feet_grass, &feet_grass_flip}) {
            const CoastalSceneSegment sc = segment_coastal_scene(cur->view(), nullptr, &mapper, false);
            EXPECT_TRUE(sc.beach_sand_ratio >= 0.35);
            EXPECT_TRUE(detail::should_abort_inland_bypass_for_terrain(
                cur->view(), sc, 0.02, /*blind_bridge_mode=*/true));
        }

        Image half_grass_wall = make_dawn_lavender_sand();
        half_grass_wall.fill_rect_bgr({0, 88, 1280, 280}, 45, 162, 54); // 远侧高草墙（远离脚底）
        const Image half_grass_wall_flip = flip_h(half_grass_wall.view());
        for (const Image* cur : std::array<const Image*, 2>{&half_grass_wall, &half_grass_wall_flip}) {
            const CoastalSceneSegment sc = segment_coastal_scene(cur->view(), nullptr, &mapper, false);
            EXPECT_TRUE(sc.inland_grass_ratio >= 0.35);
            EXPECT_TRUE(detail::should_abort_inland_bypass_for_terrain(
                cur->view(), sc, 0.02, /*blind_bridge_mode=*/true));
        }
    }

    // (c) 护城河：高纹理冷灰石砖/岩壁被 smooth_px 挡在沙滩之外，中性灰平石被低饱和/蓝红差挡在沙滩之外，且均不误判雪地。
    {
        Image stone_wall(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = stone_wall.row(y);
            for (int x = 0; x < 1280; ++x) {
                const bool bright_facet = (((x / 8) + (y / 8)) % 2) == 0;
                const int d = bright_facet ? 16 : -16;
                row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(174 + d, 0, 255));
                row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(160 + d, 0, 255));
                row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(162 + d, 0, 255));
            }
        }
        const CoastalSceneSegment sc_tex = segment_coastal_scene(stone_wall.view(), nullptr, &mapper, false);
        EXPECT_TRUE(sc_tex.beach_sand_ratio < 0.15);
        EXPECT_TRUE(sc_tex.inland_snow_ratio < 0.05);

        Image neutral_stone(1280, 720, PixelFormat::BGR24, 0);
        neutral_stone.fill_bgr(176, 175, 174);
        const CoastalSceneSegment sc_gray = segment_coastal_scene(neutral_stone.view(), nullptr, &mapper, false);
        EXPECT_TRUE(sc_gray.beach_sand_ratio < 0.05);
        EXPECT_TRUE(sc_gray.inland_snow_ratio < 0.05);
    }
}

// R13 回归：
// (a) t0187s 等价场景（原/镜双侧）：木码头在屏底后方（pier_top_y>=400, total_px>=3500, !pier_sf）+ 右上/左上清晰见海 + 平滑淡紫灰沙滩
//     -> Phase 2 允许 surf 扩展、不因平沙滩误判停滞倒车退回坡道口，直接干净交回巡海；
// (b) 甲板白伞场景（near_feet_px>=2000 或 in_no_go_zone 或白伞遮挡甲板但外海 oc=25% 清晰可见）
//     -> try_inland_bypass_with_recovery 严禁误报深内陆绕桥成功，且 stop_on_pier 立即拦停；
// (c) 贴坡口失败分支在掉头前先向内陆/后方拉离安全距离，掉头后若正前仍对准坡道立即横向撤离并微偏视角避开上坡；
// (d) 若本地存在 R12 实机脱敏帧与 coastal_seg.onnx，追加真实 ONNX 数值回归（无 artifacts 时跳过，不影响干净 CI）。
// ============================================================================
// R14 回归 1（根因 1）：宽海葵滩腹地解除禁向海压制并正常向深海收敛，
// 同时严格保留 R10 真贴深水空气墙保护（原+镜 L/R 对称）。
// ============================================================================
// ============================================================================
// R14 回归 2（根因 2）：平视扫海拒绝强浅滩弱碎片/背面海面误锁，
// 且 return_seaward_after_bypass 严禁凭 saw_tidal_flat + oc=3% 假判归岸成功。
// ============================================================================
PETIT_TEST(v10_r14_scan_lock_and_return_seaward_reject_weak_tidal_and_inland_grass_lr) {
    // 1) evaluate_scan_lock_ocean_validity 白盒正负例（L/R 对称）：
    Image left_full(320, 180, 1, 0);
    Image right_full(320, 180, 1, 0);
    for (int y = 0; y < 180; ++y) {
        for (int x = 0; x < 120; ++x) left_full.row(y)[x] = 255;
        for (int x = 200; x < 320; ++x) right_full.row(y)[x] = 255;
    }
    Image bottom_only(320, 180, 1, 0);
    for (int y = 142; y < 180; ++y) {
        for (int x = 180; x < 320; ++x) bottom_only.row(y)[x] = 255;
    }

    // 负例 A：1080P R1 L85 (tidal=1, tr=78%, oc=3%, deep=5%) 与 L91 (oc=8%, deep=13%, tr=77%) 均拒锁。
    const auto weak_l85 = evaluate_scan_lock_ocean_validity(
        right_full.view(), right_full.view(), 0.05, 0.03, true, 0.78, 0.25, 0.0, 0.0, 0.025, true);
    EXPECT_FALSE(weak_l85.valid);
    EXPECT_TRUE(weak_l85.rejected_weak_tidal_sliver);

    const auto weak_l91 = evaluate_scan_lock_ocean_validity(
        right_full.view(), right_full.view(), 0.13, 0.08, true, 0.77, 0.30, 0.0, 0.0, 0.025, true);
    EXPECT_FALSE(weak_l91.valid);
    EXPECT_TRUE(weak_l91.rejected_weak_tidal_sliver);

    // 负例 B：海面完全落在画面底端（角色背后，cy>0.72 且上半区几乎无海）-> 拒锁。
    const auto back_sea = evaluate_scan_lock_ocean_validity(
        bottom_only.view(), bottom_only.view(), 0.15, 0.15, false, 0.0, 0.50, 0.0, 0.0, 0.04, true);
    EXPECT_FALSE(back_sea.valid);
    EXPECT_TRUE(back_sea.rejected_ocean_behind_back);

    // 负例 C：面朝内陆草地（gr=0.55, deep=0.02）-> 拒锁。
    const auto grass_face = evaluate_scan_lock_ocean_validity(
        right_full.view(), right_full.view(), 0.02, 0.05, false, 0.0, 0.10, 0.55, 0.0, 0.025, true);
    EXPECT_FALSE(grass_face.valid);
    EXPECT_TRUE(grass_face.rejected_inland_facing);

    // 正例：真实开阔深海（L/R 镜像对称）-> 准确锁侧。
    const auto ok_l = evaluate_scan_lock_ocean_validity(
        left_full.view(), left_full.view(), 0.25, 0.25, true, 0.28, 0.05, 0.0, 0.0, 0.10, true);
    EXPECT_TRUE(ok_l.valid);
    EXPECT_EQ(ok_l.confirmed_side, OceanSide::Left);

    const auto ok_r = evaluate_scan_lock_ocean_validity(
        right_full.view(), right_full.view(), 0.25, 0.25, true, 0.28, 0.05, 0.0, 0.0, 0.10, true);
    EXPECT_TRUE(ok_r.valid);
    EXPECT_EQ(ok_r.confirmed_side, OceanSide::Right);

    // 2) evaluate_seaward_return_step 白盒矩阵：
    // 宽浅滩 oc=3%, deep=5%, raw=462px, surf=45px -> 严禁假判归岸成功！
    const auto fake_tidal = evaluate_seaward_return_step(
        true, 0.03, 0.05, 0.0, 0.0, 0.35, 0.0, 0.0, 0.0, 0, true, 462.0, 45.0, 80.0, false, false, false);
    EXPECT_FALSE(fake_tidal.reached_lane);
    EXPECT_NEAR(fake_tidal.effective_dist_px, 462.0, 1e-6);

    // 走入干沙滩 + 星草上升 -> 立即止步！
    const auto into_grass = evaluate_seaward_return_step(
        false, 0.0, 0.0, 0.0, 0.0, 0.65, 0.22, 0.0, 0.0, 2, false, 1e9, 1e9, 80.0, false, false, false);
    EXPECT_TRUE(into_grass.abort_inland);
    EXPECT_FALSE(into_grass.reached_lane);

    // 从草地边缘正确向海回拉（草地下降）-> 不误止步！
    const auto out_of_grass = evaluate_seaward_return_step(
        false, 0.02, 0.02, 0.0, 0.0, 0.40, 0.14, 0.0, 0.28, 1, false, 1e9, 1e9, 80.0, false, false, false);
    EXPECT_FALSE(out_of_grass.abort_inland);

    // 浅滩真正看到清晰深海并收敛至 <=80px -> 确认归岸。
    const auto real_tidal = evaluate_seaward_return_step(
        true, 0.18, 0.15, 0.05, 0.02, 0.10, 0.0, 0.0, 0.0, 1, true, 70.0, 44.0, 80.0, false, false, false);
    EXPECT_TRUE(real_tidal.reached_lane);
    EXPECT_FALSE(real_tidal.abort_inland);

    // 3) 闭环验证：lost_coast_streak==3 在宽浅滩（on_tidal_flat=true, oc≈2.5%..3.5%）触发 return_seaward_after_bypass 时，
    //    严禁凭 saw_tidal_flat && oc>=3% 立刻假判成功并连续循环叠加 align_dx 推入内陆！
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::exists(preset_720));

    auto make_clear_coast = [](OceanSide side) {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 1280; ++x) {
                const bool is_oc = (side == OceanSide::Left) ? (x < 460) : (x >= 820);
                if (is_oc) { row[x * 3 + 0] = 200; row[x * 3 + 1] = 128; row[x * 3 + 2] = 20; }
                else { row[x * 3 + 0] = 150; row[x * 3 + 1] = 186; row[x * 3 + 2] = 212; }
            }
        }
        return img;
    };
    auto make_dry_sand = []() {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        img.fill_bgr(150, 186, 212);
        return img;
    };
    auto make_weak_tidal_sliver = [](OceanSide side) {
        // 构造晴天连通海葵浅滩（on_tidal_flat=true）+ 弱深海边角带 (oc∈[3%, 8%))：
        // 旧版 return_seaward_after_bypass 会因 saw_tidal_flat && oc>=3% 立刻假判归岸成功，
        // R14 必须拒绝假成功并升级至平视扫海且同样拒绝弱碎片误锁。
        Image img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 1280; ++x) {
                const bool tiny_deep =
                    (y >= 190 && y < 410) &&
                    ((side == OceanSide::Left) ? (x >= 140 && x < 260) : (x >= 1020 && x < 1140));
                const bool aqua_bridge =
                    !tiny_deep && ((side == OceanSide::Left) ? (x < 596) : (x >= 684));
                if (tiny_deep) {
                    row[x * 3 + 0] = 192; row[x * 3 + 1] = 124; row[x * 3 + 2] = 20;
                } else if (aqua_bridge) {
                    row[x * 3 + 0] = 112; row[x * 3 + 1] = 178; row[x * 3 + 2] = 62;
                } else {
                    row[x * 3 + 0] = 74;  row[x * 3 + 1] = 170; row[x * 3 + 2] = 84;
                }
            }
        }
        return img;
    };

    for (const OceanSide side : {OceanSide::Left, OceanSide::Right}) {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        const Image lost_sand = make_dry_sand();
        const Image ret_tidal = make_weak_tidal_sliver(side);
        const CoastalSceneSegment sc_ret = segment_coastal_scene(ret_tidal.view(), nullptr, &mapper, false);
        EXPECT_TRUE(sc_ret.on_tidal_flat);
        EXPECT_TRUE(sc_ret.ocean.ocean_ratio >= 0.03 && sc_ret.ocean.ocean_ratio < 0.08);

        struct ReturnSim {
            int frames = 0;
            bool in_return_seaward = false;
            int tidal_return_logs = 0;
            int raised_scan_logs = 0;
            int false_relock_logs = 0;
        } sim;

        RecordingTouchBackend backend;
        struct Frames final : public IFrameSource {
            Frames(ReturnSim& s, Image init_c, Image lost_s, Image ret_t)
                : sim_(s), init_(std::move(init_c)), lost_(std::move(lost_s)), ret_(std::move(ret_t)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                if (f < 2) return Result<Image>::success(init_.clone());
                if (sim_.in_return_seaward) return Result<Image>::success(ret_.clone());
                return Result<Image>::success(lost_.clone());
            }
            ReturnSim& sim_;
            Image init_;
            Image lost_;
            Image ret_;
        } frames(sim, make_clear_coast(side), lost_sand.clone(), ret_tidal.clone());

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (l.find("向深水侧轻切重锁水线") != std::string::npos ||
                l.find("主动向海侧/浅滩切入重锁海岸") != std::string::npos) {
                ++sim.tidal_return_logs;
                sim.in_return_seaward = true;
            }
            if (l.find("切平视视角") != std::string::npos) {
                sim.in_return_seaward = false;
                ++sim.raised_scan_logs;
            }
            if (l.find("丢海平视扫海重新锁定海岸") != std::string::npos) {
                ++sim.false_relock_logs;
            }
        };
        ctx.is_stopping = [&]() { return sim.frames >= 120 || sim.raised_scan_logs >= 1; };

        (void)run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_TRUE(sim.tidal_return_logs == 1);
        EXPECT_TRUE(sim.raised_scan_logs >= 1);
        EXPECT_EQ(sim.false_relock_logs, 0);
        EXPECT_EQ(touch.active_count(), 0);
    }
}

// ============================================================================
// R14 回归 3（根因 3）：completely_inland 180° 折返在纯无海草地帧序列下
// 严禁 Rollback/回正清零成 0px，实打实转足 ~180° 并沿新正前方试探返岸（L/R 对称）。
// ============================================================================
PETIT_TEST(v10_r14_completely_inland_180_retreat_no_zero_px_rollback_and_probe_lr) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::exists(preset_720));

    auto make_coast = [](OceanSide side) {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 1280; ++x) {
                const bool is_oc = (side == OceanSide::Left) ? (x < 460) : (x >= 820);
                if (is_oc) { row[x * 3 + 0] = 202; row[x * 3 + 1] = 126; row[x * 3 + 2] = 20; }
                else { row[x * 3 + 0] = 148; row[x * 3 + 1] = 184; row[x * 3 + 2] = 212; }
            }
        }
        return img;
    };
    Image pure_grass(1280, 720, PixelFormat::BGR24, 0);
    pure_grass.fill_bgr(44, 152, 64);

    // 覆盖常规无海草地（force_servo_timeout=false）与慢帧伺服 5s 超时无海草地（force_servo_timeout=true）双场景。
    for (const bool force_servo_timeout : {false, true}) {
        double yaw_l = 0.0;
        double yaw_r = 0.0;
        for (const OceanSide start_side : {OceanSide::Left, OceanSide::Right}) {
            const OceanSide opp_side = (start_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
            RecordingClock clock;
            CoordMapper mapper(1280, 720);
            EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());
            const Point jc = mapper.point("joystick_center");

            struct InlandSim {
                int frames = 0;
                bool in_uturn = false;
                bool uturn_done = false;
                bool saw_zero_px_fail = false;
                bool saw_probe_walk_log = false;
                bool saw_relock_after_probe = false;
                bool forced_timeout = false;
                bool cam_down = false;
                int cam_last_x = 0;
                double uturn_net_dx = 0.0;
                double yaw_at_turn_done = 0.0;
                int reported_yaw_px = -1;
                int fwd_probe_moves = 0;
            } sim;

            struct Backend final : public ITouchBackend {
                Backend(InlandSim& s, RecordingClock& c, Point jc_pt, bool force_to)
                    : sim_(s), clk_(c), jc_(jc_pt), force_to_(force_to) {}
                bool click(int, int, int, int) override { return true; }
                bool swipe(int, int, int, int, int, int, int) override { return true; }
                bool touch_down(int ct, int x, int y, int) override {
                    if (ct == VirtualJoystick::kCameraContact) {
                        sim_.cam_down = true;
                        sim_.cam_last_x = x;
                    } else if (ct == VirtualJoystick::kMoveContact && sim_.uturn_done) {
                        if ((y - jc_.y) < -20) ++sim_.fwd_probe_moves;
                    }
                    return true;
                }
                bool touch_move(int ct, int x, int y, int) override {
                    if (ct == VirtualJoystick::kCameraContact && sim_.cam_down) {
                        const double dx = static_cast<double>(x - sim_.cam_last_x);
                        if (sim_.in_uturn) {
                            sim_.uturn_net_dx += dx;
                            if (force_to_ && !sim_.forced_timeout && std::abs(sim_.uturn_net_dx) >= 500.0) {
                                sim_.forced_timeout = true;
                                clk_.advance(5.2);
                            }
                        }
                        sim_.cam_last_x = x;
                    } else if (ct == VirtualJoystick::kMoveContact && sim_.uturn_done) {
                        if ((y - jc_.y) < -20) ++sim_.fwd_probe_moves;
                    }
                    return true;
                }
                bool touch_up(int ct) override {
                    if (ct == VirtualJoystick::kCameraContact) sim_.cam_down = false;
                    return true;
                }
                InlandSim& sim_;
                RecordingClock& clk_;
                Point jc_;
                bool force_to_;
            } backend(sim, clock, jc, force_servo_timeout);

            struct Frames final : public IFrameSource {
                Frames(InlandSim& s, RecordingClock& c, bool slow_cap, Image init_c, Image opp_c, Image gr)
                    : sim_(s), clk_(c), slow_cap_(slow_cap), init_(std::move(init_c)), opp_(std::move(opp_c)), gr_(std::move(gr)) {}
                Result<Image> capture() override {
                    const int f = sim_.frames++;
                    if (slow_cap_ && sim_.in_uturn) {
                        clk_.advance(0.35);
                    }
                    if (f < 2) return Result<Image>::success(init_.clone());
                    // 180° 折返完成并向前试探走回 >=2 步后，走出星草重见对侧真实海岸线。
                    if (sim_.uturn_done && sim_.fwd_probe_moves >= 2) {
                        return Result<Image>::success(opp_.clone());
                    }
                    return Result<Image>::success(gr_.clone());
                }
                InlandSim& sim_;
                RecordingClock& clk_;
                bool slow_cap_;
                Image init_;
                Image opp_;
                Image gr_;
            } frames(sim, clock, force_servo_timeout, make_coast(start_side), make_coast(opp_side), pure_grass.clone());

            TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
            AlwaysIdleHudProbe hud;
            TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &touch;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.log = [&](std::string_view l) {
                if (l.find("视野内彻底无海面") != std::string::npos) {
                    sim.in_uturn = true;
                    sim.uturn_net_dx = 0.0;
                }
                if (l.find("掉头未完成") != std::string::npos) {
                    sim.saw_zero_px_fail = true;
                }
                if (l.find("海岸掉头完成") != std::string::npos ||
                    l.find("内陆彻底无海强制完成 180° 折返") != std::string::npos) {
                    sim.in_uturn = false;
                    sim.uturn_done = true;
                    sim.yaw_at_turn_done = sim.uturn_net_dx;
                    const std::string s(l);
                    const auto p = s.find("净偏航 ");
                    if (p != std::string::npos) {
                        const auto a = p + std::string("净偏航 ").size();
                        const auto b = s.find("px", a);
                        if (b != std::string::npos) {
                            sim.reported_yaw_px = std::stoi(s.substr(a, b - a));
                        }
                    }
                }
                if (l.find("180° 折返后沿新正前方试探走出内陆草地返岸") != std::string::npos) {
                    sim.saw_probe_walk_log = true;
                }
                if (l.find("180° 折返走出内陆重锁海岸") != std::string::npos) {
                    sim.saw_relock_after_probe = true;
                }
            };
            ctx.is_stopping = [&]() { return sim.frames >= 260 || sim.saw_relock_after_probe; };

            const auto res = run_coastal_fishing_from_json(
                ctx,
                R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
            EXPECT_FALSE(sim.saw_zero_px_fail);
            EXPECT_TRUE(sim.uturn_done);
            EXPECT_TRUE(res.turnarounds >= 1);
            EXPECT_TRUE(sim.saw_probe_walk_log);
            EXPECT_TRUE(sim.saw_relock_after_probe);
            // R71 起多指 180° 半圈标定为 ~760px，按比例对齐 [680, 860]。
            EXPECT_TRUE(sim.reported_yaw_px >= 680 && sim.reported_yaw_px <= 860);
            EXPECT_TRUE(std::abs(sim.yaw_at_turn_done) >= 680.0 && std::abs(sim.yaw_at_turn_done) <= 860.0);
            EXPECT_EQ(touch.active_count(), 0);

            if (start_side == OceanSide::Left) {
                EXPECT_TRUE(sim.yaw_at_turn_done < 0.0);
                yaw_l = sim.yaw_at_turn_done;
            } else {
                EXPECT_TRUE(sim.yaw_at_turn_done > 0.0);
                yaw_r = sim.yaw_at_turn_done;
            }
        }
        // L/R 净偏航严格反号且幅度镜像对称。
        EXPECT_NEAR(std::abs(yaw_l), std::abs(yaw_r), 30.0);
    }
}

// ============================================================================
// R14 回归 4（根因 4）：use_map=false 连续纯草地彻底失海时，
// 执行有界折返探海并在安全上限内优雅退出（绝不陷入 >200s 无限原地空转）。
// ============================================================================
PETIT_TEST(v10_r14_use_map_false_pure_grass_bounded_probe_and_graceful_exit) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::exists(preset_720));

    RecordingClock clock;
    RecordingTouchBackend backend;
    TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());
    AlwaysIdleHudProbe hud;

    Image pure_grass = make_world_frame(false, false);
    int frame_cnt = 0;
    struct PureGrassFrames final : public IFrameSource {
        PureGrassFrames(Image img, int& cnt, RecordingClock& c) : img_(std::move(img)), cnt_(cnt), clk_(c) {}
        Result<Image> capture() override {
            ++cnt_;
            clk_.advance(0.15); // 模拟真实推理帧间隔
            return Result<Image>::success(img_.clone());
        }
        Image img_;
        int& cnt_;
        RecordingClock& clk_;
    } frames(pure_grass.clone(), frame_cnt, clock);

    std::vector<std::string> logs;
    int probe_logs = 0;
    int graceful_exit_logs = 0;
    const double t_start = clock.now_s();

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.log = [&](std::string_view l) {
        logs.emplace_back(l);
        if (l.find("执行有界折返探海") != std::string::npos) ++probe_logs;
        if (l.find("优雅停止巡海防无限空转") != std::string::npos) ++graceful_exit_logs;
    };
    // 绝不手动停止（仅设 2500 帧保险上限），验证任务自身在有界上限内优雅结束。
    ctx.is_stopping = [&]() { return frame_cnt >= 2500; };

    const auto res = run_coastal_fishing_from_json(
        ctx,
        R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":25.0})");
    const double elapsed_s = clock.now_s() - t_start;

    EXPECT_FALSE(res.ok);
    EXPECT_EQ(res.error_code, std::string("COAST_LOST_NO_MAP"));
    EXPECT_TRUE(probe_logs >= 1 && probe_logs <= 2);
    EXPECT_EQ(graceful_exit_logs, 1);
    EXPECT_TRUE(frame_cnt < 1500);
    EXPECT_TRUE(elapsed_s < 160.0); // 严禁 >200s 假活空转
    EXPECT_EQ(touch.active_count(), 0);
    for (const auto& ev : backend.events) {
        if (ev.kind == "click" || ev.kind == "down") {
            EXPECT_FALSE(ev.x >= 1060 && ev.y <= 180); // use_map=false 零地图点击
        }
    }
    for (const auto& l : logs) {
        EXPECT_EQ(l.find("启用地图寻路返回海边"), std::string::npos);
    }
}

// ============================================================================
// R14 回归 5（实帧 ONNX 验证）：真实 coastal_seg.onnx 跑 1080P R1 关键实帧
// (t0130s/t0142s/t0157s/t0193s/t0206s/t0245s 原+镜)，本地无 artifacts 自动跳过。
// ============================================================================
PETIT_TEST(v10_r14_real_1080p_r1_frames_onnx_before_after_verification) {
    const std::filesystem::path res_dir(PETIT_REPO_RESOURCE_DIR);
    const std::filesystem::path seg_model = res_dir / "model" / "coastal" / "coastal_seg.onnx";
    const std::filesystem::path preset_720 = res_dir / "presets" / "default_anchors.json";
    const std::filesystem::path repo_root = res_dir.parent_path().parent_path();
    const std::filesystem::path r1_frames =
        repo_root / "artifacts" / "Next-Live-20261213" / "stage-g-1080p-r1" / "frames";

    if (!std::filesystem::is_regular_file(seg_model) || !OrtRuntime::instance().available() ||
        !std::filesystem::is_regular_file(r1_frames / "stage-g-1080p-r1_t0130s_masked.png") ||
        !std::filesystem::is_regular_file(r1_frames / "stage-g-1080p-r1_t0245s_masked.png")) {
        return;
    }

    CoastalAiBundle ai;
    std::string err;
    EXPECT_TRUE(ai.segmenter.load(seg_model, 2, &err));
    EXPECT_TRUE(ai.segmenter.ready());

    CoordMapper mapper(1280, 720);
    EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

    auto flip_h = [](const ImageView& src) {
        Image dst(src.width(), src.height(), src.channels(), 0);
        const int ch = src.channels();
        for (int y = 0; y < src.height(); ++y) {
            const auto* sr = src.row(y);
            auto* dr = dst.row(y);
            for (int x = 0; x < src.width(); ++x) {
                const int rx = src.width() - 1 - x;
                for (int c = 0; c < ch; ++c) dr[rx * ch + c] = sr[x * ch + c];
            }
        }
        return dst;
    };

    auto eval_frame = [&](const std::string& tag, bool mirror) {
        auto loaded = load_png_file(r1_frames / ("stage-g-1080p-r1_" + tag + "_masked.png"));
        EXPECT_TRUE(loaded.ok() && !loaded.value.empty());
        Image f720 = resize(loaded.value.view(), 1280, 720, InterpMode::Area);
        Image img = mirror ? flip_h(f720.view()) : std::move(f720);
        const CoastalSceneSegment sc = segment_coastal_scene(img.view(), &ai.segmenter, &mapper, true);
        EXPECT_TRUE(sc.used_coastal_seg_onnx);
        const ImageView deep_v =
            sc.raw_deep_mask_small.empty() ? sc.ocean.mask_small.view() : sc.raw_deep_mask_small.view();
        const Image ext = extend_ocean_with_surf(img.view(), deep_v, sc.pier_mask_small.view());
        const Image deep_hud = petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(deep_v, &mapper);
        const Image ext_hud = petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(ext.view(), &mapper);
        const ScanLockOceanValidity lock_val = evaluate_scan_lock_ocean_validity(
            deep_hud.view(), ext_hud.view(),
            sc.raw_deep_ocean_ratio, sc.ocean.ocean_ratio,
            sc.on_tidal_flat, sc.tidal_ratio,
            sc.beach_sand_ratio, sc.inland_grass_ratio, sc.inland_snow_ratio,
            /*deep_confirm_min=*/0.045, /*allow_seg_ratio_boost=*/true);
        const auto ca = analyze_coastline(ext_hud.view(), mirror ? OceanSide::Right : OceanSide::Left, 50.0);
        const SeawardReturnStepDecision ret_step = evaluate_seaward_return_step(
            sc.on_tidal_flat, ca.ocean_ratio, sc.raw_deep_ocean_ratio,
            ca.front_ocean_ratio, ca.ahead_corridor_water_ratio,
            sc.beach_sand_ratio, sc.inland_grass_ratio, sc.inland_snow_ratio,
            /*initial_grass_ratio=*/0.0, /*step_idx=*/2, false, 1e9, 1e9, 80.0, false, false,
            detail::should_abort_inland_bypass_for_terrain(img.view(), sc, ca.ocean_ratio, false));
        return std::tuple{sc, lock_val, ret_step};
    };

    // t0130s（原+镜）：真海面清晰可见 -> 准确锁 L/R 镜像对称。
    for (const bool mir : {false, true}) {
        const auto [sc, lv, rs] = eval_frame("t0130s", mir);
        (void)rs;
        EXPECT_TRUE(sc.raw_deep_ocean_ratio >= 0.20);
        EXPECT_TRUE(lv.valid);
        EXPECT_EQ(lv.confirmed_side, mir ? OceanSide::Right : OceanSide::Left);
    }

    // t0142s / t0157s（原+镜）：宽绿海葵滩无真深海 -> 扫海 100% 拒锁，且 return_seaward 绝不假判归岸！
    for (const std::string tag : {"t0142s", "t0157s"}) {
        for (const bool mir : {false, true}) {
            const auto [sc, lv, rs] = eval_frame(tag, mir);
            EXPECT_TRUE(sc.on_tidal_flat);
            EXPECT_FALSE(lv.valid);
            EXPECT_TRUE(lv.rejected_weak_tidal_sliver);
            EXPECT_FALSE(rs.reached_lane);
        }
    }

    // t0193s / t0206s / t0245s（原+镜）：干沙滩向星草/深内陆草地 -> 扫海 100% 拒锁，且 return_seaward 立刻早停！
    for (const std::string tag : {"t0193s", "t0206s", "t0245s"}) {
        for (const bool mir : {false, true}) {
            const auto [sc, lv, rs] = eval_frame(tag, mir);
            (void)sc;
            EXPECT_FALSE(lv.valid);
            EXPECT_FALSE(rs.reached_lane);
            EXPECT_TRUE(rs.abort_inland);
        }
    }
}

// ============================================================================
// R15 回归 1（根因 A）：坡道探过中线强制 pure_inland_step 纯横移不斜踩 +
// 大主甲板不拉偏坡道陆侧边界（原+镜 L/R 对称）+ >=80px 纯直行契约完整保留。
// ============================================================================
// ============================================================================
// R15 回归 2（根因 B）：脚底 y=470..540, x∈[0.40w,0.60w] 盲区踩板绝对禁止
// pier_visibly_behind / exited_after_pass 提前放行并触发 Phase 0 下坡脱困，
// 同时 t0187s 屏底侧角桥尾 (x>840 / x<440) 0 误拦（原+镜 L/R 对称）。
// ============================================================================
// ============================================================================
// R15 回归 3（根因 C）：0 草/0 雪的浅滩浪花水线（tidal>=0.12 或 R14 t0282s 湿沙水线）
// 绝不误触发 completely_inland 180° 中段折返，而真星草/绿草/雪地内陆 100% 保持立即折返（原+镜）。
// ============================================================================
PETIT_TEST(v10_r15_surf_tidal_waterline_no_false_completely_inland_uturn_lr) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::exists(preset_720));

    // 1) 白盒矩阵
    // (a) 0 草/0 雪 + tidal_ratio=0.12 + beach_sand_ratio=0.18 (<0.28) 浪花浅滩瞬间 -> 绝不折返
    EXPECT_FALSE(should_trigger_completely_inland_uturn(
        /*s3_inland_no_water=*/true, 0.005, 0.005, 0.0, 0.18, 0.0, 0.0, false, 0.12));
    EXPECT_FALSE(should_trigger_completely_inland_uturn(
        /*s3_inland_no_water=*/false, 0.0, 0.0, 0.0, 0.10, 0.02, 0.01, true, 0.04));
    // (b) 720P R14 t0282s 精确参数（gr=0, sn=0, tr=0, sand=0.16..0.22, oc=0.009..0.011）-> 绝不折返
    EXPECT_FALSE(should_trigger_completely_inland_uturn(
        true, 0.009, 0.009, 0.0, 0.223, 0.0, 0.0, false, 0.0));
    EXPECT_FALSE(should_trigger_completely_inland_uturn(
        true, 0.011, 0.011, 0.0, 0.162, 0.0, 0.0, false, 0.0));
    // (c) 真星草/真绿草内陆（gr>=0.20，含 1080P R1 t0193s/t0206s/t0245s）与真雪地内陆 -> 100% 保持立即折返
    EXPECT_TRUE(should_trigger_completely_inland_uturn(
        true, 0.0, 0.0, 0.0, 0.711, 0.202, 0.0, false, 0.0));
    EXPECT_TRUE(should_trigger_completely_inland_uturn(
        true, 0.0, 0.0, 0.0, 0.181, 0.721, 0.0, false, 0.0));
    EXPECT_TRUE(should_trigger_completely_inland_uturn(
        false, 0.0, 0.0, 0.0, 0.08, 0.0, 0.30, false, 0.0));
    // (d) 纯无水无滩硬质内陆（0 滩、0 浅滩、0 海）仍兜底折返
    EXPECT_TRUE(should_trigger_completely_inland_uturn(
        true, 0.0, 0.0, 0.0, 0.02, 0.0, 0.0, false, 0.0));

    // 2) 端到端闭环（L/R 对称）：进入 0 草/0 雪的湿暗沙滩浪花水线（sand≈0.20<0.28, gr=0, sn=0）连续 >=6 拍丢海时，
    //    走平视扫海重锁原海岸线，0 次触发 completely_inland 180° 折返！
    auto make_coast = [](OceanSide side) {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 1280; ++x) {
                const bool is_oc = (side == OceanSide::Left) ? (x < 480) : (x >= 800);
                if (is_oc) { row[x * 3 + 0] = 202; row[x * 3 + 1] = 126; row[x * 3 + 2] = 20; }
                else { row[x * 3 + 0] = 148; row[x * 3 + 1] = 184; row[x * 3 + 2] = 212; }
            }
        }
        return img;
    };
    // 模拟浪花暗海 + 局部湿暗沙滩（sand ≈ 0.20 < 0.28, gr == 0, sn == 0, oc == 0，避开左上/左下 HUD）
    Image dusk_surf_waterline(1280, 720, PixelFormat::BGR24, 0);
    dusk_surf_waterline.fill_bgr(42, 42, 42); // 中性深暗浪影底色（0 海、0 滩、0 草、0 雪）
    dusk_surf_waterline.fill_rect_bgr({0, 260, 1280, 72}, 148, 178, 206); // ~20% 湿沙滩带

    {
        CoordMapper pm(1280, 720);
        EXPECT_TRUE(pm.apply_profile_file(preset_720).ok());
        const auto sc_chk = segment_coastal_scene(dusk_surf_waterline.view(), nullptr, &pm, false);
        EXPECT_TRUE(sc_chk.beach_sand_ratio >= 0.14 && sc_chk.beach_sand_ratio < 0.28);
        EXPECT_TRUE(sc_chk.inland_grass_ratio < 0.05);
        EXPECT_TRUE(sc_chk.inland_snow_ratio < 0.05);
    }

    for (const OceanSide side : {OceanSide::Left, OceanSide::Right}) {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct SurfSim {
            int frames = 0;
            bool cam_down = false;
            int cam_last_y = 0;
            double cam_pitch_dy = 0.0;
            bool raised_scan_active = false;
            bool saw_false_inland_uturn = false;
            bool saw_raised_relock = false;
        } sim;

        struct Backend final : public ITouchBackend {
            explicit Backend(SurfSim& s) : sim_(s) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int y0, int, int y1, int, int, int) override {
                sim_.cam_pitch_dy += static_cast<double>(y1 - y0);
                if (sim_.cam_pitch_dy <= -80.0) sim_.raised_scan_active = true;
                return true;
            }
            bool touch_down(int ct, int, int y, int) override {
                if (ct == VirtualJoystick::kCameraContact) { sim_.cam_down = true; sim_.cam_last_y = y; }
                return true;
            }
            bool touch_move(int ct, int, int y, int) override {
                if (ct == VirtualJoystick::kCameraContact && sim_.cam_down) {
                    sim_.cam_pitch_dy += static_cast<double>(y - sim_.cam_last_y);
                    sim_.cam_last_y = y;
                    if (sim_.cam_pitch_dy <= -80.0) sim_.raised_scan_active = true;
                }
                return true;
            }
            bool touch_up(int ct) override {
                if (ct == VirtualJoystick::kCameraContact) sim_.cam_down = false;
                return true;
            }
            SurfSim& sim_;
        } backend(sim);

        struct Frames final : public IFrameSource {
            Frames(SurfSim& s, Image coast, Image surf)
                : sim_(s), coast_(std::move(coast)), surf_(std::move(surf)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                if (f < 2 || sim_.raised_scan_active) return Result<Image>::success(coast_.clone());
                return Result<Image>::success(surf_.clone());
            }
            SurfSim& sim_;
            Image coast_;
            Image surf_;
        } frames(sim, make_coast(side), dusk_surf_waterline.clone());

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (l.find("视野内彻底无海面") != std::string_view::npos) sim.saw_false_inland_uturn = true;
            if (l.find("切平视视角") != std::string_view::npos) sim.cam_pitch_dy = 0.0;
            if (l.find("丢海平视扫海重新锁定海岸") != std::string_view::npos) sim.saw_raised_relock = true;
        };
        ctx.is_stopping = [&]() { return sim.frames >= 120 || sim.saw_raised_relock || sim.saw_false_inland_uturn; };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_FALSE(sim.saw_false_inland_uturn);
        EXPECT_TRUE(sim.saw_raised_relock);
        EXPECT_EQ(res.turnarounds, 0);
    }
}

// ============================================================================
// R15 回归 4（真实 coastal_seg.onnx 实帧回归）：720P R14 (t0535s/t0542s/t0554s/t0566s,
// t0271s/t0282s/t0289s 原+镜) + R12 t0187s + 1080P R1 t0193s/t0206s/t0245s，无本地 artifacts 自动跳过。
// ============================================================================
PETIT_TEST(v10_r15_real_onnx_r14_pier_and_waterline_plus_r12_r1_regression) {
    const std::filesystem::path res_dir(PETIT_REPO_RESOURCE_DIR);
    const std::filesystem::path seg_model = res_dir / "model" / "coastal" / "coastal_seg.onnx";
    const std::filesystem::path preset_720 = res_dir / "presets" / "default_anchors.json";
    const std::filesystem::path repo_root = res_dir.parent_path().parent_path();
    const std::filesystem::path r14_frames =
        repo_root / "artifacts" / "Next-Live-20261213" / "stage-g-720p-r14" / "frames";
    const std::filesystem::path r12_frames =
        repo_root / "artifacts" / "Next-Live-20261213" / "stage-g-720p-r12" / "frames";
    const std::filesystem::path r1_frames =
        repo_root / "artifacts" / "Next-Live-20261213" / "stage-g-1080p-r1" / "frames";

    if (!std::filesystem::is_regular_file(seg_model) || !OrtRuntime::instance().available() ||
        !std::filesystem::is_regular_file(r14_frames / "stage-g-720p-r14_t0542s_masked.png") ||
        !std::filesystem::is_regular_file(r14_frames / "stage-g-720p-r14_t0554s_masked.png") ||
        !std::filesystem::is_regular_file(r14_frames / "stage-g-720p-r14_t0282s_masked.png") ||
        !std::filesystem::is_regular_file(r12_frames / "stage-g-720p-r12_t0187s_masked.png") ||
        !std::filesystem::is_regular_file(r1_frames / "stage-g-1080p-r1_t0193s_masked.png")) {
        return;
    }

    CoastalAiBundle ai;
    std::string err;
    EXPECT_TRUE(ai.segmenter.load(seg_model, 2, &err));
    EXPECT_TRUE(ai.segmenter.ready());

    CoordMapper mapper(1280, 720);
    EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

    auto flip_h = [](const ImageView& src) {
        Image dst(src.width(), src.height(), src.channels(), 0);
        const int ch = src.channels();
        for (int y = 0; y < src.height(); ++y) {
            const auto* sr = src.row(y);
            auto* dr = dst.row(y);
            for (int x = 0; x < src.width(); ++x) {
                const int rx = src.width() - 1 - x;
                for (int c = 0; c < ch; ++c) dr[rx * ch + c] = sr[x * ch + c];
            }
        }
        return dst;
    };

    auto load_720 = [&](const std::filesystem::path& p, bool mirror) {
        auto loaded = load_png_file(p);
        EXPECT_TRUE(loaded.ok() && !loaded.value.empty());
        Image f720 = (loaded.value.width() == 1280 && loaded.value.height() == 720)
                         ? std::move(loaded.value)
                         : resize(loaded.value.view(), 1280, 720, InterpMode::Area);
        return mirror ? flip_h(f720.view()) : std::move(f720);
    };

    // 1) 720P R14 t0542s（原+镜）：坡道探过中线逼近脚前 -> wide_wall_ahead=true & pure_inland_step=true！
    for (const bool mir : {false, true}) {
        const OceanSide side = mir ? OceanSide::Left : OceanSide::Right;
        const Image img = load_720(r14_frames / "stage-g-720p-r14_t0542s_masked.png", mir);
        const CoastalSceneSegment sc = segment_coastal_scene(img.view(), &ai.segmenter, &mapper, true);
        EXPECT_TRUE(sc.used_coastal_seg_onnx);
        const PierObstacleState pst = analyze_pier_obstacle(sc.pier_mask_small.view());
        const PierPhase1MoveDecision p1 = evaluate_pier_phase1_step(side, pst, true, true, 0.3, 0);
        EXPECT_TRUE(p1.wide_wall_ahead);
        EXPECT_TRUE(p1.pure_inland_step);
        EXPECT_FALSE(p1.pier_visibly_behind);
        EXPECT_FALSE(p1.exited_after_pass);
    }

    // 2) 720P R14 t0554s / t0566s（原+镜）：踩在坡道中上部 -> under_feet_px>=12k，绝对禁放行且触发 Phase 0 下坡！
    for (const std::string tag : {"t0554s", "t0566s"}) {
        for (const bool mir : {false, true}) {
            const OceanSide side = mir ? OceanSide::Left : OceanSide::Right;
            const Image img = load_720(r14_frames / ("stage-g-720p-r14_" + tag + "_masked.png"), mir);
            const CoastalSceneSegment sc = segment_coastal_scene(img.view(), &ai.segmenter, &mapper, true);
            const PierObstacleState pst = analyze_pier_obstacle(sc.pier_mask_small.view());
            const bool sf = is_pier_in_side_front(pst);
            const PierPhase1MoveDecision p1 = evaluate_pier_phase1_step(side, pst, true, true, 0.5, 0);
            EXPECT_TRUE(pst.under_feet_px >= 12000);
            EXPECT_TRUE(pst.in_no_go_zone);
            EXPECT_TRUE(sf);
            EXPECT_FALSE(p1.pier_visibly_behind);
            EXPECT_FALSE(p1.exited_after_pass);
            EXPECT_TRUE(p1.pure_inland_step);
            EXPECT_FALSE(is_pier_clear_for_inland_bypass_success(pst));
            EXPECT_TRUE(is_pier_guarded_walk_blocked(pst));
            EXPECT_FALSE(pier_phase2_should_handoff_on_exit(
                pst, sf, sc.ocean.ocean_ratio, sc.ocean.ocean_ratio, sc.raw_deep_ocean_ratio));
        }
    }

    // 3) R12 t0187s（原+镜）：桥尾在屏底侧角 -> under_feet_px==0，0 误拦且 orig 正常退出交回！
    for (const bool mir : {false, true}) {
        const OceanSide side = mir ? OceanSide::Left : OceanSide::Right;
        const Image img = load_720(r12_frames / "stage-g-720p-r12_t0187s_masked.png", mir);
        const CoastalSceneSegment sc = segment_coastal_scene(img.view(), &ai.segmenter, &mapper, true);
        const PierObstacleState pst = analyze_pier_obstacle(sc.pier_mask_small.view());
        const bool sf = is_pier_in_side_front(pst);
        EXPECT_EQ(pst.under_feet_px, 0);
        EXPECT_FALSE(pst.in_no_go_zone);
        EXPECT_FALSE(sf);
        EXPECT_TRUE(is_pier_clear_for_inland_bypass_success(pst));
        EXPECT_FALSE(is_pier_guarded_walk_blocked(pst));
        if (!mir) {
            Image surf = extend_ocean_with_surf(img.view(), sc.ocean.mask_small.view(), sc.pier_mask_small.view());
            const auto ca = analyze_coastline(surf.empty() ? sc.ocean.mask_small.view() : surf.view(), side, 115.0);
            EXPECT_TRUE(pier_phase2_should_handoff_on_exit(
                pst, sf, ca.ocean_ratio, sc.ocean.ocean_ratio, sc.raw_deep_ocean_ratio));
        }
    }

    // 4) 720P R14 t0271s/t0282s/t0289s（原+镜）绝不误触发 completely_inland；
    //    1080P R1 t0193s/t0206s/t0245s（原+镜）100% 保持触发 completely_inland！
    auto eval_inland_uturn = [&](const std::filesystem::path& p, OceanSide orig_side, bool mirror) {
        const OceanSide side = mirror ? (orig_side == OceanSide::Left ? OceanSide::Right : OceanSide::Left) : orig_side;
        const Image img = load_720(p, mirror);
        const CoastalSceneSegment sc = segment_coastal_scene(img.view(), &ai.segmenter, &mapper, true);
        Image steer;
        if (sc.ocean.ocean_ratio >= 0.025) {
            Image surf = extend_ocean_with_surf(img.view(), sc.ocean.mask_small.view(), sc.pier_mask_small.view());
            steer = petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(surf.view(), &mapper);
        } else {
            steer = petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(sc.ocean.mask_small.view(), &mapper);
        }
        petit::coastal::CoastalContourTracker trk;
        trk.reset(side);
        petit::coastal::CoastalPatrolContext pctx{};
        pctx.walking = true;
        const auto dec = trk.step_from_scene(sc, steer.view(), pctx, &mapper);
        return should_trigger_completely_inland_uturn(
            dec.ocean_lost_reason == petit::coastal::CoastalOceanLostReason::InlandNoWater,
            sc.raw_deep_ocean_ratio, sc.ocean.ocean_ratio, dec.coast.horizon_ocean_ratio,
            sc.beach_sand_ratio, sc.inland_grass_ratio, sc.inland_snow_ratio,
            sc.on_tidal_flat, sc.tidal_ratio);
    };

    for (const auto& [tag, orig_s] : std::array<std::pair<const char*, OceanSide>, 3>{{
             {"t0271s", OceanSide::Left},
             {"t0282s", OceanSide::Left},
             {"t0289s", OceanSide::Right},
         }}) {
        for (const bool mir : {false, true}) {
            EXPECT_FALSE(eval_inland_uturn(
                r14_frames / (std::string("stage-g-720p-r14_") + tag + "_masked.png"), orig_s, mir));
        }
    }
    for (const std::string tag : {"t0193s", "t0206s", "t0245s"}) {
        for (const bool mir : {false, true}) {
            EXPECT_TRUE(eval_inland_uturn(
                r1_frames / ("stage-g-1080p-r1_" + tag + "_masked.png"), OceanSide::Left, mir));
        }
    }
}

// ============================================================================
// R16 回归 1（R16-A HUD 遮挡补全）：
// 左上 HUD 右沿窄条 (rh>=5 行) 与下沿先行探出 (bh>=12 列) 均可靠补全被遮挡码头，
// 同时零星噪点 (<4000px) 与屏底桥尾残片 100% 零误补。
// ============================================================================
PETIT_TEST(v10_r16_hud_occluded_pier_narrow_edge_and_bottom_completion) {
    // (a) 仅紧贴左上 HUD 右沿的窄条码头（rh=6 行 = 24px@720p，raw_total_720 >= 4000，模拟 R14 t0718s 远距探头）
    {
        Image narrow_right(320, 180, PixelFormat::Gray8, 0);
        // x=84..129 (45 列), y=26..32 (6 行): 45*6=270 small px = 4320px@720p，且完全位于 HUD 右沿外
        for (int y = 26; y < 32; ++y) {
            for (int x = 84; x < 129; ++x) narrow_right.row(y)[x] = 255;
        }
        const PierObstacleState pst = analyze_pier_obstacle(narrow_right.view());
        EXPECT_TRUE(pst.total_px >= 8000);
        EXPECT_TRUE(pst.side_front_px >= 8000);
        EXPECT_TRUE(pst.pier_left_x_720.has_value() && *pst.pier_left_x_720 < 220.0);
    }

    // (b) 仅紧贴左上 HUD 下沿探出的码头（rh=0, bh=50 列, raw_total_720 >= 4000，模拟 side=L 下沿先露头）
    {
        Image bottom_only(320, 180, PixelFormat::Gray8, 0);
        // x=16..66 (50 列), y=61..70 (9 行): 450 small px = 7200px@720p
        for (int y = 61; y < 70; ++y) {
            for (int x = 16; x < 66; ++x) bottom_only.row(y)[x] = 255;
        }
        const PierObstacleState pst = analyze_pier_obstacle(bottom_only.view());
        EXPECT_TRUE(pst.total_px >= 18000);
        EXPECT_TRUE(pst.side_front_px >= 18000);
        EXPECT_TRUE(pst.pier_top_y_720.has_value() && *pst.pier_top_y_720 < 200.0);
    }

    // (c) 反例：紧贴 HUD 右沿或下沿的零星小噪点 (<4000px@720p) 与屏底桥尾残片 100% 零误补
    {
        Image tiny_noise_r(320, 180, PixelFormat::Gray8, 0);
        for (int y = 26; y < 32; ++y) {
            for (int x = 84; x < 98; ++x) tiny_noise_r.row(y)[x] = 255; // 84*16 = 1344px < 4000
        }
        const PierObstacleState pst_nr = analyze_pier_obstacle(tiny_noise_r.view());
        EXPECT_EQ(pst_nr.total_px, 1344);
        EXPECT_EQ(pst_nr.side_front_px, 0);

        Image tiny_noise_b(320, 180, PixelFormat::Gray8, 0);
        for (int y = 61; y < 65; ++y) {
            for (int x = 20; x < 44; ++x) tiny_noise_b.row(y)[x] = 255; // 96*16 = 1536px < 4000
        }
        const PierObstacleState pst_nb = analyze_pier_obstacle(tiny_noise_b.view());
        EXPECT_EQ(pst_nb.total_px, 1536);
        EXPECT_EQ(pst_nb.side_front_px, 0);

        Image rear_tail(320, 180, PixelFormat::Gray8, 0);
        for (int y = 148; y < 176; ++y) {
            for (int x = 180; x < 240; ++x) rear_tail.row(y)[x] = 255;
        }
        const PierObstacleState pst_rt = analyze_pier_obstacle(rear_tail.view());
        EXPECT_EQ(pst_rt.ahead_px, 0);
        EXPECT_EQ(pst_rt.side_front_px, 0);
        EXPECT_FALSE(pst_rt.detected);
        EXPECT_FALSE(pst_rt.in_no_go_zone);
    }
}

// ============================================================================
// R16 回归 2（R16-A 疾跑见桥初露即刹禁向海压弯 + 疾跑单帧触发 vs 步行 2 帧去抖，L/R 严格对称）
// ============================================================================
// ============================================================================
// R16 回归 3（R16-B 晨昏玫瑰灰棕干沙滩 vs 暮色洋红石砖/高纹理石砖/中性灰石/星草/雪地反例，原+镜）
// ============================================================================
PETIT_TEST(v10_r16_dusk_neutral_rose_sand_vs_bricks_and_inland_negatives_lr) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::exists(preset_720));
    CoordMapper mapper(1280, 720);
    EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

    auto flip_h = [](const ImageView& src) {
        Image dst(src.width(), src.height(), src.channels(), 0);
        const int ch = src.channels();
        for (int y = 0; y < src.height(); ++y) {
            const auto* sr = src.row(y);
            auto* dr = dst.row(y);
            for (int x = 0; x < src.width(); ++x) {
                const int rx = src.width() - 1 - x;
                for (int c = 0; c < ch; ++c) dr[rx * ch + c] = sr[x * ch + c];
            }
        }
        return dst;
    };

    // 1) 正例：精确复现 R15 t0804s 实测三档晨昏玫瑰灰棕干沙滩像素（原+镜）
    //    dry_sand_top=(R=147,G=140,B=142), dry_sand_mid=(134,124,122), mid_sand_right=(121,108,107)
    {
        Image dusk_sand(1280, 720, PixelFormat::BGR24, 0);
        dusk_sand.fill_rect_bgr({0, 0, 1280, 240}, 142, 140, 147);
        dusk_sand.fill_rect_bgr({0, 240, 1280, 240}, 122, 124, 134);
        dusk_sand.fill_rect_bgr({0, 480, 1280, 240}, 107, 108, 121);
        const Image dusk_sand_m = flip_h(dusk_sand.view());
        for (const bool mir : {false, true}) {
            const Image& cur = mir ? dusk_sand_m : dusk_sand;
            const CoastalSceneSegment sc = segment_coastal_scene(cur.view(), nullptr, &mapper, false);
            EXPECT_TRUE(sc.beach_sand_ratio >= 0.75);
            EXPECT_TRUE(sc.inland_grass_ratio < 0.02);
            EXPECT_TRUE(sc.inland_snow_ratio < 0.02);
            petit::coastal::CoastalContourTracker trk(petit::coastal::PatrolTrackerConfig::tight_shore());
            trk.reset(mir ? OceanSide::Right : OceanSide::Left);
            const auto dec = trk.step_from_scene(sc, {}, {}, &mapper);
            EXPECT_TRUE(dec.ocean_lost_reason != petit::coastal::CoastalOceanLostReason::InlandNoWater);
            EXPECT_FALSE(should_trigger_completely_inland_uturn(
                dec.ocean_lost_reason == petit::coastal::CoastalOceanLostReason::InlandNoWater,
                sc.raw_deep_ocean_ratio, sc.ocean.ocean_ratio, dec.coast.horizon_ocean_ratio,
                sc.beach_sand_ratio, sc.inland_grass_ratio, sc.inland_snow_ratio,
                sc.on_tidal_flat, sc.tidal_ratio));
        }
    }

    // 2) 反例 1：暮色洋红平石砖 (R=116, G=84, B=84, S=70, R-B=32) -> 绝不误计沙滩、必判真内陆
    {
        Image magenta_brick(1280, 720, PixelFormat::BGR24, 0);
        magenta_brick.fill_bgr(84, 84, 116);
        const Image magenta_brick_m = flip_h(magenta_brick.view());
        for (const Image* cur : std::array<const Image*, 2>{&magenta_brick, &magenta_brick_m}) {
            const CoastalSceneSegment sc = segment_coastal_scene(cur->view(), nullptr, &mapper, false);
            EXPECT_TRUE(sc.beach_sand_ratio < 0.05);
            EXPECT_TRUE(should_trigger_completely_inland_uturn(
                true, 0.0, 0.0, 0.0, sc.beach_sand_ratio, sc.inland_grass_ratio, sc.inland_snow_ratio, false, 0.0));
        }
    }

    // 3) 反例 2：高纹理玫瑰灰石砖广场（8x8 砖块降采样至 320x180 为 2x2 砖格，即使颜色落在晨昏区间，梯度 gx+gy>14 必须被 smooth_px 挡在沙滩外）
    {
        Image textured_plaza(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = textured_plaza.row(y);
            for (int x = 0; x < 1280; ++x) {
                const bool bright = (((x / 8) + (y / 8)) % 2) == 0;
                const int d = bright ? 22 : -22;
                row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(118 + d, 0, 255));
                row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(120 + d, 0, 255));
                row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(132 + d, 0, 255));
            }
        }
        const Image textured_plaza_m = flip_h(textured_plaza.view());
        for (const Image* cur : std::array<const Image*, 2>{&textured_plaza, &textured_plaza_m}) {
            const CoastalSceneSegment sc = segment_coastal_scene(cur->view(), nullptr, &mapper, false);
            EXPECT_TRUE(sc.beach_sand_ratio < 0.05);
        }
    }

    // 4) 反例 3：纯中性灰平石 (140,140,140) 与冷灰平石 (B=176,G=175,R=174) -> 0 误计沙滩
    {
        for (const auto& [b, g, r] : std::array<std::tuple<std::uint8_t, std::uint8_t, std::uint8_t>, 2>{{
                 {140, 140, 140},
                 {176, 175, 174},
             }}) {
            Image stone(1280, 720, PixelFormat::BGR24, 0);
            stone.fill_bgr(b, g, r);
            const CoastalSceneSegment sc = segment_coastal_scene(stone.view(), nullptr, &mapper, false);
            EXPECT_TRUE(sc.beach_sand_ratio < 0.05);
            EXPECT_TRUE(sc.inland_snow_ratio < 0.05);
        }
    }
}

// ============================================================================
// R16 回归 4（真实 coastal_seg.onnx 全量实帧回归）：
// - R15 t0804s / t0816s（原+镜）：beach_sand_ratio >= 0.50 且 compInland == false；
// - 1080P R1 t0193s/t0206s/t0245s（星草）& t0384s（村庄屋门前）& 1080P R2 03a（石砖广场）：100% 保持 compInland == true；
// - R11 t0115s/t0225s/t0452s、R12 t0187s、R14 t0282s/t0542s/t0554s/t0718s 零退化；
// 本地无 artifacts 时自动跳过，不影响干净 CI。
// ============================================================================
PETIT_TEST(v10_r16_real_onnx_r15_dusk_sand_pier_and_village_inland_regression) {
    const std::filesystem::path res_dir(PETIT_REPO_RESOURCE_DIR);
    const std::filesystem::path seg_model = res_dir / "model" / "coastal" / "coastal_seg.onnx";
    const std::filesystem::path preset_720 = res_dir / "presets" / "default_anchors.json";
    const std::filesystem::path repo_root = res_dir.parent_path().parent_path();
    const std::filesystem::path art_root = repo_root / "artifacts" / "Next-Live-20261213";
    const std::filesystem::path r15_frames = art_root / "stage-g-720p-r15" / "frames";
    const std::filesystem::path r14_frames = art_root / "stage-g-720p-r14" / "frames";
    const std::filesystem::path r12_frames = art_root / "stage-g-720p-r12" / "frames";
    const std::filesystem::path r11_frames = art_root / "stage-g-720p-r11" / "frames";
    const std::filesystem::path r1_frames = art_root / "stage-g-1080p-r1" / "frames";
    const std::filesystem::path r2_village = art_root / "stage-g-1080p-r2" / "03a-prerestart-first-frame-masked.png";

    if (!std::filesystem::is_regular_file(seg_model) || !OrtRuntime::instance().available() ||
        !std::filesystem::is_regular_file(r15_frames / "stage-g-720p-r15_t0804s_masked.png") ||
        !std::filesystem::is_regular_file(r1_frames / "stage-g-1080p-r1_t0193s_masked.png") ||
        !std::filesystem::is_regular_file(r1_frames / "stage-g-1080p-r1_t0384s_masked.png") ||
        !std::filesystem::is_regular_file(r2_village)) {
        return;
    }

    CoastalAiBundle ai;
    std::string err;
    EXPECT_TRUE(ai.segmenter.load(seg_model, 2, &err));
    EXPECT_TRUE(ai.segmenter.ready());

    CoordMapper mapper(1280, 720);
    EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

    auto flip_h = [](const ImageView& src) {
        Image dst(src.width(), src.height(), src.channels(), 0);
        const int ch = src.channels();
        for (int y = 0; y < src.height(); ++y) {
            const auto* sr = src.row(y);
            auto* dr = dst.row(y);
            for (int x = 0; x < src.width(); ++x) {
                const int rx = src.width() - 1 - x;
                for (int c = 0; c < ch; ++c) dr[rx * ch + c] = sr[x * ch + c];
            }
        }
        return dst;
    };

    auto load_720 = [&](const std::filesystem::path& p, bool mirror) {
        auto loaded = load_png_file(p);
        EXPECT_TRUE(loaded.ok() && !loaded.value.empty());
        Image f720 = (loaded.value.width() == 1280 && loaded.value.height() == 720)
                         ? std::move(loaded.value)
                         : resize(loaded.value.view(), 1280, 720, InterpMode::Area);
        return mirror ? flip_h(f720.view()) : std::move(f720);
    };

    auto eval_scene_and_inland = [&](const std::filesystem::path& p, OceanSide orig_side, bool mirror) {
        const OceanSide side = mirror ? (orig_side == OceanSide::Left ? OceanSide::Right : OceanSide::Left) : orig_side;
        const Image img = load_720(p, mirror);
        const CoastalSceneSegment sc = segment_coastal_scene(img.view(), &ai.segmenter, &mapper, true);
        EXPECT_TRUE(sc.used_coastal_seg_onnx);
        Image steer;
        if (sc.ocean.ocean_ratio >= 0.025) {
            Image surf = extend_ocean_with_surf(img.view(), sc.ocean.mask_small.view(), sc.pier_mask_small.view());
            steer = petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(surf.view(), &mapper);
        } else {
            steer = petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(sc.ocean.mask_small.view(), &mapper);
        }
        petit::coastal::CoastalContourTracker trk(petit::coastal::PatrolTrackerConfig::tight_shore());
        trk.reset(side);
        const auto dec = trk.step_from_scene(sc, steer.view(), {}, &mapper);
        const bool comp = should_trigger_completely_inland_uturn(
            dec.ocean_lost_reason == petit::coastal::CoastalOceanLostReason::InlandNoWater,
            sc.raw_deep_ocean_ratio, sc.ocean.ocean_ratio, dec.coast.horizon_ocean_ratio,
            sc.beach_sand_ratio, sc.inland_grass_ratio, sc.inland_snow_ratio,
            sc.on_tidal_flat, sc.tidal_ratio);
        return std::pair{sc, comp};
    };

    // 1) R15 t0804s & t0816s（原+镜，4/4）：晨昏玫瑰灰棕开阔干沙滩恢复 >=0.50 且零误折返！
    for (const std::string tag : {"t0804s", "t0816s"}) {
        const auto fp = r15_frames / ("stage-g-720p-r15_" + tag + "_masked.png");
        if (!std::filesystem::is_regular_file(fp)) continue;
        for (const bool mir : {false, true}) {
            const auto [sc, comp] = eval_scene_and_inland(fp, OceanSide::Left, mir);
            EXPECT_TRUE(sc.beach_sand_ratio >= 0.50);
            EXPECT_FALSE(comp);
        }
    }

    // 2) 1080P R1 t0193s/t0206s/t0245s（真星草内陆，6/6）：100% 保持 compInland == true！
    for (const std::string tag : {"t0193s", "t0206s", "t0245s"}) {
        for (const bool mir : {false, true}) {
            const auto [sc, comp] = eval_scene_and_inland(
                r1_frames / ("stage-g-1080p-r1_" + tag + "_masked.png"), OceanSide::Left, mir);
            (void)sc;
            EXPECT_TRUE(comp);
        }
    }

    // 3) 村庄屋门前 (1080P R1 t0384s) 与内陆村庄石砖广场 (1080P R2 03a)（原+镜，4/4）：
    //    绝不误计为高沙滩 (<0.20) 且 100% 保持 compInland == true！
    for (const auto& vp : std::array<std::filesystem::path, 2>{
             r1_frames / "stage-g-1080p-r1_t0384s_masked.png",
             r2_village,
         }) {
        for (const bool mir : {false, true}) {
            const auto [sc, comp] = eval_scene_and_inland(vp, OceanSide::Left, mir);
            EXPECT_TRUE(sc.beach_sand_ratio < 0.20);
            EXPECT_TRUE(comp);
        }
    }

    // 4) 既有 R11/R12/R14 回归帧零退化 + R14 t0718s 左上 HUD 窄条码头可靠补全至预警区。
    for (const std::string tag : {"t0115s", "t0225s", "t0452s"}) {
        const auto fp = r11_frames / ("stage-g-720p-r11_" + tag + "_masked.png");
        if (!std::filesystem::is_regular_file(fp)) continue;
        for (const bool mir : {false, true}) {
            const auto [sc, comp] = eval_scene_and_inland(fp, OceanSide::Left, mir);
            EXPECT_TRUE(sc.beach_sand_ratio >= 0.45);
            EXPECT_FALSE(comp);
        }
    }
    if (std::filesystem::is_regular_file(r12_frames / "stage-g-720p-r12_t0187s_masked.png")) {
        for (const bool mir : {false, true}) {
            const auto [sc, comp] =
                eval_scene_and_inland(r12_frames / "stage-g-720p-r12_t0187s_masked.png", OceanSide::Right, mir);
            EXPECT_TRUE(sc.beach_sand_ratio >= 0.50);
            EXPECT_FALSE(comp);
            const PierObstacleState pst = analyze_pier_obstacle(sc.pier_mask_small.view());
            EXPECT_EQ(pst.ahead_px, 0);
            EXPECT_EQ(pst.side_front_px, 0);
        }
    }
    if (std::filesystem::is_regular_file(r14_frames / "stage-g-720p-r14_t0282s_masked.png")) {
        for (const bool mir : {false, true}) {
            const auto [sc, comp] =
                eval_scene_and_inland(r14_frames / "stage-g-720p-r14_t0282s_masked.png", OceanSide::Left, mir);
            (void)sc;
            EXPECT_FALSE(comp);
        }
    }
    if (std::filesystem::is_regular_file(r14_frames / "stage-g-720p-r14_t0718s_masked.png")) {
        const Image img = load_720(r14_frames / "stage-g-720p-r14_t0718s_masked.png", false);
        const CoastalSceneSegment sc = segment_coastal_scene(img.view(), &ai.segmenter, &mapper, true);
        const PierObstacleState pst = analyze_pier_obstacle(sc.pier_mask_small.view());
        EXPECT_TRUE(pst.total_px >= 12000);
        EXPECT_TRUE(pst.side_front_px >= 12000);
    }
}

PETIT_TEST(v10_dock_trap_counts_only_consecutive_post_bypass_failures) {
    detail::DockTrapFailureWindow failures;
    PierObstacleState dock{};
    dock.under_feet_px = 1500;
    PierObstacleState not_trapped{};
    not_trapped.under_feet_px = 1499;
    not_trapped.near_feet_px = 5999;
    not_trapped.total_px = 39999;

    // A successful bypass, a non-dock result, or missing evidence breaks the sequence.
    EXPECT_FALSE(failures.record_failed_bypass(&dock, 100.0));
    failures.reset();
    EXPECT_FALSE(failures.record_failed_bypass(&dock, 101.0));
    EXPECT_FALSE(failures.record_failed_bypass(&not_trapped, 102.0));
    EXPECT_FALSE(failures.record_failed_bypass(&dock, 103.0));
    EXPECT_FALSE(failures.record_failed_bypass(nullptr, 104.0));
    EXPECT_FALSE(failures.record_failed_bypass(&dock, 105.0));
    EXPECT_TRUE(failures.record_failed_bypass(&dock, 150.0)); // exactly 45 s
    EXPECT_FALSE(failures.record_failed_bypass(&dock, 151.0)); // trigger consumed the pair
    EXPECT_FALSE(failures.record_failed_bypass(&dock, 197.0)); // >45 s starts a new pair
    EXPECT_TRUE(failures.record_failed_bypass(&dock, 198.0));

    // Preserve the original alternative evidence and inclusive thresholds.
    PierObstacleState close_deck{};
    close_deck.near_feet_px = 6000;
    PierObstacleState large_deck{};
    large_deck.total_px = 40000;
    EXPECT_FALSE(failures.record_failed_bypass(&close_deck, 200.0));
    EXPECT_TRUE(failures.record_failed_bypass(&large_deck, 201.0));
}

PETIT_TEST(v10_startup_coast_veto_requires_positive_independent_inland_evidence) {
    CoordMapper mapper(1280, 720);
    Image grass(1280, 720, PixelFormat::BGR24, 0);
    grass.fill_bgr(40, 169, 63);
    const CoastalSceneSegment inland =
        segment_coastal_scene(grass.view(), nullptr, &mapper, /*allow_onnx=*/false);
    EXPECT_TRUE(detail::has_classic_startup_inland_evidence(inland));

    CoastalSceneSegment scene = inland;
    scene.used_coastal_seg_onnx = true;
    EXPECT_FALSE(detail::has_classic_startup_inland_evidence(scene));
    EXPECT_FALSE(detail::has_classic_startup_inland_evidence(CoastalSceneSegment{}));

    // A classic detector's weak/dark-ocean miss alone is not enough; preserve
    // beach, tide, and independent ocean evidence even with substantial grass.
    scene = inland;
    scene.beach_sand_ratio = 0.12;
    EXPECT_FALSE(detail::has_classic_startup_inland_evidence(scene));
    scene = inland;
    scene.on_tidal_flat = true;
    EXPECT_FALSE(detail::has_classic_startup_inland_evidence(scene));
    scene = inland;
    scene.tidal_ratio = 0.05;
    EXPECT_FALSE(detail::has_classic_startup_inland_evidence(scene));
    scene = inland;
    scene.ocean.ocean_ratio = 0.015;
    EXPECT_FALSE(detail::has_classic_startup_inland_evidence(scene));
    scene = inland;
    scene.raw_deep_ocean_ratio = 0.015;
    EXPECT_FALSE(detail::has_classic_startup_inland_evidence(scene));

    // 冬季高亮冷白雪地（无沙滩、经典零深海/浅滩）同样触发开局内陆否决，防止浅蓝雪地广场被 ONNX 误判为海洋；
    // 一旦存在真实沙滩或经典海洋证据则绝不否决冬季真实海岸线。
    CoastalSceneSegment winter_snow{};
    winter_snow.used_coastal_seg_onnx = false;
    winter_snow.inland_snow_ratio = 0.48;
    winter_snow.beach_sand_ratio = 0.0;
    winter_snow.ocean.ocean_ratio = 0.0;
    winter_snow.raw_deep_ocean_ratio = 0.0;
    EXPECT_TRUE(detail::has_classic_startup_inland_evidence(winter_snow));

    CoastalSceneSegment winter_coast = winter_snow;
    winter_coast.beach_sand_ratio = 0.14;
    EXPECT_FALSE(detail::has_classic_startup_inland_evidence(winter_coast));

    winter_coast = winter_snow;
    winter_coast.ocean.ocean_ratio = 0.02;
    EXPECT_FALSE(detail::has_classic_startup_inland_evidence(winter_coast));
}

PETIT_TEST(v10_patrol_config_validates_auto_jump_strict_bool) {
    const auto ok_def = parse_and_validate_patrol_fishing_config("{}", 165.0, "PetitCoastalFishing");
    EXPECT_TRUE(ok_def.ok);
    EXPECT_FALSE(ok_def.config.auto_jump);

    const auto ok_true = parse_and_validate_patrol_fishing_config(
        R"({"auto_jump":true})", 165.0, "PetitCoastalFishing");
    EXPECT_TRUE(ok_true.ok);
    EXPECT_TRUE(ok_true.config.auto_jump);

    const auto bad_str = parse_and_validate_patrol_fishing_config(
        R"({"auto_jump":"true"})", 165.0, "PetitCoastalFishing");
    EXPECT_FALSE(bad_str.ok);
    EXPECT_EQ(bad_str.reject_code, std::string("CONFIG_TYPE_MISMATCH"));

    const auto bad_int = parse_and_validate_patrol_fishing_config(
        R"({"auto_jump":1})", 165.0, "PetitCoastalFishing");
    EXPECT_FALSE(bad_int.ok);
    EXPECT_EQ(bad_int.reject_code, std::string("CONFIG_TYPE_MISMATCH"));
}

// 上游 #1789：巡逻主视带（y ∈ [110, 600)@720p）海面占比必须忽略顶部远海地平线（y < 110），
// 并在海面真正进入中带后迅速越过 kPatrolOceanMinRatio (0.08)。
PETIT_TEST(v10_horizon_patrol_band_ocean_ratio_ignores_top_horizon) {
    constexpr int w = 320;
    constexpr int h = 180;
    Image horizon_only(w, h, 1, 0);
    // 顶部 y ∈ [0, 27) 对应 720p y ∈ [0, 108)：占全图 15%，但主视带 y ∈ [27, 150) 为 0%。
    const int top_end = h * 108 / 720;
    for (int y = 0; y < top_end; ++y) {
        std::fill_n(horizon_only.row(y), w, static_cast<std::uint8_t>(255));
    }
    EXPECT_TRUE(patrol_internal::patrol_band_ocean_ratio(horizon_only.view()) < 1e-6);

    Image patrol_entered = horizon_only.clone();
    const int y0 = h * 110 / 720;
    const int y1 = h * 210 / 720;
    for (int y = y0; y < y1; ++y) {
        std::fill_n(patrol_entered.row(y), w, static_cast<std::uint8_t>(255));
    }
    const double entered_ratio = patrol_internal::patrol_band_ocean_ratio(patrol_entered.view());
    EXPECT_TRUE(entered_ratio >= patrol_internal::kPatrolOceanMinRatio);
    EXPECT_TRUE(entered_ratio > 0.18 && entered_ratio < 0.23);
}
