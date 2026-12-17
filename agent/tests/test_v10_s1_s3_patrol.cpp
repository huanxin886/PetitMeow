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
#include "../src/task_internal.hpp"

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
    EXPECT_TRUE(param->find("use_map")->as_bool(false));
    EXPECT_TRUE(param->find("continuous_sprint") != nullptr && param->find("continuous_sprint")->is_bool());
    EXPECT_TRUE(param->find("continuous_sprint")->as_bool(false));

    const auto iface_doc = parse_json(read_text_file(interface_path));
    EXPECT_TRUE(iface_doc.ok());
    const JsonValue* options = iface_doc.value.find("option");
    EXPECT_TRUE(options != nullptr && options->is_object());
    const JsonValue* opt_po = options->find("CoastalFish_PatrolOnly");
    EXPECT_TRUE(opt_po != nullptr && opt_po->is_object());
    EXPECT_EQ(opt_po->find("default_case")->as_string(), std::string("off"));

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
                        EXPECT_EQ(topt->find("CoastalFish_PatrolOnly")->as_string(), std::string("off"));
                        EXPECT_EQ(topt->find("CoastalFish_UseMap")->as_string(), std::string("on"));
                        EXPECT_EQ(topt->find("CoastalFish_ContinuousSprint")->as_string(), std::string("smart"));
                        saw_coastal_preset_locked = true;
                    } else if (pname == "CoastalPatrolAcceptance") {
                        EXPECT_EQ(topt->find("CoastalFish_PatrolOnly")->as_string(), std::string("on"));
                        EXPECT_EQ(topt->find("CoastalFish_UseMap")->as_string(), std::string("off"));
                        EXPECT_EQ(topt->find("CoastalFish_ContinuousSprint")->as_string(), std::string("smart"));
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
                // 喂 2 帧无海画面触发松杆（release_move），随后恢复正常海岸帧检验自动重开。
                if (!sim_.injected_drop_phase && sim_.sprint_taps == 1 && sim_.first_tap_t > 0.0 &&
                    (clock_.now_s() - sim_.first_tap_t) >= 4.2) {
                    sim_.injected_drop_phase = true;
                    sim_.drop_frames_left = 2;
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
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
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
PETIT_TEST(v10_stage_g_pier_inland_bypass_grass_early_stop_and_sprint_bound) {
    CoordMapper mapper(1280, 720);

    // 11a. 白盒验证 detail::should_abort_inland_bypass_for_terrain：
    //      - 宽暖干沙滩豁免（允许绕桥）；
    //      - 赶海青绿浅滩豁免（高 gr 但高 oc / on_tidal_flat，绝不误杀实机 t0210s）；
    //      - 脚下踏入带黄星绿草地或低海高草/高雪立即早停！
    {
        Image dry_sand(320, 180, PixelFormat::BGR24, 0);
        dry_sand.fill_bgr(145, 188, 218);
        CoastalSceneSegment sc_sand = segment_coastal_scene(dry_sand.view(), nullptr, &mapper, false);
        EXPECT_FALSE(detail::should_abort_inland_bypass_for_terrain(dry_sand.view(), sc_sand, 0.0, true));

        Image tidal_green(320, 180, PixelFormat::BGR24, 0);
        tidal_green.fill_bgr(68, 165, 78);
        CoastalSceneSegment sc_tidal{};
        sc_tidal.inland_grass_ratio = 0.65;
        sc_tidal.raw_deep_ocean_ratio = 0.24;
        sc_tidal.ocean.ocean_ratio = 0.27;
        sc_tidal.on_tidal_flat = false;
        EXPECT_FALSE(detail::should_abort_inland_bypass_for_terrain(tidal_green.view(), sc_tidal, 0.27, true));
        sc_tidal.raw_deep_ocean_ratio = 0.02;
        sc_tidal.ocean.ocean_ratio = 0.03;
        sc_tidal.on_tidal_flat = true;
        EXPECT_FALSE(detail::should_abort_inland_bypass_for_terrain(tidal_green.view(), sc_tidal, 0.03, true));

        // 沙滩->草地交界：脚下已进入绿草（含黄色星纹干扰）且视野无清晰海面 -> 立即早停！
        Image grass_with_stars(320, 180, PixelFormat::BGR24, 0);
        grass_with_stars.fill_bgr(145, 188, 218);
        grass_with_stars.fill_rect_bgr({70, 70, 180, 95}, 45, 165, 55);   // 脚下绿草带
        grass_with_stars.fill_rect_bgr({120, 95, 36, 36}, 115, 220, 245); // 黄色星纹装饰
        CoastalSceneSegment sc_edge = segment_coastal_scene(grass_with_stars.view(), nullptr, &mapper, false);
        EXPECT_TRUE(detail::should_abort_inland_bypass_for_terrain(grass_with_stars.view(), sc_edge, 0.0, true));

        CoastalSceneSegment sc_snow{};
        sc_snow.inland_snow_ratio = 0.30;
        sc_snow.beach_sand_ratio = 0.20;
        EXPECT_TRUE(detail::should_abort_inland_bypass_for_terrain(dry_sand.view(), sc_snow, 0.02, true));
    }

    // 11b. 端到端持续疾跑 + 宽木码头遇草地边界早停与返海回退（0 踩码头、0 抛竿、0 开图）。
    {
        struct PierGrassSim {
            double x_inland = 0.12; // <=0 海面, [0, 0.45) 可见海+木码头, [0.45, 0.78) 无海宽沙滩, >=0.78 绿草地边界
            double max_x_inland = 0.12;
            bool touched_grass_edge = false;
            bool recovered_to_beach_after_grass = false;
            bool saw_controlled_inland_mag = false;
            bool saw_seaward_recovery_move = false;
            bool stepped_on_pier = false;
            int frames = 0;
            bool move_down = false;
            double cur_mag = 0.0;
            double cur_dx_norm = 0.0;
        } sim;

        RecordingClock clock;
        const Point joy_center = mapper.point("joystick_center");
        const double outer_r = VirtualJoystick::kDefaultRadius720;

        class PierGrassTouchBackend final : public ITouchBackend {
        public:
            PierGrassTouchBackend(PierGrassSim& s, Point jc, double r) : sim_(s), jc_(jc), r_(r) {}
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
                if (contact == 0) update_move(x, y);
                return true;
            }
            bool touch_move(int contact, int x, int y, int) override {
                events.push_back({"move", contact, x, y, x, y});
                if (contact == 0) update_move(x, y);
                return true;
            }
            bool touch_up(int contact) override {
                events.push_back({"up", contact, 0, 0, 0, 0});
                if (contact == 0) {
                    sim_.move_down = false;
                    sim_.cur_mag = 0.0;
                    sim_.cur_dx_norm = 0.0;
                }
                return true;
            }
            std::vector<TouchEvent> events;

        private:
            void update_move(int x, int y) {
                sim_.move_down = true;
                const double dx = static_cast<double>(x - jc_.x);
                const double dy = static_cast<double>(y - jc_.y);
                const double dist = std::hypot(dx, dy);
                sim_.cur_mag = (r_ > 1e-6) ? (dist / r_) : 0.0;
                sim_.cur_dx_norm = (dist > 1e-6) ? (dx / dist) : 0.0;
                // 海面在右侧：dx < 0 向内陆（左），dx > 0 向海侧（右）。
                if (sim_.cur_dx_norm <= -0.35 && sim_.cur_mag < 0.85 && sim_.cur_mag >= 0.45) {
                    sim_.saw_controlled_inland_mag = true;
                }
                if (sim_.touched_grass_edge && sim_.cur_dx_norm >= 0.35) {
                    sim_.saw_seaward_recovery_move = true;
                }
            }
            PierGrassSim& sim_;
            Point jc_;
            double r_;
        };

        class PierGrassFrameSource final : public IFrameSource {
        public:
            PierGrassFrameSource(PierGrassSim& s, const CoordMapper& m) : sim_(s), mapper_(m) {}
            Result<Image> capture() override {
                ++sim_.frames;
                if (sim_.move_down) {
                    // 按摇杆横向分量与幅值更新横向内陆位置（左为内陆 +x_inland，右为向海 -x_inland）。
                    sim_.x_inland = std::clamp(sim_.x_inland - sim_.cur_dx_norm * sim_.cur_mag * 0.18, 0.05, 3.0);
                    if (sim_.x_inland > sim_.max_x_inland) sim_.max_x_inland = sim_.x_inland;
                    if (sim_.x_inland >= 0.78) sim_.touched_grass_edge = true;
                    if (sim_.touched_grass_edge && sim_.x_inland <= 0.42) {
                        sim_.recovered_to_beach_after_grass = true;
                    }
                }

                Image img(320, 180, PixelFormat::BGR24, 0);
                if (sim_.x_inland >= 0.78) {
                    // 触及绿草地边界：脚下与中下大面积绿草 + 黄色星纹，海面完全消失。
                    img.fill_bgr(45, 165, 55);
                    img.fill_rect_bgr({105, 85, 42, 34}, 115, 220, 245);
                    img.fill_rect_bgr({250, 0, 70, 180}, 185, 205, 215); // 最右侧残余干沙滩边
                } else {
                    // 宽沙滩走廊（[0.05, 0.45) 可见右侧海面与紧贴海面的宽木码头，[0.45, 0.78) 还原实机 t0221s 无海宽沙滩）。
                    img.fill_bgr(185, 205, 215);
                    if (sim_.x_inland < 0.45) {
                        const int ocean_x0 =
                            std::clamp(static_cast<int>(std::lround(195.0 + sim_.x_inland * 210.0)), 195, 295);
                        img.fill_rect_bgr({ocean_x0, 0, 320 - ocean_x0, 180}, 195, 125, 18);
                        // 宽木码头始终紧贴海面边缘伸向内陆（脚下 near_feet_px=0 未踩上码头）。
                        if (!sim_.recovered_to_beach_after_grass) {
                            const int pier_x0 = std::max(70, ocean_x0 - 110);
                            const int pier_w = std::min(120, 320 - pier_x0);
                            img.fill_rect_bgr({pier_x0, 22, pier_w, 50}, 55, 105, 165);
                        }
                    }
                }
                // 顶部主世界小地图外环 + 右下角疾跑黄光环（模拟进入绕码头前持续疾跑开启态）。
                if (sim_.frames <= 4) {
                    draw_sprint_button_overlay(img, {240, 148}, 0.25, true);
                }
                return Result<Image>::success(std::move(img));
            }

        private:
            PierGrassSim& sim_;
            const CoordMapper& mapper_;
        };

        PierGrassTouchBackend backend(sim, joy_center, outer_r);
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        PierGrassFrameSource frames(sim, mapper);
        std::vector<std::string> logs;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
        ctx.is_stopping = [&]() {
            return sim.frames >= 120 || (sim.recovered_to_beach_after_grass && sim.frames >= 28);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");

        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.saw_controlled_inland_mag);
        EXPECT_TRUE(sim.touched_grass_edge);
        // 一旦触及草地边界必须立即早停并退回沙滩，绝不扎入内陆草地纵深（旧实现 2.55s 全速会冲过 2.5+）！
        EXPECT_TRUE(sim.max_x_inland < 1.35);
        EXPECT_TRUE(sim.saw_seaward_recovery_move);
        EXPECT_TRUE(sim.recovered_to_beach_after_grass);
        EXPECT_FALSE(sim.stepped_on_pier);

        bool saw_early_stop_log = false;
        for (const auto& l : logs) {
            if (l.find("内陆草地/雪地边界") != std::string::npos) {
                saw_early_stop_log = true;
            }
            EXPECT_EQ(l.find("启用地图寻路返回海边"), std::string::npos);
        }
        EXPECT_TRUE(saw_early_stop_log);
        for (const auto& ev : backend.events) {
            if (ev.kind == "click" || ev.kind == "down") {
                EXPECT_FALSE(ev.x >= 1060 && ev.y <= 180);
            }
        }
    }
}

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
PETIT_TEST(v10_pier_bypass_strict_horizontal_mirror_symmetry) {
    auto flip_mask_h = [](const ImageView& src) -> Image {
        Image dst(src.width(), src.height(), src.channels(), 0);
        for (int y = 0; y < src.height(); ++y) {
            const std::uint8_t* sr = src.row(y);
            std::uint8_t* dr = dst.row(y);
            for (int x = 0; x < src.width(); ++x) {
                const int mx = src.width() - 1 - x;
                for (int c = 0; c < src.channels(); ++c) {
                    dr[mx * src.channels() + c] = sr[x * src.channels() + c];
                }
            }
        }
        return dst;
    };

    CoordMapper mapper(1280, 720);

    // 13a. 纯掩膜级精确水平镜像：analyze_pier_obstacle / is_pier_in_side_front / plan_coastal_contour_2d。
    {
        Image ocean_left(320, 180, PixelFormat::Gray8, 0);
        Image pier_left(320, 180, PixelFormat::Gray8, 0);
        for (int y = 0; y < 180; ++y) {
            for (int x = 0; x < 115; ++x) {
                ocean_left.row(y)[x] = 255;
            }
        }
        for (int y = 32; y < 86; ++y) {
            for (int x = 60; x < 188; ++x) {
                pier_left.row(y)[x] = 255;
            }
        }
        const Image ocean_right = flip_mask_h(ocean_left.view());
        const Image pier_right = flip_mask_h(pier_left.view());

        const PierObstacleState pl = analyze_pier_obstacle(pier_left.view());
        const PierObstacleState pr = analyze_pier_obstacle(pier_right.view());
        EXPECT_TRUE(pl.detected);
        EXPECT_TRUE(pl.in_no_go_zone);
        EXPECT_EQ(pl.detected, pr.detected);
        EXPECT_EQ(pl.blocking_center, pr.blocking_center);
        EXPECT_EQ(pl.in_no_go_zone, pr.in_no_go_zone);
        EXPECT_EQ(pl.total_px, pr.total_px);
        EXPECT_EQ(pl.ahead_px, pr.ahead_px);
        EXPECT_EQ(pl.near_feet_px, pr.near_feet_px);
        EXPECT_EQ(pl.side_front_px, pr.side_front_px);
        EXPECT_TRUE(pl.pier_right_x_720.has_value() && pr.pier_left_x_720.has_value());
        EXPECT_NEAR(*pl.pier_right_x_720 + *pr.pier_left_x_720, 1280.0, 1e-6);
        EXPECT_NEAR(*pl.pier_left_x_720 + *pr.pier_right_x_720, 1280.0, 1e-6);
        EXPECT_NEAR(*pl.pier_cx_720 + *pr.pier_cx_720, 1280.0, 1e-6);
        EXPECT_EQ(is_pier_in_side_front(pl), is_pier_in_side_front(pr));

        const auto plan_l = plan_coastal_contour_2d(ocean_left.view(), OceanSide::Left, pier_left.view(), 50.0);
        const auto plan_r = plan_coastal_contour_2d(ocean_right.view(), OceanSide::Right, pier_right.view(), 50.0);
        EXPECT_TRUE(plan_l.has_value() && plan_r.has_value());
        EXPECT_NEAR(plan_l->player_ocean_dist_px, plan_r->player_ocean_dist_px, 1e-3);
        EXPECT_NEAR(plan_l->dist_to_lane_px, plan_r->dist_to_lane_px, 1e-3);
        EXPECT_NEAR(plan_l->ahead_walkable_width_px_720, plan_r->ahead_walkable_width_px_720, 1e-3);
        EXPECT_NEAR(plan_l->target_x_720 + plan_r->target_x_720, 1280.0, 1.0);
        EXPECT_NEAR(plan_l->bearing_deg + plan_r->bearing_deg, 0.0, 0.5);
        EXPECT_NEAR(plan_l->preview_bearing_deg + plan_r->preview_bearing_deg, 0.0, 0.5);
        // 两者均应明显向各自内陆侧偏转绕桥（Left: +bearing 向右；Right: -bearing 向左）。
        EXPECT_TRUE(plan_l->bearing_deg > 10.0);
        EXPECT_TRUE(plan_r->bearing_deg < -10.0);

        // 13a-2. 施加非对称移动端 HUD 掩膜：
        // (i) 右海宽木坡道伸入左上 HUD 区域 (x<335, y<245) 后，仍完整还原左端界并引导向左绕避；
        Image ocean_r_wide(320, 180, PixelFormat::Gray8, 0);
        Image pier_r_wide(320, 180, PixelFormat::Gray8, 0);
        for (int y = 0; y < 180; ++y) {
            for (int x = 215; x < 320; ++x) ocean_r_wide.row(y)[x] = 255;
        }
        for (int y = 26; y < 82; ++y) {
            for (int x = 18; x < 245; ++x) pier_r_wide.row(y)[x] = 255;
        }
        const Image ocean_r_hud = petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(ocean_r_wide.view(), &mapper);
        const Image pier_r_hud = petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(pier_r_wide.view(), &mapper);
        const PierObstacleState pr_hud = analyze_pier_obstacle(pier_r_hud.view());
        EXPECT_TRUE(pr_hud.detected);
        EXPECT_TRUE(pr_hud.in_no_go_zone);
        EXPECT_TRUE(pr_hud.pier_left_x_720.has_value());
        // 左上 HUD 补全必须还原真实坡道左端（< 120px），绝不被 HUD 右缘截断至 >= 335px！
        EXPECT_TRUE(*pr_hud.pier_left_x_720 < 120.0);
        const auto plan_r_hud =
            plan_coastal_contour_2d(ocean_r_hud.view(), OceanSide::Right, pier_r_hud.view(), 50.0);
        EXPECT_TRUE(plan_r_hud.has_value());
        EXPECT_TRUE(plan_r_hud->bearing_deg < -15.0);

        // (ii) 过桥退出阶段：码头退至脚旁最外角 (y∈[408,458], x<=350 vs x>=930) 时双侧均对称释放 side_front。
        Image exit_pier_l(320, 180, PixelFormat::Gray8, 0);
        for (int y = 103; y < 130; ++y) {
            for (int x = 12; x < 88; ++x) exit_pier_l.row(y)[x] = 255;
        }
        const Image exit_pier_r = flip_mask_h(exit_pier_l.view());
        const PierObstacleState exit_l = analyze_pier_obstacle(exit_pier_l.view());
        const PierObstacleState exit_r = analyze_pier_obstacle(exit_pier_r.view());
        EXPECT_EQ(exit_l.side_front_px, 0);
        EXPECT_EQ(exit_r.side_front_px, 0);
        EXPECT_FALSE(is_pier_in_side_front(exit_l));
        EXPECT_FALSE(is_pier_in_side_front(exit_r));
    }

    // 13b. CoastalContourTracker 与 compute_mask_pier_bypass_step 双侧镜像一致性。
    {
        Image ocean_l(320, 180, PixelFormat::Gray8, 0);
        Image pier_l(320, 180, PixelFormat::Gray8, 0);
        for (int y = 0; y < 180; ++y) {
            for (int x = 0; x < 110; ++x) ocean_l.row(y)[x] = 255;
        }
        for (int y = 34; y < 86; ++y) {
            for (int x = 70; x < 176; ++x) pier_l.row(y)[x] = 255;
        }
        const Image ocean_r = flip_mask_h(ocean_l.view());
        const Image pier_r = flip_mask_h(pier_l.view());

        petit::coastal::CoastalContourTracker trk_l;
        petit::coastal::CoastalContourTracker trk_r;
        trk_l.reset(OceanSide::Left);
        trk_r.reset(OceanSide::Right);
        petit::coastal::CoastalPatrolContext pctx{};
        pctx.walking = true;
        const auto dl = trk_l.step_from_masks(ocean_l.view(), pier_l.view(), pctx);
        const auto dr = trk_r.step_from_masks(ocean_r.view(), pier_r.view(), pctx);
        EXPECT_TRUE(dl.pier_in_no_go_zone && dr.pier_in_no_go_zone);
        EXPECT_EQ(dl.need_pivot, dr.need_pivot);
        EXPECT_NEAR(std::cos(dl.recommended_move_angle_rad) + std::cos(dr.recommended_move_angle_rad), 0.0, 1e-6);
        EXPECT_NEAR(std::sin(dl.recommended_move_angle_rad), std::sin(dr.recommended_move_angle_rad), 1e-6);

        // 三阶段绕桥步进严格镜像：InlandClearance -> SeawardReturn -> HandedOffToPatrol。
        const auto st1_l = petit::coastal::compute_mask_pier_bypass_step(OceanSide::Left, dl.pier, dl.coast, false);
        const auto st1_r = petit::coastal::compute_mask_pier_bypass_step(OceanSide::Right, dr.pier, dr.coast, false);
        EXPECT_EQ(st1_l.stage, petit::coastal::MaskPierBypassStage::InlandClearance);
        EXPECT_EQ(st1_r.stage, petit::coastal::MaskPierBypassStage::InlandClearance);
        EXPECT_NEAR(std::cos(st1_l.joystick.angle_rad) + std::cos(st1_r.joystick.angle_rad), 0.0, 1e-6);
        EXPECT_NEAR(std::sin(st1_l.joystick.angle_rad), std::sin(st1_r.joystick.angle_rad), 1e-6);

        PierObstacleState cleared_pier{};
        CoastlineAnalysis low_oc_l{};
        low_oc_l.ocean_ratio = 0.05;
        CoastlineAnalysis low_oc_r = low_oc_l;
        const auto st2_l = petit::coastal::compute_mask_pier_bypass_step(OceanSide::Left, cleared_pier, low_oc_l, true);
        const auto st2_r = petit::coastal::compute_mask_pier_bypass_step(OceanSide::Right, cleared_pier, low_oc_r, true);
        EXPECT_EQ(st2_l.stage, petit::coastal::MaskPierBypassStage::SeawardReturn);
        EXPECT_EQ(st2_r.stage, petit::coastal::MaskPierBypassStage::SeawardReturn);
        EXPECT_NEAR(std::cos(st2_l.joystick.angle_rad) + std::cos(st2_r.joystick.angle_rad), 0.0, 1e-6);
        EXPECT_NEAR(std::sin(st2_l.joystick.angle_rad), std::sin(st2_r.joystick.angle_rad), 1e-6);

        CoastlineAnalysis ok_oc_l{};
        ok_oc_l.ocean_ratio = 0.22;
        ok_oc_l.steer_err_x_720 = 0.0;
        CoastlineAnalysis ok_oc_r = ok_oc_l;
        const auto st3_l = petit::coastal::compute_mask_pier_bypass_step(OceanSide::Left, cleared_pier, ok_oc_l, true);
        const auto st3_r = petit::coastal::compute_mask_pier_bypass_step(OceanSide::Right, cleared_pier, ok_oc_r, true);
        EXPECT_EQ(st3_l.stage, petit::coastal::MaskPierBypassStage::HandedOffToPatrol);
        EXPECT_EQ(st3_r.stage, petit::coastal::MaskPierBypassStage::HandedOffToPatrol);
    }

    // 13c. coastal_micro_runner 双侧镜像端到端绕桥回归（含非对称移动 HUD 遮罩 + 过顶归岸交接）。
    {
        auto run_micro_mirror = [&](OceanSide side) -> petit::coastal::CoastalMicroResult {
            RecordingClock clock;
            RecordingTouchBackend hw;
            TouchGuard guard(hw, capability_for_backend(BackendMode::Shizuku));
            int tick = 0;

            class MirrorMicroFrames final : public IFrameSource {
            public:
                MirrorMicroFrames(OceanSide s, int& t) : side_(s), tick_(t) {}
                Result<Image> capture() override {
                    const int idx = tick_++;
                    Image img(320, 180, PixelFormat::BGR24, 0);
                    img.fill_bgr(185, 205, 215);
                    // 海面紧贴海侧边界。
                    const int oc_w = 105;
                    if (side_ == OceanSide::Left) {
                        img.fill_rect_bgr({0, 0, oc_w, 180}, 195, 125, 18);
                    } else {
                        img.fill_rect_bgr({320 - oc_w, 0, oc_w, 180}, 195, 125, 18);
                    }
                    // 前 3 拍木栈桥在正前方禁区（覆盖 center_roi），第 4~5 拍退到脚后释放，第 6 拍重锁岸线。
                    if (idx < 3) {
                        const int py = 28 + idx * 8;
                        if (side_ == OceanSide::Left) {
                            img.fill_rect_bgr({75, py, 120, 48}, 55, 105, 165);
                        } else {
                            img.fill_rect_bgr({320 - 75 - 120, py, 120, 48}, 55, 105, 165);
                        }
                    }
                    return Result<Image>::success(std::move(img));
                }

            private:
                OceanSide side_;
                int& tick_;
            } frames(side, tick);

            TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;

            petit::coastal::CoastalMicroConfig mcfg{};
            mcfg.mode = petit::coastal::CoastalMicroMode::FishingSlice;
            mcfg.patrol_only = true;
            mcfg.enable_tongs = false;
            mcfg.use_onnx = false;
            mcfg.max_slice_s = 6.0;
            mcfg.tick_interval_s = 0.20;
            mcfg.initial_ocean_side = side;
            return petit::coastal::run_coastal_micro_slice(ctx, mcfg);
        };

        const auto mr_l = run_micro_mirror(OceanSide::Left);
        const auto mr_r = run_micro_mirror(OceanSide::Right);
        EXPECT_TRUE(mr_l.ok && mr_r.ok);
        EXPECT_EQ(mr_l.outcome, petit::coastal::CoastalMicroOutcome::ObstacleCleared);
        EXPECT_EQ(mr_r.outcome, petit::coastal::CoastalMicroOutcome::ObstacleCleared);
        EXPECT_EQ(mr_l.obstacle_bypasses, 1);
        EXPECT_EQ(mr_r.obstacle_bypasses, 1);
        EXPECT_EQ(mr_l.active_ocean_side, OceanSide::Left);
        EXPECT_EQ(mr_r.active_ocean_side, OceanSide::Right);
    }

    // 13d. run_coastal_fishing_from_json 完整实机主循环严格左右镜像物理仿真（含真实非对称移动 HUD）：
    //      OceanSide::Left（海在左）与 OceanSide::Right（海在右，水平镜像同一木栈桥与草地边界）
    //      均必须精准优雅绕桥并重锁海岸，0 踩桥、0 扎草地、双侧净空高度对称！
    {
        struct WorldRunMetrics {
            PatrolFishingResult result{};
            bool saw_clean_bypass_log = false;
            bool stepped_on_pier = false;
            bool entered_grass = false;
            double max_inland_px = 0.0;
            double min_pier_gap_px = 1e9;
            double final_fwd_px = 0.0;
        };

        auto run_world_sim = [&](OceanSide side) -> WorldRunMetrics {
            WorldRunMetrics m{};
            struct WorldState {
                double inland_px = 26.0;   // 距水岸线内陆距离（320x180 像素坐标，1px=4px@720p）
                double fwd_px = 0.0;       // 沿海岸推进距离
                bool move_down = false;
                double dx_norm = 0.0;
                double dy_norm = 0.0;
                double mag = 0.0;
                int frames = 0;
            } st;
            // 木栈桥世界矩形：inland ∈ [-40, +58]（探出沙滩 232px@720p），fwd ∈ [42, 84]（长 168px@720p）；
            // 内陆绿草地从 inland >= 135（宽沙滩外缘）开始。
            constexpr double kPierInlandMax = 58.0;
            constexpr double kPierFwdMin = 42.0;
            constexpr double kPierFwdMax = 84.0;
            constexpr double kGrassInlandMin = 135.0;

            RecordingClock clock;
            const Point joy_center = mapper.point("joystick_center");
            const double outer_r = VirtualJoystick::kDefaultRadius720;

            class WorldTouch final : public ITouchBackend {
            public:
                WorldTouch(WorldState& s, Point jc, double r) : st_(s), jc_(jc), r_(r) {}
                bool click(int, int, int, int) override { return true; }
                bool swipe(int, int, int, int, int, int, int) override { return true; }
                bool touch_down(int contact, int x, int y, int) override {
                    if (contact == 0) update(x, y);
                    return true;
                }
                bool touch_move(int contact, int x, int y, int) override {
                    if (contact == 0) update(x, y);
                    return true;
                }
                bool touch_up(int contact) override {
                    if (contact == 0) {
                        st_.move_down = false;
                        st_.dx_norm = 0.0;
                        st_.dy_norm = 0.0;
                        st_.mag = 0.0;
                    }
                    return true;
                }

            private:
                void update(int x, int y) {
                    st_.move_down = true;
                    const double dx = static_cast<double>(x - jc_.x);
                    const double dy = static_cast<double>(y - jc_.y);
                    const double d = std::hypot(dx, dy);
                    st_.mag = (r_ > 1e-6) ? std::min(1.0, d / r_) : 0.0;
                    st_.dx_norm = (d > 1e-6) ? (dx / d) : 0.0;
                    st_.dy_norm = (d > 1e-6) ? (dy / d) : 0.0;
                }
                WorldState& st_;
                Point jc_;
                double r_;
            } backend(st, joy_center, outer_r);

            class WorldFrames final : public IFrameSource {
            public:
                WorldFrames(OceanSide side, WorldState& s, WorldRunMetrics& metrics)
                    : side_(side), st_(s), m_(metrics) {}

                Result<Image> capture() override {
                    ++st_.frames;
                    if (st_.move_down && st_.mag > 0.1) {
                        const double inland_sign = (side_ == OceanSide::Left) ? 1.0 : -1.0;
                        const double step_px = 6.5 * st_.mag;
                        st_.inland_px = std::clamp(st_.inland_px + st_.dx_norm * inland_sign * step_px, 6.0, 220.0);
                        st_.fwd_px += (-st_.dy_norm) * step_px;
                    }
                    m_.max_inland_px = std::max(m_.max_inland_px, st_.inland_px);
                    m_.final_fwd_px = st_.fwd_px;
                    if (st_.fwd_px >= kPierFwdMin && st_.fwd_px <= kPierFwdMax) {
                        m_.min_pier_gap_px = std::min(m_.min_pier_gap_px, st_.inland_px - kPierInlandMax);
                        if (st_.inland_px < kPierInlandMax - 2.0) {
                            m_.stepped_on_pier = true;
                        }
                    }
                    if (st_.inland_px >= kGrassInlandMin) {
                        m_.entered_grass = true;
                    }

                    // 严格水平镜像渲染 320x180 世界画面（角色脚底位于 (159.5, 105)）：
                    Image img(320, 180, PixelFormat::BGR24, 0);
                    const int player_y = 105;
                    for (int y = 0; y < 180; ++y) {
                        std::uint8_t* row = img.row(y);
                        const double world_fwd = st_.fwd_px + static_cast<double>(player_y - y);
                        const int sand_band = (static_cast<int>(std::floor(world_fwd / 8.0)) & 1);
                        for (int x = 0; x < 320; ++x) {
                            const double dx_from_center =
                                (side_ == OceanSide::Left) ? (static_cast<double>(x) - 159.5)
                                                           : (159.5 - static_cast<double>(x));
                            const double world_inland = st_.inland_px + dx_from_center;
                            std::uint8_t b = 185, g = 205, r = 215;
                            if (world_inland <= 0.0) {
                                b = 195; g = 125; r = 18; // 深蓝海面
                            } else if (world_inland >= kGrassInlandMin) {
                                b = 45; g = 165; r = 55; // 绿草地内陆边界
                            } else if (sand_band != 0) {
                                b = 162; g = 184; r = 196; // 随世界坐标滚动的沙滩纹理
                            }
                            if (world_fwd >= kPierFwdMin && world_fwd <= kPierFwdMax &&
                                world_inland >= -40.0 && world_inland <= kPierInlandMax) {
                                b = 55; g = 105; r = 165; // 探入海面的木栈桥结构
                            }
                            row[x * 3 + 0] = b;
                            row[x * 3 + 1] = g;
                            row[x * 3 + 2] = r;
                        }
                    }
                    // 叠加固定位置的真实移动端非对称 HUD 遮挡条（左上备忘录 + 左下摇杆 + 右下按钮），不随海侧镜像！
                    img.fill_rect_bgr({0, 0, 320, 22}, 90, 90, 90);
                    img.fill_rect_bgr({0, 22, 82, 38}, 110, 110, 110);
                    img.fill_rect_bgr({0, 102, 96, 78}, 100, 100, 100);
                    img.fill_rect_bgr({242, 132, 78, 48}, 100, 100, 100);
                    return Result<Image>::success(std::move(img));
                }

            private:
                OceanSide side_;
                WorldState& st_;
                WorldRunMetrics& m_;
            } frames(side, st, m);

            TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
            AlwaysIdleHudProbe hud;
            std::vector<std::string> logs;

            TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &touch;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            int post_bypass_frames = 0;
            ctx.is_stopping = [&]() {
                if (m.saw_clean_bypass_log) {
                    ++post_bypass_frames;
                }
                return st.frames >= 180 || (m.saw_clean_bypass_log && post_bypass_frames >= 4 && st.fwd_px >= kPierFwdMax + 25.0);
            };
            // 实时监控绕桥成功日志以便优雅通过并恢复常规巡海后收尾。
            ctx.log = [&](std::string_view line) {
                logs.emplace_back(line);
                if (line.find("木码头绕行完成并重新锁定海岸线") != std::string_view::npos) {
                    m.saw_clean_bypass_log = true;
                }
            };

            m.result = run_coastal_fishing_from_json(
                ctx,
                R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
            EXPECT_EQ(touch.active_count(), 0);
            EXPECT_EQ(m.result.casts_attempted, 0);
            return m;
        };

        const WorldRunMetrics left_m = run_world_sim(OceanSide::Left);
        const WorldRunMetrics right_m = run_world_sim(OceanSide::Right);

        EXPECT_TRUE(left_m.saw_clean_bypass_log);
        EXPECT_TRUE(right_m.saw_clean_bypass_log);
        EXPECT_TRUE(left_m.result.obstacle_bypasses >= 1);
        EXPECT_TRUE(right_m.result.obstacle_bypasses >= 1);
        EXPECT_EQ(left_m.result.turnarounds, 0);
        EXPECT_EQ(right_m.result.turnarounds, 0);
        EXPECT_FALSE(left_m.stepped_on_pier);
        EXPECT_FALSE(right_m.stepped_on_pier);
        EXPECT_FALSE(left_m.entered_grass);
        EXPECT_FALSE(right_m.entered_grass);
        // 双侧均已彻底跨过木栈桥且最大内陆偏移对称（差值 <= 18 small-px = 72px@720p）。
        EXPECT_TRUE(left_m.final_fwd_px >= 90.0);
        EXPECT_TRUE(right_m.final_fwd_px >= 90.0);
        EXPECT_TRUE(std::abs(left_m.max_inland_px - right_m.max_inland_px) <= 18.0);
    }
}

// 14. 疾跑点按三指防断触与原地零位移 <=4.5s 自愈回归：
//     - 子测 A：contact 0 + contact 1 持握期间调用 tap_slot("sprint_button") 必须先释放 contact 1，
//       全程并发手指 <= 2（0 次 0+1+2 三指并发），且 contact 0 保持满推不断触并补发保活 MOVE；
//     - 子测 B：同 gen 连续 2 次点按疾跑仍 vis_spr=0 时必须停止盲点并主动松杆校准重按自愈（绝不连点 3~7 次）；
//     - 子测 C：关闭疾跑下左摇杆静默断触原地零推进，必须在 <= 4.5s（远低于 10s A.4 红线）内自动重按自愈。
PETIT_TEST(v10_sprint_tap_joystick_drop_recovery_and_no_three_finger) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::is_regular_file(preset_720));

    // 子测 A：VirtualJoystick::tap_slot("sprint_button") 零三指并发 + contact 0 零断触保活。
    {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct ConcurrencyTracker final : public ITouchBackend {
            bool active[TouchGuard::kMaxContacts]{};
            int max_concurrent = 0;
            bool saw_c2_down = false;
            bool c1_down_during_c2 = false;
            bool c0_down_during_c2 = false;
            bool saw_c0_move_after_c2_up = false;
            bool c2_has_lifted = false;

            int active_cnt() const {
                int n = 0;
                for (bool a : active) {
                    if (a) ++n;
                }
                return n;
            }
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int contact, int, int, int) override {
                if (contact >= 0 && contact < TouchGuard::kMaxContacts) {
                    active[contact] = true;
                }
                max_concurrent = std::max(max_concurrent, active_cnt());
                if (contact == VirtualJoystick::kActionContact) {
                    saw_c2_down = true;
                    c1_down_during_c2 = active[VirtualJoystick::kCameraContact];
                    c0_down_during_c2 = active[VirtualJoystick::kMoveContact];
                }
                return true;
            }
            bool touch_move(int contact, int, int, int) override {
                if (c2_has_lifted && contact == VirtualJoystick::kMoveContact) {
                    saw_c0_move_after_c2_up = true;
                }
                return true;
            }
            bool touch_up(int contact) override {
                if (contact >= 0 && contact < TouchGuard::kMaxContacts) {
                    active[contact] = false;
                }
                if (contact == VirtualJoystick::kActionContact) {
                    c2_has_lifted = true;
                }
                return true;
            }
        } hw;

        TouchGuard touch(hw, capability_for_backend(BackendMode::Shizuku));
        VirtualJoystick stick(touch, mapper, clock);

        CruiseControlOptions opts{};
        opts.enforce_outer_ring = true;
        opts.min_outer_ratio = 0.96;
        EXPECT_TRUE(stick.drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0, opts));
        const std::uint64_t gen0 = stick.move_hold_generation();
        const double since0 = stick.move_full_outer_since_s();

        // 先按住 contact 1 镜头指不放。
        const auto slew = stick.slew_camera(45.0, 0.0, /*keep_contact_held=*/true);
        EXPECT_TRUE(slew.ok);
        EXPECT_TRUE(stick.is_camera_held());

        // 再点击疾跑：必须先释放 contact 1，绝不产生 0+1+2 三指并发，同时 contact 0 零断触且补发保活 MOVE。
        clock.advance(0.50);
        EXPECT_TRUE(stick.tap_slot("sprint_button", 0.04, /*resume_move=*/true));
        EXPECT_TRUE(hw.saw_c2_down);
        EXPECT_TRUE(hw.c0_down_during_c2);
        EXPECT_FALSE(hw.c1_down_during_c2);
        EXPECT_TRUE(hw.max_concurrent <= 2);
        EXPECT_TRUE(hw.saw_c0_move_after_c2_up);
        EXPECT_FALSE(stick.is_camera_held());
        EXPECT_TRUE(stick.is_move_outer_ring_held(0.96));
        EXPECT_EQ(stick.move_hold_generation(), gen0);
        EXPECT_NEAR(stick.move_full_outer_since_s(), since0, 1e-9);
        stick.release_all();
        EXPECT_EQ(touch.active_count(), 0);
    }

    // 子测 B：同 gen 连续 2 次点按疾跑仍 vis_spr=0 -> 停止盲点并主动松杆校准重按自愈，<=4.5s 恢复疾跑与推进。
    {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());
        const Point sprint_pt = mapper.point("sprint_button");

        struct BlindSprintSim {
            bool move_down = false;
            int move_down_gen = 0;
            bool game_stick_dropped = false;
            bool recovered_via_reseat = false;
            bool yellow_lit = false;
            bool saw_yellow_lit_after_reseat = false;
            int taps_after_reseat = 0;
            int taps_during_dropped_gen = 0;
            int total_taps = 0;
            double drop_start_t = -1.0;
            double recover_t = -1.0;
            int max_concurrent = 0;
            int frames = 0;
            bool active[TouchGuard::kMaxContacts]{};
        } sim;

        class DropOnSprintBackend final : public ITouchBackend {
        public:
            DropOnSprintBackend(BlindSprintSim& s, const RecordingClock& clk, Point sp)
                : sim_(s), clock_(clk), sp_(sp) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int contact, int x, int y, int) override {
                if (contact >= 0 && contact < TouchGuard::kMaxContacts) {
                    sim_.active[contact] = true;
                }
                int cnt = 0;
                for (bool a : sim_.active) {
                    if (a) ++cnt;
                }
                sim_.max_concurrent = std::max(sim_.max_concurrent, cnt);
                if (contact == VirtualJoystick::kMoveContact) {
                    sim_.move_down = true;
                    ++sim_.move_down_gen;
                    if (sim_.game_stick_dropped && !sim_.recovered_via_reseat) {
                        // 主动松杆并重按左摇杆后，模拟游戏侧恢复接收左摇杆！
                        sim_.game_stick_dropped = false;
                        sim_.recovered_via_reseat = true;
                        sim_.recover_t = clock_.now_s();
                    }
                } else if (contact == VirtualJoystick::kActionContact &&
                           std::hypot(static_cast<double>(x - sp_.x), static_cast<double>(y - sp_.y)) <= 16.0) {
                    ++sim_.total_taps;
                    if (!sim_.recovered_via_reseat) {
                        // 首次点按疾跑模拟游戏侧左摇杆瞬时断触（后续同 gen 疾跑始终无法亮黄光）。
                        if (!sim_.game_stick_dropped) {
                            sim_.game_stick_dropped = true;
                            sim_.drop_start_t = clock_.now_s();
                        }
                        ++sim_.taps_during_dropped_gen;
                        sim_.yellow_lit = false;
                    } else {
                        ++sim_.taps_after_reseat;
                        sim_.yellow_lit = !sim_.yellow_lit;
                        if (sim_.yellow_lit) {
                            sim_.saw_yellow_lit_after_reseat = true;
                        }
                    }
                }
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int contact) override {
                if (contact >= 0 && contact < TouchGuard::kMaxContacts) {
                    sim_.active[contact] = false;
                }
                if (contact == VirtualJoystick::kMoveContact) {
                    sim_.move_down = false;
                    sim_.yellow_lit = false;
                }
                return true;
            }

        private:
            BlindSprintSim& sim_;
            const RecordingClock& clock_;
            Point sp_;
        } backend(sim, clock, sprint_pt);

        class DropOnSprintFrames final : public IFrameSource {
        public:
            DropOnSprintFrames(const CoordMapper& m, BlindSprintSim& s) : mapper_(m), sim_(s) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                if (!sim_.game_stick_dropped) {
                    return Result<Image>::success(
                        make_scrolling_patrol_frame(scroll_idx_++, mapper_, true, sim_.yellow_lit));
                }
                // 断触期间画面停止纵向推进，仅在平滑滩面叠加高 MAD 亮暗微扰（模拟水波/镜头偏航伪运动且无 ORB 角点），
                // 确保普通 land_stationary 与 ORB 不提前抢答，精准检验 update_continuous_sprint 盲点上限主动自愈！
                Image img(mapper_.frame_width(), mapper_.frame_height(), PixelFormat::BGR24, 0);
                const double s = std::max(0.25, mapper_.scale());
                const int ocean_end_x = static_cast<int>(std::lround(570.0 * s));
                constexpr int kShimmers[5] = {-18, 6, -6, 18, 0};
                const int shimmer = kShimmers[f % 5];
                for (int y = 0; y < img.height(); ++y) {
                    std::uint8_t* row = img.row(y);
                    for (int x = 0; x < img.width(); ++x) {
                        if (x < ocean_end_x) {
                            row[x * 3 + 0] = 192;
                            row[x * 3 + 1] = 122;
                            row[x * 3 + 2] = 22;
                        } else {
                            row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(118 + shimmer, 0, 255));
                            row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(162 + shimmer, 0, 255));
                            row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(194 + shimmer, 0, 255));
                        }
                    }
                }
                draw_sprint_button_overlay(img, mapper_.point("sprint_button"), mapper_.scale(), sim_.yellow_lit);
                return Result<Image>::success(std::move(img));
            }

        private:
            const CoordMapper& mapper_;
            BlindSprintSim& sim_;
            int scroll_idx_ = 0;
        } frames(mapper, sim);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        std::vector<std::string> logs;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
        ctx.is_stopping = [&]() {
            return sim.frames >= 220 || (sim.recovered_via_reseat && sim.yellow_lit && (clock.now_s() - sim.recover_t) >= 1.5);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");

        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(res.turnarounds, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.max_concurrent <= 2);
        // 核心断言：同 gen 在 vis_spr=0 下最多只允许点按 2 次即触发主动重按自愈，绝不盲点 3~7 次！
        EXPECT_EQ(sim.taps_during_dropped_gen, 2);
        EXPECT_TRUE(sim.recovered_via_reseat);
        EXPECT_TRUE(sim.saw_yellow_lit_after_reseat);
        EXPECT_EQ(sim.taps_after_reseat, 1);
        EXPECT_TRUE(sim.drop_start_t > 0.0 && sim.recover_t > sim.drop_start_t);
        EXPECT_TRUE((sim.recover_t - sim.drop_start_t) <= 4.5);

        bool saw_blind_recover_log = false;
        for (const auto& l : logs) {
            if (l.find("停止盲点并主动松杆校准重按左摇杆自愈") != std::string::npos) {
                saw_blind_recover_log = true;
            }
        }
        EXPECT_TRUE(saw_blind_recover_log);
    }

    // 子测 C：关闭疾跑下的原地静默断触，必须在 <=4.5s 内（远低于 10s A.4 红线）检出并主动重按自愈且 0 掉头。
    {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct SilentDropSim {
            bool dropped = false;
            bool reseated = false;
            int move_downs = 0;
            double drop_t = -1.0;
            double recover_t = -1.0;
            int scroll_idx = 0;
            int frames = 0;
        } sim;

        class SilentDropBackend final : public ITouchBackend {
        public:
            SilentDropBackend(SilentDropSim& s, const RecordingClock& clk) : sim_(s), clock_(clk) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int contact, int, int, int) override {
                if (contact == VirtualJoystick::kMoveContact) {
                    ++sim_.move_downs;
                    if (sim_.dropped && !sim_.reseated) {
                        sim_.dropped = false;
                        sim_.reseated = true;
                        sim_.recover_t = clock_.now_s();
                    }
                }
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }

        private:
            SilentDropSim& sim_;
            const RecordingClock& clock_;
        } backend(sim, clock);

        class SilentDropFrames final : public IFrameSource {
        public:
            SilentDropFrames(const CoordMapper& m, const RecordingClock& clk, SilentDropSim& s)
                : mapper_(m), clock_(clk), sim_(s) {}
            Result<Image> capture() override {
                ++sim_.frames;
                // 正常推进 5 帧后模拟游戏侧左摇杆静默断触（画面冻结在原地），直到主动重按左摇杆才恢复滚动。
                if (!sim_.dropped && !sim_.reseated && sim_.move_downs >= 1 && sim_.frames >= 8) {
                    sim_.dropped = true;
                    sim_.drop_t = clock_.now_s();
                }
                if (!sim_.dropped) {
                    ++sim_.scroll_idx;
                }
                return Result<Image>::success(make_scrolling_patrol_frame(sim_.scroll_idx, mapper_, true, false));
            }

        private:
            const CoordMapper& mapper_;
            const RecordingClock& clock_;
            SilentDropSim& sim_;
        } frames(mapper, clock, sim);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.is_stopping = [&]() {
            return sim.frames >= 180 || (sim.reseated && (clock.now_s() - sim.recover_t) >= 1.5);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");

        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(res.turnarounds, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.reseated);
        EXPECT_TRUE(sim.drop_t > 0.0 && sim.recover_t > sim.drop_t);
        // 严格低于 A.4 10s 红线，必须在 <=4.5s 内自愈！
        EXPECT_TRUE((sim.recover_t - sim.drop_t) <= 4.5);
    }
}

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
PETIT_TEST(v10_r4_wave_yaw_stall_under_8s_pier_bypass_abort_and_uturn_cap) {
    // 子测 A：主巡航原地停滞 + 剧烈浪花闪烁 + 水平摆镜（无空圈 HUD、关疾跑），
    // 修复 curved_moving 反号误判后，必须在 <8.0s 内完成重按并升级脱困（绝不静默站桩 35s）。
    {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);

        struct YawStallSim {
            int frames = 0;
            int move_downs = 0;
            double walk_start_t = -1.0;
            double first_reseat_t = -1.0;
            double escape_t = -1.0;
            int yaw_offset_px = 0;
        } sim;

        struct YawStallBackend final : public ITouchBackend {
            YawStallBackend(YawStallSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int ct, int, int, int) override {
                if (ct == VirtualJoystick::kMoveContact) {
                    ++sim_.move_downs;
                    if (sim_.move_downs == 1) {
                        sim_.walk_start_t = clk_.now_s();
                    } else if (sim_.first_reseat_t < 0.0) {
                        sim_.first_reseat_t = clk_.now_s();
                    }
                }
                return true;
            }
            bool touch_move(int ct, int x, int, int) override {
                if (ct == VirtualJoystick::kCameraContact) {
                    // 记录水平摆镜方向用于合成原地水平平移帧（sdy == 0, sdx != 0）。
                    sim_.yaw_offset_px = std::clamp(sim_.yaw_offset_px + ((x % 2 == 0) ? 16 : -16), -48, 48);
                }
                return true;
            }
            bool touch_up(int) override { return true; }
            YawStallSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct YawStallFrames final : public IFrameSource {
            YawStallFrames(YawStallSim& s) : sim_(s) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                Image img(1280, 720, PixelFormat::BGR24, 0);
                // 质数周期水平摆动海岸线 + 剧烈拍岸白浪闪烁，确保 0.40s(4 帧) 相邻采样帧间 sdx != 0、land_mad > 5，
                // 且纵向滚动 sdy 恒为 0（精确还原原地左右摆镜零前进场景，迫使 curved_moving 与无推进看门狗正面接管）。
                const int wave_dx = ((f % 5) - 2) * 14;
                const int shore_x = 560 + wave_dx;
                const std::uint8_t foam_b = static_cast<std::uint8_t>((f % 2 == 0) ? 235 : 155);
                const std::uint8_t foam_g = static_cast<std::uint8_t>((f % 2 == 0) ? 235 : 185);
                const std::uint8_t foam_r = static_cast<std::uint8_t>((f % 2 == 0) ? 232 : 205);
                for (int y = 0; y < 720; ++y) {
                    std::uint8_t* row = img.row(y);
                    for (int x = 0; x < 1280; ++x) {
                        if (x < shore_x) {
                            row[x * 3 + 0] = 195;
                            row[x * 3 + 1] = 122;
                            row[x * 3 + 2] = 20;
                        } else if (x < shore_x + 48) {
                            row[x * 3 + 0] = foam_b;
                            row[x * 3 + 1] = foam_g;
                            row[x * 3 + 2] = foam_r;
                        } else {
                            // 仅随水平摆镜左右移动的竖条沙纹（sdy 恒为 0，sdx != 0，MAD > 3.0）。
                            const int stripe = ((x + wave_dx) / 28) % 2;
                            row[x * 3 + 0] = static_cast<std::uint8_t>(stripe ? 124 : 154);
                            row[x * 3 + 1] = static_cast<std::uint8_t>(stripe ? 168 : 196);
                            row[x * 3 + 2] = static_cast<std::uint8_t>(stripe ? 196 : 220);
                        }
                    }
                }
                return Result<Image>::success(std::move(img));
            }
            YawStallSim& sim_;
        } frames(sim);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        std::vector<std::string> logs;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            logs.emplace_back(l);
            if (sim.escape_t < 0.0 &&
                (l.find("强制触发绕障/掉头脱困") != std::string::npos ||
                 l.find("触发绕障/掉头") != std::string::npos ||
                 l.find("执行 S-curve 掉头") != std::string::npos ||
                 l.find("阶梯内陆绕障") != std::string::npos)) {
                sim.escape_t = clock.now_s();
            }
        };
        ctx.is_stopping = [&]() {
            return sim.frames >= 220 || (sim.escape_t > 0.0 && (clock.now_s() - sim.escape_t) >= 0.5) ||
                   (sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 12.0);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.walk_start_t > 0.0);
        EXPECT_TRUE(sim.first_reseat_t > sim.walk_start_t);
        EXPECT_TRUE((sim.first_reseat_t - sim.walk_start_t) <= 6.0);
        EXPECT_TRUE(sim.escape_t > sim.walk_start_t);
        // 严格守住 <8.0s 红线（含 1.0s 开场/稳定期裕度内快速脱困，绝不站桩 35s）！
        EXPECT_TRUE((sim.escape_t - sim.walk_start_t) < 8.0);
    }

    // 子测 B：bypass_pier_obstacle 面对静止木码头 + 翻涌浪花（原地未动），必须在 <6.5s 内检出停滞并退出绕桥（绝不空耗 14s）。
    {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;

        struct PierWaveStallState {
            double bypass_enter_t = -1.0;
            double bypass_abort_t = -1.0;
            bool saw_bypass_reseat = false;
            int frames = 0;
        } st;

        struct PierWaveFrames final : public IFrameSource {
            explicit PierWaveFrames(PierWaveStallState& s) : st_(s) {}
            Result<Image> capture() override {
                const int f = st_.frames++;
                Image img(1280, 720, PixelFormat::BGR24, 0);
                // 静止海面在右侧 + 剧烈闪烁的白浪带（x∈[670..810]）+ 静止正前阻挡木码头 + 静止高纹理陆地（供 4-DOF 锚点锁定）。
                const std::uint8_t surf = static_cast<std::uint8_t>((f % 2 == 0) ? 242 : 120);
                for (int y = 0; y < 720; ++y) {
                    std::uint8_t* row = img.row(y);
                    for (int x = 0; x < 1280; ++x) {
                        if (x >= 810) {
                            row[x * 3 + 0] = static_cast<std::uint8_t>((f % 2 == 0) ? 205 : 168);
                            row[x * 3 + 1] = static_cast<std::uint8_t>((f % 2 == 0) ? 132 : 96);
                            row[x * 3 + 2] = 18;
                        } else if (x >= 670) {
                            row[x * 3 + 0] = surf;
                            row[x * 3 + 1] = surf;
                            row[x * 3 + 2] = static_cast<std::uint8_t>(std::max(0, static_cast<int>(surf) - 6));
                        } else {
                            // 静止中性干沙滩网格（0 位移，低饱和度避免落入木板色域）
                            const int tile = ((x / 40) ^ (y / 40)) & 1;
                            row[x * 3 + 0] = static_cast<std::uint8_t>(tile ? 162 : 186);
                            row[x * 3 + 1] = static_cast<std::uint8_t>(tile ? 184 : 206);
                            row[x * 3 + 2] = static_cast<std::uint8_t>(tile ? 196 : 218);
                        }
                    }
                }
                // 贴海并探入海面（x=500..960 覆盖 x>=810 深海）横跨中前方的木码头（触发 bypass_pier_obstacle）
                img.fill_rect_bgr({500, 140, 460, 220}, 55, 105, 165);
                return Result<Image>::success(std::move(img));
            }
            PierWaveStallState& st_;
        } frames(st);

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (st.bypass_enter_t < 0.0 &&
                (l.find("启动斜前绕码头状态机") != std::string::npos ||
                 l.find("切换内陆绕码头避让") != std::string::npos)) {
                st.bypass_enter_t = clock.now_s();
            }
            if (l.find("木码头绕行停滞") != std::string::npos) {
                st.saw_bypass_reseat = true;
            }
            if (st.bypass_enter_t > 0.0 && st.bypass_abort_t < 0.0 &&
                (l.find("木码头绕行深入内陆或受阻中止") != std::string::npos ||
                 l.find("木码头绕行受阻，已退回海侧") != std::string::npos)) {
                st.bypass_abort_t = clock.now_s();
            }
        };
        ctx.is_stopping = [&]() {
            return st.frames >= 220 || (st.bypass_abort_t > 0.0) ||
                   (st.bypass_enter_t > 0.0 && (clock.now_s() - st.bypass_enter_t) >= 12.0);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(st.bypass_enter_t > 0.0);
        EXPECT_TRUE(st.saw_bypass_reseat);
        EXPECT_TRUE(st.bypass_abort_t > st.bypass_enter_t);
        // 绕桥静止停滞必须在 <6.5s 内中止回退（彻底消灭旧版 14.0s 硬等超时）！
        EXPECT_TRUE((st.bypass_abort_t - st.bypass_enter_t) < 6.5);
    }

    // 子测 C：SmoothTurnServo 在码头狭湾（ahead_water_ratio 持续偏高）下防 248° 过转与 180° 优先回滚。
    {
        SmoothTurnConfig tcfg{};
        tcfg.ramp_end_dx = 260;
        tcfg.ramp_min_dx = 115;
        tcfg.ramp_max_dx = 155;
        tcfg.cruise_end_dx = 1220;
        tcfg.cruise_dx = 205;
        tcfg.late_search_dx = 135;
        tcfg.converge_start_dx = 1150;
        tcfg.min_turn_dx = 1200;
        tcfg.max_total_dx = 1980;
        tcfg.fine_min_dx = 55;
        tcfg.fine_max_dx = 140;
        tcfg.fine_kp = 0.48;
        tcfg.max_duration_s = 7.5;
        tcfg.max_ahead_water = 0.24;

        SmoothTurnServo servo(OceanSide::Left, tcfg, /*close_to_rock=*/false);
        double now_s = 100.0;
        int peak_abs_yaw = 0;
        bool locked_via_rollback = false;
        int final_abs_yaw = 0;
        for (int iter = 0; iter < 30; ++iter) {
            const int cur_abs = std::abs(servo.net_yaw_dx());
            peak_abs_yaw = std::max(peak_abs_yaw, cur_abs);
            // 模拟掉头 #12 场景：1600px (~179°) 处已对岸（err=-75, aw=0.32 略超 0.24），
            // 1900px (~213°) 处虽 err=-55 略小但已严重过转；验证回滚优先选中 ~179° 而非 ~213°。
            const OceanSide obs_side = (cur_abs >= 1200) ? OceanSide::Right : OceanSide::Left;
            const double oc_ratio = (cur_abs >= 1200) ? 0.20 : 0.14;
            const bool has_ahead = (cur_abs >= 1350);
            std::optional<double> err;
            double aw = 0.46;
            if (cur_abs >= 1500 && cur_abs <= 1720) {
                err = -75.0;
                aw = 0.32;
            } else if (cur_abs >= 1840) {
                err = -55.0;
                aw = 0.31;
            } else if (has_ahead) {
                err = -160.0;
                aw = 0.44;
            }
            const SmoothTurnStep st = servo.step(now_s, obs_side, oc_ratio, has_ahead, err, aw);
            now_s += 0.12;
            if (st.action == SmoothTurnAction::Locked) {
                locked_via_rollback = true;
                final_abs_yaw = std::abs(servo.net_yaw_dx());
                break;
            }
            if (st.action == SmoothTurnAction::Fallback) {
                break;
            }
        }
        EXPECT_TRUE(locked_via_rollback);
        // 严禁转出 2217px (248°) 过转：峰值受 max_total_dx=1980 约束，且回滚锁定在 ~179° (<=1780px)！
        EXPECT_TRUE(peak_abs_yaw <= 2020);
        EXPECT_TRUE(final_abs_yaw >= 1450 && final_abs_yaw <= 1780);
    }
}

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
PETIT_TEST(v10_r5_r3_idle_circle_and_wall_pinned_landmark_stall_under_8s) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::is_regular_file(preset_720));

    auto draw_joystick_hud = [](Image& img, Point center, double scale, bool idle_disc) {
        const double s = std::max(0.25, scale);
        const Point disc_c =
            idle_disc ? center : Point{center.x, center.y - static_cast<int>(std::lround(120.0 * s))};
        const int r_lim = static_cast<int>(std::ceil(32.0 * s));
        for (int y = std::max(0, disc_c.y - r_lim); y < std::min(img.height(), disc_c.y + r_lim + 1); ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = std::max(0, disc_c.x - r_lim); x < std::min(img.width(), disc_c.x + r_lim + 1); ++x) {
                const double d = std::hypot(static_cast<double>(x - disc_c.x), static_cast<double>(y - disc_c.y)) / s;
                if (d <= 29.0) {
                    row[x * 3 + 0] = 208;
                    row[x * 3 + 1] = 208;
                    row[x * 3 + 2] = 208;
                }
            }
        }
    };

    // 子测 A：R3 实拍同款（原地摆镜 + 剧烈拍岸浪花使 land_mad>10 + vis_spr=0 + 左下摇杆空圈，重按后仍断触）。
    {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct R3IdleSim {
            int frames = 0;
            int move_downs = 0;
            double walk_start_t = -1.0;
            double first_reseat_t = -1.0;
            double escape_t = -1.0;
        } sim;

        struct R3IdleBackend final : public ITouchBackend {
            R3IdleBackend(R3IdleSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int ct, int, int, int) override {
                if (ct == VirtualJoystick::kMoveContact) {
                    ++sim_.move_downs;
                    if (sim_.move_downs == 1) sim_.walk_start_t = clk_.now_s();
                    else if (sim_.first_reseat_t < 0.0) sim_.first_reseat_t = clk_.now_s();
                }
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            R3IdleSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct R3IdleFrames final : public IFrameSource {
            R3IdleFrames(const CoordMapper& m, R3IdleSim& s,
                         std::function<void(Image&, Point, double, bool)> draw_joy)
                : mapper_(m), sim_(s), draw_joy_(std::move(draw_joy)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                Image img(1280, 720, PixelFormat::BGR24, 0);
                // 剧烈拍岸浪花 + 水平摆镜暗滩（无 ORB 匹配且 land_mad 虚高）+ 中心灰白空圈 + 暗态疾跑按钮。
                const int wave_dx = ((f % 5) - 2) * 14;
                const int shore_x = 720 + wave_dx;
                const std::uint8_t foam = static_cast<std::uint8_t>((f % 2 == 0) ? 236 : 150);
                const int sway_shade = ((f % 3) - 1) * 12;
                for (int y = 0; y < 720; ++y) {
                    std::uint8_t* row = img.row(y);
                    for (int x = 0; x < 1280; ++x) {
                        if (x >= shore_x) {
                            row[x * 3 + 0] = 195;
                            row[x * 3 + 1] = 122;
                            row[x * 3 + 2] = 20;
                        } else if (x >= shore_x - 48) {
                            row[x * 3 + 0] = foam;
                            row[x * 3 + 1] = foam;
                            row[x * 3 + 2] = static_cast<std::uint8_t>(foam - 4);
                        } else {
                            // 深暖暗滩与空圈灰白圆盘形成清晰径向对比，精确复现 R3 t0919s..t0954s。
                            row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(92 + sway_shade, 0, 255));
                            row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(118 + sway_shade, 0, 255));
                            row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(138 + sway_shade, 0, 255));
                        }
                    }
                }
                draw_joy_(img, mapper_.point("joystick_center"), mapper_.scale(), /*idle_disc=*/true);
                draw_sprint_button_overlay(img, mapper_.point("sprint_button"), mapper_.scale(), false);
                return Result<Image>::success(std::move(img));
            }
            const CoordMapper& mapper_;
            R3IdleSim& sim_;
            std::function<void(Image&, Point, double, bool)> draw_joy_;
        } frames(mapper, sim, draw_joystick_hud);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        bool saw_idle_reseat_log = false;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (l.find("左摇杆视觉呈空圈未推起") != std::string::npos ||
                l.find("未检出有效前向推进") != std::string::npos) {
                saw_idle_reseat_log = true;
            }
            if (sim.escape_t < 0.0 &&
                (l.find("强制触发绕障/掉头脱困") != std::string::npos ||
                 l.find("阶梯内陆绕障") != std::string::npos ||
                 l.find("阶梯绕障受阻") != std::string::npos ||
                 l.find("执行 S-curve 掉头") != std::string::npos)) {
                sim.escape_t = clock.now_s();
            }
        };
        ctx.is_stopping = [&]() {
            return sim.frames >= 220 || (sim.escape_t > 0.0 && (clock.now_s() - sim.escape_t) >= 0.4) ||
                   (sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 12.0);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(saw_idle_reseat_log);
        EXPECT_TRUE(sim.walk_start_t > 0.0);
        EXPECT_TRUE(sim.first_reseat_t > sim.walk_start_t && (sim.first_reseat_t - sim.walk_start_t) < 4.0);
        EXPECT_TRUE(sim.escape_t > sim.walk_start_t && (sim.escape_t - sim.walk_start_t) < 8.0);
    }

    // 子测 B：真顶墙/顶岩壁满推不动（vis_spr=0 + 摇杆非空圈 + 强烈浪花拍岸 + 真实静态陆地地标不移动）-> <8s 必抓出重按与脱困。
    {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct WallPinSim {
            int frames = 0;
            int move_downs = 0;
            double walk_start_t = -1.0;
            double first_reseat_t = -1.0;
            double escape_t = -1.0;
        } sim;

        struct WallPinBackend final : public ITouchBackend {
            WallPinBackend(WallPinSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int ct, int, int, int) override {
                if (ct == VirtualJoystick::kMoveContact) {
                    ++sim_.move_downs;
                    if (sim_.move_downs == 1) sim_.walk_start_t = clk_.now_s();
                    else if (sim_.first_reseat_t < 0.0) sim_.first_reseat_t = clk_.now_s();
                }
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            WallPinSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct WallPinFrames final : public IFrameSource {
            WallPinFrames(const CoordMapper& m, WallPinSim& s,
                          std::function<void(Image&, Point, double, bool)> draw_joy)
                : mapper_(m), sim_(s), draw_joy_(std::move(draw_joy)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                Image img(1280, 720, PixelFormat::BGR24, 0);
                // 静止高纹理陆地棋盘格（真实静态岩壁/礁石地标，dy=0, dx=0）+ 强烈闪烁海浪 + 非空圈推杆 HUD + vis_spr=0。
                const std::uint8_t surf = static_cast<std::uint8_t>((f % 2 == 0) ? 242 : 120);
                const int light_jit = (f % 2 == 0) ? 4 : -4; // 制造轻微光影抖动使 land_mad≈4，检验 ORB 静态地标铁拳拦截
                for (int y = 0; y < 720; ++y) {
                    std::uint8_t* row = img.row(y);
                    for (int x = 0; x < 1280; ++x) {
                        if (x < 520) {
                            row[x * 3 + 0] = static_cast<std::uint8_t>((f % 2 == 0) ? 202 : 172);
                            row[x * 3 + 1] = static_cast<std::uint8_t>((f % 2 == 0) ? 130 : 98);
                            row[x * 3 + 2] = 20;
                        } else if (x < 610) {
                            row[x * 3 + 0] = surf;
                            row[x * 3 + 1] = surf;
                            row[x * 3 + 2] = static_cast<std::uint8_t>(std::max(0, static_cast<int>(surf) - 6));
                        } else {
                            // 基础干沙滩底色（叠加微弱光影抖动使 land_mad≈4，检验 ORB 静态地标铁拳拦截）
                            row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(164 + light_jit, 0, 255));
                            row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(184 + light_jit, 0, 255));
                            row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(198 + light_jit, 0, 255));
                        }
                    }
                }
                // 在非周期位置绘制各具独特尺寸/明暗的静态岩块与贝壳地标（避免周期棋盘格触发 Lowe 比率测试全部互删）。
                struct RockLandmark {
                    int x;
                    int y;
                    int w;
                    int h;
                    std::uint8_t b;
                    std::uint8_t g;
                    std::uint8_t r;
                };
                static constexpr RockLandmark kRocks[] = {
                    {680, 170, 34, 24, 92, 102, 114},  {760, 205, 48, 30, 74, 86, 98},
                    {855, 165, 28, 38, 108, 118, 128}, {940, 215, 52, 26, 66, 78, 92},
                    {715, 275, 42, 34, 82, 94, 106},   {810, 290, 26, 22, 120, 128, 138},
                    {895, 268, 46, 36, 70, 82, 94},    {990, 280, 32, 42, 98, 108, 118},
                    {675, 360, 50, 28, 78, 88, 100},   {775, 375, 36, 32, 114, 124, 132},
                    {865, 355, 28, 44, 62, 74, 86},    {965, 368, 44, 26, 88, 98, 110},
                    {720, 448, 38, 30, 96, 106, 116},  {830, 460, 54, 24, 72, 84, 96},
                    {925, 442, 30, 36, 106, 116, 124}, {745, 520, 44, 28, 68, 80, 92},
                    {860, 535, 36, 26, 112, 120, 130}, {955, 515, 48, 32, 80, 90, 102},
                };
                for (const auto& rk : kRocks) {
                    img.fill_rect_bgr({rk.x, rk.y, rk.w, rk.h}, rk.b, rk.g, rk.r);
                    img.fill_rect_bgr({rk.x + 6, rk.y + 5, rk.w / 3, rk.h / 3},
                                      static_cast<std::uint8_t>(std::min(255, rk.b + 45)),
                                      static_cast<std::uint8_t>(std::min(255, rk.g + 45)),
                                      static_cast<std::uint8_t>(std::min(255, rk.r + 45)));
                }
                draw_joy_(img, mapper_.point("joystick_center"), mapper_.scale(), /*idle_disc=*/false);
                draw_sprint_button_overlay(img, mapper_.point("sprint_button"), mapper_.scale(), false);
                return Result<Image>::success(std::move(img));
            }
            const CoordMapper& mapper_;
            WallPinSim& sim_;
            std::function<void(Image&, Point, double, bool)> draw_joy_;
        } frames(mapper, sim, draw_joystick_hud);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (sim.escape_t < 0.0 &&
                (l.find("视觉地标持续未前进") != std::string::npos ||
                 l.find("强制触发绕障/掉头脱困") != std::string::npos ||
                 l.find("阶梯内陆绕障") != std::string::npos ||
                 l.find("阶梯绕障受阻") != std::string::npos ||
                 l.find("执行 S-curve 掉头") != std::string::npos)) {
                sim.escape_t = clock.now_s();
            }
        };
        ctx.is_stopping = [&]() {
            return sim.frames >= 220 || (sim.escape_t > 0.0 && (clock.now_s() - sim.escape_t) >= 0.4) ||
                   (sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 12.0);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.walk_start_t > 0.0);
        EXPECT_TRUE(sim.first_reseat_t > sim.walk_start_t && (sim.first_reseat_t - sim.walk_start_t) < 5.0);
        EXPECT_TRUE(sim.escape_t > sim.first_reseat_t && (sim.escape_t - sim.walk_start_t) < 8.0);
    }

    // 子测 C：3.2s 重按独立观察窗验证——重按恢复推进则 0 强制掉头；若重按后仍卡滞则须经过完整独立观察窗 (>=1.8s) 后再 <8s 脱困。
    for (const bool recover_after_reseat : {true, false}) {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct WindowSim {
            int frames = 0;
            int scroll_idx = 0;
            bool reseat_triggered = false;
            double walk_start_t = -1.0;
            double reseat_t = -1.0;
            double escape_t = -1.0;
        } sim;

        struct WindowBackend final : public ITouchBackend {
            WindowBackend(WindowSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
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
            WindowSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct WindowFrames final : public IFrameSource {
            WindowFrames(const CoordMapper& m, const RecordingClock& c, WindowSim& s, bool recover)
                : mapper_(m), clk_(c), sim_(s), recover_(recover) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                if (recover_ && sim_.reseat_triggered && (clk_.now_s() - sim_.reseat_t) >= 0.6) {
                    // 重按后 0.6s 恢复真实纵向推进，验证独立观察窗能观察到恢复而不误撞 5.2s 强制掉头！
                    return Result<Image>::success(make_scrolling_patrol_frame(++sim_.scroll_idx, mapper_, true, false));
                }
                Image img(1280, 720, PixelFormat::BGR24, 0);
                // 纯水平摆动竖条中性干沙（不含木板色域，避免进入绕码头分支），精准触发 3.2s 无推进看门狗重按。
                const int wave_dx = ((f % 5) - 2) * 14;
                const int shore_x = 560 + wave_dx;
                for (int y = 0; y < 720; ++y) {
                    std::uint8_t* row = img.row(y);
                    for (int x = 0; x < 1280; ++x) {
                        if (x < shore_x) {
                            row[x * 3 + 0] = 195;
                            row[x * 3 + 1] = 122;
                            row[x * 3 + 2] = 20;
                        } else {
                            const int stripe = ((x + wave_dx) / 28) % 2;
                            row[x * 3 + 0] = static_cast<std::uint8_t>(stripe ? 162 : 192);
                            row[x * 3 + 1] = static_cast<std::uint8_t>(stripe ? 182 : 210);
                            row[x * 3 + 2] = static_cast<std::uint8_t>(stripe ? 194 : 220);
                        }
                    }
                }
                return Result<Image>::success(std::move(img));
            }
            const CoordMapper& mapper_;
            const RecordingClock& clk_;
            WindowSim& sim_;
            bool recover_;
        } frames(mapper, clock, sim, recover_after_reseat);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (!sim.reseat_triggered && l.find("未检出有效前向推进") != std::string::npos) {
                sim.reseat_triggered = true;
                sim.reseat_t = clock.now_s();
            }
            if (sim.escape_t < 0.0 && l.find("强制触发绕障/掉头脱困") != std::string::npos) {
                sim.escape_t = clock.now_s();
            }
        };
        ctx.is_stopping = [&]() {
            if (sim.frames >= 260) return true;
            if (recover_after_reseat && sim.reseat_triggered && (clock.now_s() - sim.reseat_t) >= 4.0) return true;
            if (!recover_after_reseat && sim.escape_t > 0.0 && (clock.now_s() - sim.escape_t) >= 0.4) return true;
            return sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 12.0;
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.reseat_triggered);
        if (recover_after_reseat) {
            EXPECT_TRUE(sim.escape_t < 0.0);
            EXPECT_EQ(res.turnarounds, 0);
        } else {
            EXPECT_TRUE(sim.escape_t > sim.reseat_t);
            // 独立重按观察窗必须真正给足 >=1.8s 观察时间，绝不在下一拍立刻撞上强制掉头，同时总耗时 <8.0s！
            EXPECT_TRUE((sim.escape_t - sim.reseat_t) >= 1.8);
            EXPECT_TRUE((sim.escape_t - sim.walk_start_t) < 8.0);
        }
    }

    // 子测 D（R3 端点 B t0556s/t0567s 顶礁反例回归）：
    // vis_spr=1（右下角黄色疾跑双环常亮）+ !joy_vis_idle（左摇杆满推）+ 静态岩壁/礁石背景 + 拍岸浪花：
    // 严禁被黄圈致盲停滞检测，place_stag / land_stationary / trigger_stall 必须在 <8.0s 内正常触发绕障/掉头脱困！
    for (const bool with_surf_jitter : {true, false}) {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct SprintBoulderSim {
            int frames = 0;
            double walk_start_t = -1.0;
            double escape_t = -1.0;
            bool saw_place_or_stall_log = false;
        } sim;

        struct SprintBoulderBackend final : public ITouchBackend {
            SprintBoulderBackend(SprintBoulderSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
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
            SprintBoulderSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct SprintBoulderFrames final : public IFrameSource {
            SprintBoulderFrames(const CoordMapper& m, SprintBoulderSim& s, bool jitter,
                                std::function<void(Image&, Point, double, bool)> draw_joy)
                : mapper_(m), sim_(s), jitter_(jitter), draw_joy_(std::move(draw_joy)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                Image img(1280, 720, PixelFormat::BGR24, 0);
                // 精确复现端点 B 顶礁画面：左侧海面+拍岸白浪、右侧静态高纹理岩壁礁石、左下推起外圈摇杆、右下常亮黄圈疾跑！
                const std::uint8_t surf = static_cast<std::uint8_t>((f % 2 == 0) ? 242 : 132);
                const int jit = jitter_ ? ((f % 2 == 0) ? 4 : -4) : 0;
                for (int y = 0; y < 720; ++y) {
                    std::uint8_t* row = img.row(y);
                    for (int x = 0; x < 1280; ++x) {
                        if (x < 500) {
                            row[x * 3 + 0] = static_cast<std::uint8_t>((f % 2 == 0) ? 200 : 174);
                            row[x * 3 + 1] = static_cast<std::uint8_t>((f % 2 == 0) ? 130 : 102);
                            row[x * 3 + 2] = 20;
                        } else if (x < 595) {
                            row[x * 3 + 0] = surf;
                            row[x * 3 + 1] = surf;
                            row[x * 3 + 2] = static_cast<std::uint8_t>(std::max(0, static_cast<int>(surf) - 6));
                        } else {
                            row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(132 + jit, 0, 255));
                            row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(150 + jit, 0, 255));
                            row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(166 + jit, 0, 255));
                        }
                    }
                }
                // 静态端点 B 大礁石轮廓地标（与 t0556s/t0567s 一致，ORB 稳定提取 15+ 静态角点且 dy=0, dx=0）。
                struct CliffBlock { int x, y, w, h; std::uint8_t b, g, r; };
                static constexpr CliffBlock kCliffs[] = {
                    {675, 165, 38, 28, 86, 102, 114},  {765, 200, 52, 34, 70, 84, 98},
                    {860, 160, 32, 40, 102, 116, 128}, {948, 210, 54, 28, 64, 78, 92},
                    {710, 272, 44, 36, 78, 92, 106},   {805, 288, 28, 24, 116, 128, 138},
                    {890, 265, 48, 38, 68, 80, 94},    {985, 275, 34, 44, 94, 106, 118},
                    {670, 355, 52, 30, 74, 86, 100},   {770, 372, 38, 34, 108, 120, 132},
                    {862, 352, 30, 44, 60, 72, 86},    {960, 365, 46, 28, 84, 96, 110},
                    {715, 445, 40, 32, 92, 104, 116},  {825, 456, 56, 26, 70, 82, 96},
                };
                for (const auto& ck : kCliffs) {
                    img.fill_rect_bgr({ck.x, ck.y, ck.w, ck.h}, ck.b, ck.g, ck.r);
                    img.fill_rect_bgr({ck.x + 6, ck.y + 5, ck.w / 3, ck.h / 3},
                                      static_cast<std::uint8_t>(std::min(255, ck.b + 42)),
                                      static_cast<std::uint8_t>(std::min(255, ck.g + 42)),
                                      static_cast<std::uint8_t>(std::min(255, ck.r + 42)));
                }
                draw_joy_(img, mapper_.point("joystick_center"), mapper_.scale(), /*idle_disc=*/false);
                draw_sprint_button_overlay(img, mapper_.point("sprint_button"), mapper_.scale(), true);
                return Result<Image>::success(std::move(img));
            }
            const CoordMapper& mapper_;
            SprintBoulderSim& sim_;
            bool jitter_;
            std::function<void(Image&, Point, double, bool)> draw_joy_;
        } frames(mapper, sim, with_surf_jitter, draw_joystick_hud);

        // 实证该合成帧确为 vis_spr=1（黄圈常亮）且非空圈推起态！
        {
            auto pcap = frames.capture();
            EXPECT_TRUE(pcap.ok() && !pcap.value.empty());
            EXPECT_TRUE(detect_is_sprinting(pcap.value.view(), mapper));
            EXPECT_FALSE(VirtualJoystick::is_hud_joystick_idle(pcap.value.view(), mapper));
            sim.frames = 0;
        }

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (sim.escape_t < 0.0 &&
                (l.find("视觉地标持续未前进") != std::string::npos ||
                 l.find("强制触发绕障/掉头脱困") != std::string::npos ||
                 l.find("阶梯内陆绕障") != std::string::npos ||
                 l.find("阶梯绕障受阻") != std::string::npos ||
                 l.find("执行 S-curve 掉头") != std::string::npos)) {
                sim.escape_t = clock.now_s();
                sim.saw_place_or_stall_log = true;
            }
        };
        ctx.is_stopping = [&]() {
            return sim.frames >= 220 || (sim.escape_t > 0.0 && (clock.now_s() - sim.escape_t) >= 0.4) ||
                   (sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 12.0);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.walk_start_t > 0.0);
        EXPECT_TRUE(sim.saw_place_or_stall_log);
        // 黄圈常亮顶礁绝不能被免死金牌屏蔽，必须在 <8.0s 内完成绕障/掉头脱困！
        EXPECT_TRUE(sim.escape_t > sim.walk_start_t && (sim.escape_t - sim.walk_start_t) < 8.0);
    }
}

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
PETIT_TEST(v10_r6_endpoint_a_boulder_slide_and_beach_guard_loop_escape_under_8s) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::is_regular_file(preset_720));

    auto draw_pushed_joystick_hud = [](Image& img, Point center, double scale) {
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

    // 子测 A：黄昏暖红海面 + 正前方超大面积暗紫灰立体巨石端壁（dark_share > 0.94 使原始 b3d.detected=false）
    // + 沿岩壁斜滑动态（高 mot/shift）+ vis_spr=1 亮黄圈常亮，L/R 双侧均必须在 <8.0s 内优雅掉头脱困！
    for (const OceanSide test_side : {OceanSide::Right, OceanSide::Left}) {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct DuskBoulderSim {
            int frames = 0;
            bool probe_boulder_only = false;
            double walk_start_t = -1.0;
            double escape_t = -1.0;
            bool saw_boulder_uturn = false;
        } sim;

        struct DuskBoulderBackend final : public ITouchBackend {
            DuskBoulderBackend(DuskBoulderSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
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
            DuskBoulderSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct DuskBoulderFrames final : public IFrameSource {
            DuskBoulderFrames(const CoordMapper& m, OceanSide side, DuskBoulderSim& s,
                              std::function<void(Image&, Point, double)> draw_joy)
                : mapper_(m), side_(side), sim_(s), draw_joy_(std::move(draw_joy)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                Image img(1280, 720, PixelFormat::BGR24, 0);
                // 沿斜岩壁左右横滑摆动（制造高 mot 与高 shift，严测斜滑不能压制巨石端壁计时）。
                const int slide_dx = ((f % 4) - 1) * 26;
                const int slide_dy = ((f % 3) - 1) * 14;
                for (int y = 0; y < 720; ++y) {
                    std::uint8_t* row = img.row(y);
                    for (int x = 0; x < 1280; ++x) {
                        const bool is_ocean = (side_ == OceanSide::Right) ? (x >= 800) : (x < 480);
                        if (is_ocean) {
                            // 暗光黄昏海面（低明度 V=92，避免触发强日落灰世界把灰紫大礁石反白成海面）
                            row[x * 3 + 0] = 92;
                            row[x * 3 + 1] = 62;
                            row[x * 3 + 2] = 22;
                        } else {
                            // 中性低饱和干沙滩底色（避免纯 C++ 路径误判为木码头，聚焦压测黄昏大礁石端壁斜滑破锁）
                            row[x * 3 + 0] = 138;
                            row[x * 3 + 1] = 156;
                            row[x * 3 + 2] = 174;
                        }
                    }
                }
                // 前 2 帧先正常巡海起步建立移动态，第 3 帧起压入正前方超大面积黄昏暗紫灰立体巨石端壁
                // （全部像素 V <= 120 使 dark_share ≈ 1.00 > 0.94，含明暗岩面使 v_span >= 40 >= 24，area >= 120k，center >= 65%）。
                if (f >= 2 || sim_.probe_boulder_only) {
                    const int base_x0 = (side_ == OceanSide::Right) ? 260 : 410;
                    const int base_x1 = (side_ == OceanSide::Right) ? 870 : 1020;
                    const int rx0 = std::clamp(base_x0 + slide_dx, 240, 440);
                    const int rx1 = std::clamp(base_x1 + slide_dx, 840, 1040);
                    for (int y = 64; y < 382; ++y) {
                        std::uint8_t* row = img.row(y);
                        for (int x = rx0; x < rx1; ++x) {
                            const int ridge = ((x + y + slide_dx + slide_dy) / 36) % 3;
                            const std::uint8_t b = static_cast<std::uint8_t>(ridge == 0 ? 58 : (ridge == 1 ? 86 : 114));
                            const std::uint8_t g = static_cast<std::uint8_t>(ridge == 0 ? 52 : (ridge == 1 ? 76 : 102));
                            const std::uint8_t r = static_cast<std::uint8_t>(ridge == 0 ? 60 : (ridge == 1 ? 84 : 112));
                            row[x * 3 + 0] = b;
                            row[x * 3 + 1] = g;
                            row[x * 3 + 2] = r;
                        }
                    }
                }
                draw_joy_(img, mapper_.point("joystick_center"), mapper_.scale());
                draw_sprint_button_overlay(img, mapper_.point("sprint_button"), mapper_.scale(), true);
                return Result<Image>::success(std::move(img));
            }
            const CoordMapper& mapper_;
            OceanSide side_;
            DuskBoulderSim& sim_;
            std::function<void(Image&, Point, double)> draw_joy_;
        } frames(mapper, test_side, sim, draw_pushed_joystick_hud);

        // 先前置核验：该合成黄昏顶礁帧确实复现了 R5 实拍现象（dark_share > 0.94 致原始 b3d.detected=false，
        // area >= 85k, center >= 45%, v_span >= 24, vis_spr=1 且非空圈）！
        {
            sim.probe_boulder_only = true;
            auto pcap = frames.capture();
            sim.probe_boulder_only = false;
            EXPECT_TRUE(pcap.ok() && !pcap.value.empty());
            const CoastalSceneSegment psc = segment_coastal_scene(pcap.value.view(), nullptr, &mapper, false);
            EXPECT_TRUE(psc.ocean.ocean_ratio >= 0.15);
            const Close3DBoulderHit pb =
                detect_close_3d_boulder_block(pcap.value.view(), psc.ocean.mask_small.view(), psc.pier_mask_small.view());
            EXPECT_FALSE(pb.detected);
            EXPECT_TRUE(pb.dark_share > 0.94);
            EXPECT_TRUE(pb.area_px_720 >= 85000);
            EXPECT_TRUE(pb.center_rock >= 0.45);
            EXPECT_TRUE(pb.v_span >= 24.0);
            EXPECT_TRUE(detect_is_sprinting(pcap.value.view(), mapper));
            EXPECT_FALSE(VirtualJoystick::is_hud_joystick_idle(pcap.value.view(), mapper));
            sim.frames = 0;
        }

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (sim.escape_t < 0.0 &&
                (l.find("近距离大面积立体巨石/岩崖") != std::string::npos ||
                 l.find("自动退步转视角优雅掉头") != std::string::npos)) {
                sim.escape_t = clock.now_s();
                sim.saw_boulder_uturn = true;
            }
        };
        ctx.is_stopping = [&]() {
            return sim.frames >= 220 || (sim.escape_t > 0.0 && (clock.now_s() - sim.escape_t) >= 0.4) ||
                   (sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 12.0);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.walk_start_t > 0.0);
        EXPECT_TRUE(sim.saw_boulder_uturn);
        EXPECT_TRUE(sim.escape_t > sim.walk_start_t && (sim.escape_t - sim.walk_start_t) < 8.0);
    }

    // 子测 B：独立于巨石检测的 beach_guard 滑动窗口高频回切死锁破除：
    // 无前方巨石，仅模拟「被斜滑挤出沙滩守护范围 -> 向海回切成功返回水线 -> 紧接着原地再次被挤出」循环：
    // 1) 第 1 次必须正常向海回切（绝不误杀正常单次回切）；
    // 2) 短窗内原地复发时立刻触发高频循环死锁 S-curve 掉头，总耗时 <8.0s！
    {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct BgLoopSim {
            int frames = 0;
            bool in_pullback = false;
            int pullback_frames = 0;
            int single_pullback_logs = 0;
            bool saw_loop_escape = false;
            double walk_start_t = -1.0;
            double escape_t = -1.0;
        } sim;

        struct BgLoopBackend final : public ITouchBackend {
            BgLoopBackend(BgLoopSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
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
            BgLoopSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct BgLoopFrames final : public IFrameSource {
            BgLoopFrames(const CoordMapper& m, BgLoopSim& s,
                         std::function<void(Image&, Point, double)> draw_joy)
                : mapper_(m), sim_(s), draw_joy_(std::move(draw_joy)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                // 当 beach_guard 触发向海回切时，给 2 帧贴水线画面令 return_seaward_after_bypass 返回 true（成功退回水线），
                // 随后立刻回到原地偏远内陆画面（shore_x=840 保持 bearing<54° 不触发 force_pivot，同时 dist≈200px + 高草地触发 beach_guard）
                // 复现「向海退回两步 -> 紧接着又原地滑回内陆」循环死锁！
                const bool near_shore_now = sim_.in_pullback;
                if (sim_.in_pullback) {
                    if (++sim_.pullback_frames >= 2) {
                        sim_.in_pullback = false;
                        sim_.pullback_frames = 0;
                    }
                }
                Image img(1280, 720, PixelFormat::BGR24, 0);
                const int shore_x = near_shore_now ? 685 : 840;
                const int wave_dx = ((f % 3) - 1) * 6;
                for (int y = 0; y < 720; ++y) {
                    std::uint8_t* row = img.row(y);
                    for (int x = 0; x < 1280; ++x) {
                        if (x >= shore_x + wave_dx) {
                            row[x * 3 + 0] = 202;
                            row[x * 3 + 1] = 128;
                            row[x * 3 + 2] = 18; // 右侧清晰深海
                        } else if (x >= shore_x - 130) {
                            row[x * 3 + 0] = 138;
                            row[x * 3 + 1] = 176;
                            row[x * 3 + 2] = 206; // 暖干沙滩带（无巨石色域）
                        } else {
                            row[x * 3 + 0] = 42;
                            row[x * 3 + 1] = 148;
                            row[x * 3 + 2] = 56; // 左侧内陆绿草地（触发 inland_boundary_risk）
                        }
                    }
                }
                // 固定陆地地标方块（随帧水平微晃保持高帧差不走静态看门狗，纵向 0 进展供 beach_guard_history 检出原地复发）。
                const int lm_dx = ((f % 4) - 1) * 10;
                struct LandMark { int x, y, w, h; std::uint8_t b, g, r; };
                static constexpr LandMark kMarks[] = {
                    {190, 170, 40, 32, 118, 168, 212}, {310, 215, 48, 30, 96, 152, 198},
                    {430, 185, 36, 38, 128, 178, 218}, {240, 310, 44, 34, 104, 160, 204},
                    {375, 325, 38, 28, 132, 182, 222}, {485, 295, 42, 36, 98, 154, 196},
                    {210, 430, 46, 30, 124, 174, 214}, {350, 450, 40, 34, 108, 162, 202},
                };
                for (const auto& m : kMarks) {
                    img.fill_rect_bgr({m.x + lm_dx, m.y, m.w, m.h}, m.b, m.g, m.r);
                    img.fill_rect_bgr({m.x + lm_dx + 6, m.y + 5, m.w / 3, m.h / 3}, 168, 206, 236);
                }
                draw_joy_(img, mapper_.point("joystick_center"), mapper_.scale());
                draw_sprint_button_overlay(img, mapper_.point("sprint_button"), mapper_.scale(), true);
                return Result<Image>::success(std::move(img));
            }
            const CoordMapper& mapper_;
            BgLoopSim& sim_;
            std::function<void(Image&, Point, double)> draw_joy_;
        } frames(mapper, sim, draw_pushed_joystick_hud);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (l.find("已超出沙滩守护范围") != std::string::npos) {
                ++sim.single_pullback_logs;
                sim.in_pullback = true;
                sim.pullback_frames = 0;
            }
            if (sim.escape_t < 0.0 && l.find("沙滩守护短窗高频回切循环死锁") != std::string::npos) {
                sim.escape_t = clock.now_s();
                sim.saw_loop_escape = true;
            }
        };
        ctx.is_stopping = [&]() {
            return sim.frames >= 260 || (sim.escape_t > 0.0 && (clock.now_s() - sim.escape_t) >= 0.4) ||
                   (sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 12.0);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.walk_start_t > 0.0);
        // 第 1 次必须正常向海拉回（不误杀单次回切），紧接着第 2 次原地复发在 <8.0s 内果断破死锁掉头！
        EXPECT_EQ(sim.single_pullback_logs, 1);
        EXPECT_TRUE(sim.saw_loop_escape);
        EXPECT_TRUE(sim.escape_t > sim.walk_start_t && (sim.escape_t - sim.walk_start_t) < 8.0);
    }
}

// 22. R7 根因 1 纯合成离线回归：SmoothTurnServo 转满 1980px 未锁进 scan_360_in_place 且命中原侧时，
//     严禁再同向硬补 +1600px 合成 3580px (401°) 整圈过转回撞原侧；总净偏航须严格受控在半圈附近 (<=2020px≈226°)，L/R 双侧对称。
PETIT_TEST(v10_r7_uturn_fallback_no_401_overturn_net_yaw_cap) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::is_regular_file(preset_720));

    for (const OceanSide test_side : {OceanSide::Right, OceanSide::Left}) {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct OverturnSim {
            int frames = 0;
            bool in_uturn = false;
            bool saw_uturn_done = false;
            bool saw_raise_scan = false;
            bool cam_down = false;
            int cam_last_x = 0;
            int cam_last_y = 0;
            double cam_pitch_dy = 0.0;
            double uturn_net_dx = 0.0;
            double peak_abs_uturn_dx = 0.0;
            int reported_yaw_px = -1;
            int reported_yaw_deg = -1;
        } sim;

        struct OverturnBackend final : public ITouchBackend {
            explicit OverturnBackend(OverturnSim& s) : sim_(s) {}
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
                        sim_.peak_abs_uturn_dx = std::max(sim_.peak_abs_uturn_dx, std::abs(sim_.uturn_net_dx));
                        if (sim_.cam_pitch_dy <= -90.0) {
                            sim_.saw_raise_scan = true;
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
            OverturnSim& sim_;
        } backend(sim);

        auto make_coast_frame = [](OceanSide ocean_side) {
            Image img(1280, 720, PixelFormat::BGR24, 0);
            for (int y = 0; y < 720; ++y) {
                std::uint8_t* row = img.row(y);
                for (int x = 0; x < 1280; ++x) {
                    const bool is_ocean =
                        (ocean_side == OceanSide::Left) ? (x < 480)
                        : (ocean_side == OceanSide::Right) ? (x >= 800)
                                                           : false;
                    if (is_ocean) {
                        row[x * 3 + 0] = 202;
                        row[x * 3 + 1] = 126;
                        row[x * 3 + 2] = 20;
                    } else if (ocean_side == OceanSide::None) {
                        row[x * 3 + 0] = 48;
                        row[x * 3 + 1] = 148;
                        row[x * 3 + 2] = 56; // 纯内陆绿草地（无海面）
                    } else {
                        row[x * 3 + 0] = 142;
                        row[x * 3 + 1] = 178;
                        row[x * 3 + 2] = 208; // 暖干沙滩
                    }
                }
            }
            return img;
        };

        struct OverturnFrames final : public IFrameSource {
            OverturnFrames(OceanSide side, OverturnSim& s, std::function<Image(OceanSide)> mk)
                : side_(side), sim_(s), mk_(std::move(mk)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                if (!sim_.in_uturn) {
                    // 开局前 2 帧给出清晰海岸锁定 test_side，随后持续纯草地诱发无海面 180° 掉头。
                    return Result<Image>::success(mk_(f < 2 ? side_ : OceanSide::None));
                }
                if (!sim_.saw_raise_scan) {
                    // SmoothTurnServo 俯视旋转全程无海面，迫使其精准转满 max_total_dx=1980px 后进入 scan_360_in_place！
                    return Result<Image>::success(mk_(OceanSide::None));
                }
                // 进入 scan_360_in_place 抬头后立刻在原侧 (side_) 呈现海面，精确复现 R6 scanned_side == pre_turn_side；
                // 若镜头已按安全回调至 <=1720px，则切为对侧海面模拟真实翻侧完成。
                const OceanSide opp = (side_ == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
                const bool rolled_back_to_half = (sim_.peak_abs_uturn_dx >= 1850.0 && std::abs(sim_.uturn_net_dx) <= 1720.0);
                return Result<Image>::success(mk_(rolled_back_to_half ? opp : side_));
            }
            OceanSide side_;
            OverturnSim& sim_;
            std::function<Image(OceanSide)> mk_;
        } frames(test_side, sim, make_coast_frame);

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
                sim.peak_abs_uturn_dx = 0.0;
                sim.cam_pitch_dy = 0.0;
                sim.saw_raise_scan = false;
            }
            if (l.find("海岸掉头完成") != std::string::npos) {
                sim.in_uturn = false;
                sim.saw_uturn_done = true;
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
        };
        ctx.is_stopping = [&]() { return sim.frames >= 240 || sim.saw_uturn_done; };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(res.turnarounds >= 1);
        EXPECT_TRUE(sim.saw_uturn_done);
        EXPECT_TRUE(sim.saw_raise_scan);
        // 核验：SmoothTurnServo 确实到达了 1980px 峰值进入 fallback，但最终净偏航绝不叠加 +1600px 变成 3580px(401°)！
        EXPECT_TRUE(sim.peak_abs_uturn_dx >= 1850.0);
        EXPECT_TRUE(sim.peak_abs_uturn_dx <= 2100.0);
        EXPECT_TRUE(sim.reported_yaw_px >= 1400 && sim.reported_yaw_px <= 2020);
        EXPECT_TRUE(sim.reported_yaw_deg >= 155 && sim.reported_yaw_deg <= 226);
        EXPECT_TRUE(std::abs(sim.uturn_net_dx) >= 1350.0 && std::abs(sim.uturn_net_dx) <= 2050.0);
    }
}

// 23. R7 根因 2 纯合成离线回归：
//     A) 夜间蓝灰立体巨石 b3d.detected (area=32k..48k, center=27%..42%, 不满足 dusk_or_large_boulder)
//        + 浪花晃动高 mot/shift + 单帧 det=0 边界抖动 -> L/R 双侧均须 <8.0s 优雅掉头脱困；
//     B) 开阔干沙滩 + 侧边可绕行小礁石高速滚动 10s+ -> 0 误报巨石、0 掉头、0 看门狗误触发。
PETIT_TEST(v10_r7_night_boulder_flicker_escape_and_open_beach_zero_fp) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::is_regular_file(preset_720));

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

    // 子测 A：夜间蓝灰中大面积立体巨石 (area=32k..48k, center=27%..42%) + 浪花晃动 + 单帧 det=0 边界抖动，L/R 双侧 <8.0s 脱困。
    for (const OceanSide test_side : {OceanSide::Right, OceanSide::Left}) {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct NightBoulderSim {
            int frames = 0;
            int probe_mode = 0; // 0=normal, 1=hit frame probe, 2=flicker det=0 frame probe
            double walk_start_t = -1.0;
            double escape_t = -1.0;
            bool saw_boulder_uturn = false;
        } sim;

        struct NightBoulderBackend final : public ITouchBackend {
            NightBoulderBackend(NightBoulderSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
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
            NightBoulderSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct NightBoulderFrames final : public IFrameSource {
            NightBoulderFrames(const CoordMapper& m, OceanSide side, NightBoulderSim& s,
                               std::function<void(Image&, Point, double)> draw_joy)
                : mapper_(m), side_(side), sim_(s), draw_joy_(std::move(draw_joy)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                Image img(1280, 720, PixelFormat::BGR24, 0);
                // 强烈浪花拍岸 + 夜间暗湿沙滩大振幅纹理滚动，刻意拉高 mot 与 shift 并规避静态地标路径，纯粹考验 [BOULDER] 巨石检测与抖动宽限！
                const int wave_dx = ((f % 4) - 1) * 14;
                const int land_phase = (f * 37) % 120;
                const std::uint8_t foam = static_cast<std::uint8_t>((f % 2 == 0) ? 236 : 148);
                for (int y = 0; y < 720; ++y) {
                    std::uint8_t* row = img.row(y);
                    const int stripe = ((y + land_phase) / 20) & 1;
                    for (int x = 0; x < 1280; ++x) {
                        const bool in_ocean = (side_ == OceanSide::Right) ? (x >= 745 + wave_dx) : (x < 535 + wave_dx);
                        const bool in_foam =
                            (side_ == OceanSide::Right)
                                ? (x >= 715 + wave_dx && x < 745 + wave_dx)
                                : (x >= 535 + wave_dx && x < 565 + wave_dx);
                        if (in_ocean) {
                            row[x * 3 + 0] = static_cast<std::uint8_t>((f % 2 == 0) ? 168 : 138);
                            row[x * 3 + 1] = static_cast<std::uint8_t>((f % 2 == 0) ? 106 : 82);
                            row[x * 3 + 2] = 18; // 夜间深海
                        } else if (in_foam) {
                            row[x * 3 + 0] = foam;
                            row[x * 3 + 1] = foam;
                            row[x * 3 + 2] = static_cast<std::uint8_t>(foam - 6);
                        } else {
                            // 夜间暗湿沙滩带（V∈[54,62], R-B=26：非绿草不触发 beach_guard，非亮干沙 lw/rw=0，非岩石色域）
                            row[x * 3 + 0] = static_cast<std::uint8_t>(stripe ? 28 : 36);
                            row[x * 3 + 1] = static_cast<std::uint8_t>(stripe ? 42 : 50);
                            row[x * 3 + 2] = static_cast<std::uint8_t>(stripe ? 54 : 62);
                        }
                    }
                }
                const bool draw_hit = (sim_.probe_mode == 1) || (sim_.probe_mode == 0 && f >= 2 && (f % 3 != 2));
                const bool draw_flicker = (sim_.probe_mode == 2) || (sim_.probe_mode == 0 && f >= 2 && (f % 3 == 2));
                if (draw_hit || draw_flicker) {
                    // hit 帧：218x172 (area≈37.5k ∈ [32k,48k], center≈38% ∈ [27%,42%], bbox_w=218<320 不走 dusk_or_large_boulder)；
                    // flicker 帧：190x136 (area≈25.8k<32k, bbox_w=190<210, bbox_h=136<140 精确落入 det=0 边界抖动)！
                    const int rx0 = draw_hit ? ((side_ == OceanSide::Right) ? 450 : 612)
                                             : ((side_ == OceanSide::Right) ? 470 : 620);
                    const int rx1 = rx0 + (draw_hit ? 218 : 190);
                    const int ry0 = draw_hit ? 120 : 148;
                    const int ry1 = ry0 + (draw_hit ? 172 : 136);
                    for (int y = ry0; y < ry1; ++y) {
                        std::uint8_t* row = img.row(y);
                        for (int x = rx0; x < rx1; ++x) {
                            const int facet = ((x + y) / 26) % 4;
                            // 夜间冷蓝灰立体巨石（B>R, dark_share≈0.75, v_span≈75）
                            const std::uint8_t b = static_cast<std::uint8_t>(facet == 0 ? 74 : (facet == 1 ? 104 : (facet == 2 ? 128 : 160)));
                            const std::uint8_t g = static_cast<std::uint8_t>(facet == 0 ? 60 : (facet == 1 ? 86 : (facet == 2 ? 106 : 136)));
                            const std::uint8_t r = static_cast<std::uint8_t>(facet == 0 ? 50 : (facet == 1 ? 72 : (facet == 2 ? 90 : 118)));
                            row[x * 3 + 0] = b;
                            row[x * 3 + 1] = g;
                            row[x * 3 + 2] = r;
                        }
                    }
                }
                draw_joy_(img, mapper_.point("joystick_center"), mapper_.scale());
                draw_sprint_button_overlay(img, mapper_.point("sprint_button"), mapper_.scale(), true);
                return Result<Image>::success(std::move(img));
            }
            const CoordMapper& mapper_;
            OceanSide side_;
            NightBoulderSim& sim_;
            std::function<void(Image&, Point, double)> draw_joy_;
        } frames(mapper, test_side, sim, draw_pushed_joystick);

        // 前置探针：实证 hit 帧精准落在 R6 夜间 b3d.detected 区间且不满足 dusk_or_large_boulder，flicker 帧精准落入 det=0！
        {
            sim.probe_mode = 1;
            auto c_hit = frames.capture();
            sim.probe_mode = 2;
            auto c_flk = frames.capture();
            sim.probe_mode = 0;
            sim.frames = 0;
            EXPECT_TRUE(c_hit.ok() && c_flk.ok());
            const CoastalSceneSegment sc_hit = segment_coastal_scene(c_hit.value.view(), nullptr, &mapper, false);
            const Close3DBoulderHit b_hit =
                detect_close_3d_boulder_block(c_hit.value.view(), sc_hit.ocean.mask_small.view(), sc_hit.pier_mask_small.view());
            EXPECT_TRUE(b_hit.detected);
            EXPECT_TRUE(b_hit.area_px_720 >= 32000 && b_hit.area_px_720 <= 48000);
            EXPECT_TRUE(b_hit.center_rock >= 0.27 && b_hit.center_rock <= 0.44);
            EXPECT_TRUE(b_hit.bbox_w_720 < 320);

            const CoastalSceneSegment sc_flk = segment_coastal_scene(c_flk.value.view(), nullptr, &mapper, false);
            const Close3DBoulderHit b_flk =
                detect_close_3d_boulder_block(c_flk.value.view(), sc_flk.ocean.mask_small.view(), sc_flk.pier_mask_small.view());
            EXPECT_FALSE(b_flk.detected);
            EXPECT_TRUE(b_flk.area_px_720 >= 22000 && b_flk.area_px_720 < 32000);
        }

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (sim.escape_t < 0.0 &&
                (l.find("近距离大面积立体巨石/岩崖") != std::string::npos ||
                 l.find("自动退步转视角优雅掉头") != std::string::npos)) {
                sim.escape_t = clock.now_s();
                sim.saw_boulder_uturn = true;
            }
        };
        ctx.is_stopping = [&]() {
            return sim.frames >= 220 || (sim.escape_t > 0.0 && (clock.now_s() - sim.escape_t) >= 0.4) ||
                   (sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 12.0);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.walk_start_t > 0.0);
        EXPECT_TRUE(sim.saw_boulder_uturn);
        EXPECT_TRUE(sim.escape_t > sim.walk_start_t && (sim.escape_t - sim.walk_start_t) < 8.0);
    }

    // 子测 B：开阔平坦干沙滩 + 侧边可绕行小礁石高速推进 10s+，严保 0 巨石误报、0 掉头、0 看门狗误触发！
    {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct OpenSandSim {
            int frames = 0;
            double walk_start_t = -1.0;
            int boulder_logs = 0;
            int watchdog_logs = 0;
        } sim;

        struct OpenSandBackend final : public ITouchBackend {
            OpenSandBackend(OpenSandSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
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
            OpenSandSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct OpenSandFrames final : public IFrameSource {
            OpenSandFrames(const CoordMapper& m, OpenSandSim& s,
                           std::function<void(Image&, Point, double)> draw_joy)
                : mapper_(m), sim_(s), draw_joy_(std::move(draw_joy)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                Image img(1280, 720, PixelFormat::BGR24, 0);
                const int scroll_y = (f * 36) % 180;
                for (int y = 0; y < 720; ++y) {
                    std::uint8_t* row = img.row(y);
                    const int band = ((y + scroll_y) / 36) & 1;
                    for (int x = 0; x < 1280; ++x) {
                        if (x >= 800) {
                            row[x * 3 + 0] = 192;
                            row[x * 3 + 1] = 122;
                            row[x * 3 + 2] = 22; // 右侧清晰海面
                        } else {
                            // 宽阔可通行暖色干沙滩 (walkable_sand 占比高)
                            row[x * 3 + 0] = static_cast<std::uint8_t>(band ? 126 : 138);
                            row[x * 3 + 1] = static_cast<std::uint8_t>(band ? 164 : 176);
                            row[x * 3 + 2] = static_cast<std::uint8_t>(band ? 196 : 208);
                        }
                    }
                }
                // 偶发路边可绕行小块礁石（左侧远端，左右干滩走廊均宽阔可通行）
                if (f % 4 == 1) {
                    img.fill_rect_bgr({270, 180, 140, 110}, 92, 80, 70);
                }
                draw_joy_(img, mapper_.point("joystick_center"), mapper_.scale());
                draw_sprint_button_overlay(img, mapper_.point("sprint_button"), mapper_.scale(), true);
                return Result<Image>::success(std::move(img));
            }
            const CoordMapper& mapper_;
            OpenSandSim& sim_;
            std::function<void(Image&, Point, double)> draw_joy_;
        } frames(mapper, sim, draw_pushed_joystick);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (l.find("近距离大面积立体巨石/岩崖") != std::string::npos) ++sim.boulder_logs;
            if (l.find("未检出有效前向推进") != std::string::npos ||
                l.find("强制触发绕障/掉头脱困") != std::string::npos) {
                ++sim.watchdog_logs;
            }
        };
        ctx.is_stopping = [&]() {
            return sim.frames >= 280 || (sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 10.5);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(res.turnarounds, 0);
        EXPECT_EQ(sim.boulder_logs, 0);
        EXPECT_EQ(sim.watchdog_logs, 0);
        EXPECT_TRUE(sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 10.0);
    }
}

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
                const std::uint8_t surf = static_cast<std::uint8_t>((f % 2 == 0) ? 246 : 196);
                const int shimmer =
                    (elapsed >= 1.60 && elapsed < reveal_s_) ? (((f * 13) % 37) - 18) : ((f % 2 == 0) ? 4 : -4);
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
            if (sim.escape_t < 0.0 &&
                (l.find("视觉地标持续未前进") != std::string::npos ||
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
            // A.4 硬底线 (stag_dt>=6.0s) 首遇 warned=0 必须跳过重按直接强制脱困（且实证命中横向 44px 大偏移）！
            EXPECT_TRUE(sim.reseat_t < 0.0);
            EXPECT_TRUE(sim.saw_place_escape);
            EXPECT_TRUE(sim.saw_large_dx_escape);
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
PETIT_TEST(v10_r8_night_smooth_beach_zero_fp_vs_3d_faceted_rock_escape) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::is_regular_file(preset_720));

    struct Mark { int x, y, w, h; std::uint8_t b, g, r; };
    static constexpr Mark kMarksRight[] = {
        {210, 155, 36, 26, 62, 54, 48}, {310, 195, 44, 30, 86, 76, 68},
        {415, 160, 32, 36, 56, 48, 42}, {500, 210, 42, 26, 94, 82, 72},
        {240, 275, 40, 32, 70, 62, 54}, {355, 290, 34, 26, 54, 46, 40},
        {460, 268, 46, 30, 88, 78, 70}, {285, 365, 38, 32, 60, 52, 46},
        {395, 382, 42, 28, 92, 80, 70}, {495, 355, 32, 36, 58, 50, 44},
        {225, 455, 44, 28, 84, 74, 66}, {345, 470, 36, 30, 52, 44, 38},
        {455, 448, 40, 32, 90, 78, 68}, {315, 525, 38, 28, 64, 56, 48},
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

    auto render_night_smooth_beach = [&](OceanSide ocean_side, int dy_scroll, bool draw_marks) {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 1280; ++x) {
                const bool is_ocean = (ocean_side == OceanSide::Right) ? (x >= 790) : (x < 490);
                if (is_ocean) {
                    row[x * 3 + 0] = 148;
                    row[x * 3 + 1] = 88;
                    row[x * 3 + 2] = 18; // 夜间深蓝海面
                } else {
                    // 夜间冷蓝灰平滑开阔沙滩（luma≈70, S∈[36,52], B-R∈[12,24], 干湿滩平缓渐变 + 极柔和沙纹前滚，
                    // 局部 Sobel 梯度 <=1.5 仍严格属于光滑平滩，但可向光流与 land_mad 提供真实前向滚动信号）
                    const double dist_sea =
                        (ocean_side == OceanSide::Right)
                            ? std::clamp(static_cast<double>(790 - x) / 620.0, 0.0, 1.0)
                            : std::clamp(static_cast<double>(x - 490) / 620.0, 0.0, 1.0);
                    const double ripple = 5.5 * std::sin(static_cast<double>(y - dy_scroll) * (2.0 * VirtualJoystick::kPi / 96.0));
                    int b = static_cast<int>(std::lround(64.0 + 48.0 * dist_sea + ripple));
                    int g = static_cast<int>(std::lround(56.0 + 42.0 * dist_sea + ripple * 0.9));
                    int r = static_cast<int>(std::lround(50.0 + 34.0 * dist_sea + ripple * 0.8));
                    // 角色落影（位于人物脚下居中偏下，曾令整块 v_span 虚高骗过旧检测器）
                    const double dx = static_cast<double>(x - 640) / 34.0;
                    const double dy = static_cast<double>(y - 355) / 22.0;
                    if (dx * dx + dy * dy < 1.0) {
                        b -= 26;
                        g -= 22;
                        r -= 20;
                    }
                    row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(b, 0, 255));
                    row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(g, 0, 255));
                    row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(r, 0, 255));
                }
            }
        }
        if (draw_marks) {
            // 在海滩下半与外侧绘制随前向奔跑向下滚动的岸边地标（贝壳/漂木点缀），避开居中走廊 y=160..372 内的巨石检验区，
            // 同时为 ORB 地标追踪与 estimate_inland_shift_720 提供真实前向位移。
            for (const auto& mk : kMarksRight) {
                const int mx = (ocean_side == OceanSide::Right) ? mk.x : (1280 - mk.x - mk.w);
                const int my = 80 + ((mk.y - 80 + dy_scroll) % 520);
                if (mx + mk.w > 440 && mx < 840 && my + mk.h > 155 && my < 378) continue;
                // 暖色漂木/贝壳地标（不在岩壁色域内），为 ORB 与光流提供真实前向滚动信号。
                img.fill_rect_bgr({mx, my, mk.w, mk.h}, 102, 142, 176);
                img.fill_rect_bgr({mx + 6, my + 5, mk.w / 3, mk.h / 3}, 42, 62, 86);
            }
        }
        return img;
    };

    // 子测 A：夜间深蓝灰平滑开阔沙滩 L/R 双侧 12s+ 巡逻 -> 0 巨石误判、0 假掉头、0 看门狗误触发！
    for (const OceanSide test_side : {OceanSide::Right, OceanSide::Left}) {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        // 前置探针：直接核验 detect_close_3d_boulder_block 在夜间平滑平滩上 0 误判且还原宽阔可通行走廊！
        {
            Image probe = render_night_smooth_beach(test_side, 0, true);
            const CoastalSceneSegment sc = segment_coastal_scene(probe.view(), nullptr, &mapper, false);
            EXPECT_TRUE(sc.ocean.ocean_ratio >= 0.15);
            const Close3DBoulderHit b =
                detect_close_3d_boulder_block(probe.view(), sc.ocean.mask_small.view(), sc.pier_mask_small.view());
            EXPECT_FALSE(b.detected);
            EXPECT_EQ(b.area_px_720, 0);
            EXPECT_TRUE(b.left_walkable >= 0.40 || b.right_walkable >= 0.40);
        }

        struct NightSmoothSim {
            int frames = 0;
            double walk_start_t = -1.0;
            int boulder_logs = 0;
            int watchdog_logs = 0;
        } sim;

        struct NightSmoothBackend final : public ITouchBackend {
            NightSmoothBackend(NightSmoothSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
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
            NightSmoothSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct NightSmoothFrames final : public IFrameSource {
            NightSmoothFrames(const CoordMapper& m, const RecordingClock& c, OceanSide side, NightSmoothSim& s,
                              std::function<Image(OceanSide, int, bool)> render,
                              std::function<void(Image&, Point, double)> draw_joy)
                : mapper_(m), clk_(c), side_(side), sim_(s), render_(std::move(render)), draw_joy_(std::move(draw_joy)) {}
            Result<Image> capture() override {
                ++sim_.frames;
                const double elapsed = (sim_.walk_start_t > 0.0) ? (clk_.now_s() - sim_.walk_start_t) : 0.0;
                const int dy_scroll = static_cast<int>(std::lround(elapsed * 115.0));
                Image img = render_(side_, dy_scroll, true);
                draw_joy_(img, mapper_.point("joystick_center"), mapper_.scale());
                draw_sprint_button_overlay(img, mapper_.point("sprint_button"), mapper_.scale(), true);
                return Result<Image>::success(std::move(img));
            }
            const CoordMapper& mapper_;
            const RecordingClock& clk_;
            OceanSide side_;
            NightSmoothSim& sim_;
            std::function<Image(OceanSide, int, bool)> render_;
            std::function<void(Image&, Point, double)> draw_joy_;
        } frames(mapper, clock, test_side, sim, render_night_smooth_beach, draw_pushed_joystick);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (l.find("近距离大面积立体巨石/岩崖") != std::string::npos) ++sim.boulder_logs;
            if (l.find("持续零前向推进") != std::string::npos) ++sim.watchdog_logs;
        };
        ctx.is_stopping = [&]() {
            return sim.frames >= 360 || (sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 12.6);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(res.turnarounds, 0);
        EXPECT_EQ(sim.boulder_logs, 0);
        EXPECT_EQ(sim.watchdog_logs, 0);
        EXPECT_TRUE(sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 12.0);
    }

    // 子测 B：同夜间光照叠加带强局部 3D 棱面梯度的真巨石顶墙（L/R 双侧）-> 稳定检出并 <8.0s 优雅掉头脱困！
    auto draw_3d_faceted_night_rock = [](Image& img, OceanSide ocean_side, int jitter_dx) {
        const int rx0 = std::clamp(((ocean_side == OceanSide::Right) ? 350 : 410) + jitter_dx, 250, 470);
        const int rx1 = rx0 + 520;
        for (int y = 96; y < 376; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = rx0; x < std::min(1030, rx1); ++x) {
                const int facet = ((x + y) / 24) % 4;
                const std::uint8_t b = static_cast<std::uint8_t>(facet == 0 ? 74 : (facet == 1 ? 104 : (facet == 2 ? 128 : 162)));
                const std::uint8_t g = static_cast<std::uint8_t>(facet == 0 ? 60 : (facet == 1 ? 86 : (facet == 2 ? 106 : 136)));
                const std::uint8_t r = static_cast<std::uint8_t>(facet == 0 ? 50 : (facet == 1 ? 72 : (facet == 2 ? 90 : 118)));
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = r;
            }
        }
    };

    for (const OceanSide test_side : {OceanSide::Right, OceanSide::Left}) {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        // 前置探针：同光照真 3D 棱面巨石必须稳定命中 b3d.detected=true！
        {
            Image probe = render_night_smooth_beach(test_side, 0, false);
            draw_3d_faceted_night_rock(probe, test_side, 0);
            const CoastalSceneSegment sc = segment_coastal_scene(probe.view(), nullptr, &mapper, false);
            const Close3DBoulderHit b =
                detect_close_3d_boulder_block(probe.view(), sc.ocean.mask_small.view(), sc.pier_mask_small.view());
            EXPECT_TRUE(b.detected);
            EXPECT_TRUE(b.area_px_720 >= 32000);
            EXPECT_TRUE(b.center_rock >= 0.24);
        }

        struct NightRockSim {
            int frames = 0;
            double walk_start_t = -1.0;
            double escape_t = -1.0;
            bool saw_boulder_uturn = false;
        } sim;

        struct NightRockBackend final : public ITouchBackend {
            NightRockBackend(NightRockSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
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
            NightRockSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct NightRockFrames final : public IFrameSource {
            NightRockFrames(const CoordMapper& m, OceanSide side, NightRockSim& s,
                            std::function<Image(OceanSide, int, bool)> render,
                            std::function<void(Image&, OceanSide, int)> draw_rock,
                            std::function<void(Image&, Point, double)> draw_joy)
                : mapper_(m), side_(side), sim_(s), render_(std::move(render)),
                  draw_rock_(std::move(draw_rock)), draw_joy_(std::move(draw_joy)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                Image img = render_(side_, 0, false);
                if (f >= 2) {
                    draw_rock_(img, side_, ((f % 3) - 1) * 8);
                }
                draw_joy_(img, mapper_.point("joystick_center"), mapper_.scale());
                draw_sprint_button_overlay(img, mapper_.point("sprint_button"), mapper_.scale(), true);
                return Result<Image>::success(std::move(img));
            }
            const CoordMapper& mapper_;
            OceanSide side_;
            NightRockSim& sim_;
            std::function<Image(OceanSide, int, bool)> render_;
            std::function<void(Image&, OceanSide, int)> draw_rock_;
            std::function<void(Image&, Point, double)> draw_joy_;
        } frames(mapper, test_side, sim, render_night_smooth_beach, draw_3d_faceted_night_rock, draw_pushed_joystick);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (sim.escape_t < 0.0 && l.find("近距离大面积立体巨石/岩崖") != std::string::npos) {
                sim.escape_t = clock.now_s();
                sim.saw_boulder_uturn = true;
            }
        };
        ctx.is_stopping = [&]() {
            return sim.frames >= 220 || (sim.escape_t > 0.0 && (clock.now_s() - sim.escape_t) >= 0.4) ||
                   (sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 12.0);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.walk_start_t > 0.0);
        EXPECT_TRUE(sim.saw_boulder_uturn);
        EXPECT_TRUE(sim.escape_t > sim.walk_start_t && (sim.escape_t - sim.walk_start_t) < 8.0);
    }

    // 子测 C：前向推进抑制双保险独立验证：
    // 0..4.2s 正常奔跑越过起步宽限 (2.0s) 并建立 ORB 真实前向推进；4.2..8.4s 持续高速滚动期间叠加真 3D 岩石块，
    // 验证连续 4.2s 绝不误打断飞奔；8.4s 起冻结前滚模拟真正顶墙，验证撞停后 <8.0s 迅速触发巨石掉头脱困！
    {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        auto render_cruise_frame = [&](double elapsed) {
            const double scroll_t = std::min(elapsed, 8.4);
            const int dy_scroll = static_cast<int>(std::lround(scroll_t * 72.0));
            Image img(1280, 720, PixelFormat::BGR24, 0);
            for (int y = 0; y < 720; ++y) {
                std::uint8_t* row = img.row(y);
                const double ripple = 5.5 * std::sin(static_cast<double>(y - dy_scroll) * (2.0 * VirtualJoystick::kPi / 96.0));
                for (int x = 0; x < 1280; ++x) {
                    if (x < 490) {
                        row[x * 3 + 0] = 152;
                        row[x * 3 + 1] = 92;
                        row[x * 3 + 2] = 18;
                    } else {
                        row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(68.0 + ripple)), 0, 255));
                        row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(60.0 + ripple * 0.9)), 0, 255));
                        row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(54.0 + ripple * 0.8)), 0, 255));
                    }
                }
            }
            // 无周期卷绕的无限延展海岸地标（每枚地标具备唯一 2x2 亮暗拼接码，确保 ORB Lowe ratio 稳定匹配）：
            for (int row_id = -4; row_id < 28; ++row_id) {
                const int wy = row_id * 56;
                const int base_y = 540 - wy + dy_scroll;
                if (base_y < 70 || base_y > 600) continue;
                for (int col = 0; col < 3; ++col) {
                    const unsigned int seed = static_cast<unsigned int>((row_id + 20) * 131u + col * 977u + 17u);
                    const unsigned int h = (seed ^ (seed >> 7)) * 2654435761u;
                    const int mx = 575 + col * 132 + static_cast<int>(h % 44u);
                    const int my = base_y + static_cast<int>((h >> 6) % 18u) - 9;
                    const int mw = 32 + static_cast<int>((h >> 11) % 18u);
                    const int mh = 26 + static_cast<int>((h >> 16) % 14u);
                    if (my < 72 || my + mh > 610 || mx + mw > 1020) continue;
                    // 2x2 象限不同明暗组合，令每块地标角点描述子彼此高度唯一
                    const int hw = mw / 2;
                    const int hh = mh / 2;
                    for (int qy = 0; qy < 2; ++qy) {
                        for (int qx = 0; qx < 2; ++qx) {
                            const int bit = static_cast<int>((h >> (20 + qy * 2 + qx)) & 3u);
                            const std::uint8_t v = static_cast<std::uint8_t>(bit == 0 ? 44 : (bit == 1 ? 112 : (bit == 2 ? 172 : 226)));
                            img.fill_rect_bgr({mx + qx * hw, my + qy * hh, hw, hh},
                                              static_cast<std::uint8_t>(std::max(0, static_cast<int>(v) - 12)),
                                              v,
                                              static_cast<std::uint8_t>(std::min(255, static_cast<int>(v) + 14)));
                        }
                    }
                }
            }
            // t>=4.2s 叠加正前强 3D 非周期哈希棱面岩石地形（无限纵向坐标 wy = y - dy_scroll 连续滚动 72px/s，无回卷别名）：
            // 4.2..8.4s 持续确认前向巡航期间应被 confirmed_real_coast_cruise 保护绝不在 1.2s 内误打断；>=8.4s 停滚撞墙后 <8.0s 必脱困！
            if (elapsed >= 4.2) {
                for (int y = 60; y < 600; ++y) {
                    std::uint8_t* row = img.row(y);
                    const int wy = y - dy_scroll + 20000;
                    const int cy = wy / 20;
                    for (int x = 470; x < 840; ++x) {
                        const int cx = x / 20;
                        const unsigned int rh = static_cast<unsigned int>(cx * 73856093u ^ cy * 19349663u);
                        const int facet = static_cast<int>((rh ^ (rh >> 13)) & 3u);
                        row[x * 3 + 0] = static_cast<std::uint8_t>(facet == 0 ? 74 : (facet == 1 ? 104 : (facet == 2 ? 128 : 162)));
                        row[x * 3 + 1] = static_cast<std::uint8_t>(facet == 0 ? 60 : (facet == 1 ? 86 : (facet == 2 ? 106 : 136)));
                        row[x * 3 + 2] = static_cast<std::uint8_t>(facet == 0 ? 50 : (facet == 1 ? 72 : (facet == 2 ? 90 : 118)));
                    }
                }
            }
            draw_pushed_joystick(img, mapper.point("joystick_center"), mapper.scale());
            draw_sprint_button_overlay(img, mapper.point("sprint_button"), mapper.scale(), true);
            return img;
        };

        // 前置核验：1) 0..1.6s ORB 真实检出前向位移 (>=90px)；2) t=4.6s 巨石帧确实命中 b3d.detected=true！
        {
            const Image f0 = render_cruise_frame(0.2);
            const Image f1 = render_cruise_frame(1.8);
            const Image fb = render_cruise_frame(4.6);
            const auto sc0 = segment_coastal_scene(f0.view(), nullptr, &mapper, false);
            const auto sc1 = segment_coastal_scene(f1.view(), nullptr, &mapper, false);
            const auto scb = segment_coastal_scene(fb.view(), nullptr, &mapper, false);
            const auto sm = match_shore_progress(extract_shore_features(f0.view(), sc0.ocean.mask_small.view()),
                                                 extract_shore_features(f1.view(), sc1.ocean.mask_small.view()));
            EXPECT_TRUE(sm.matched && sm.dy_1280 >= 80.0);
            const auto bh = detect_close_3d_boulder_block(fb.view(), scb.ocean.mask_small.view(), scb.pier_mask_small.view());
            EXPECT_TRUE(bh.detected);
        }

        struct CruiseGateSim {
            int frames = 0;
            double walk_start_t = -1.0;
            double premature_turn_t = -1.0;
            double escape_t = -1.0;
        } sim;

        struct CruiseGateBackend final : public ITouchBackend {
            CruiseGateBackend(CruiseGateSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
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
            CruiseGateSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct CruiseGateFrames final : public IFrameSource {
            CruiseGateFrames(const RecordingClock& c, CruiseGateSim& s, std::function<Image(double)> render)
                : clk_(c), sim_(s), render_(std::move(render)) {}
            Result<Image> capture() override {
                ++sim_.frames;
                const double elapsed = (sim_.walk_start_t > 0.0) ? (clk_.now_s() - sim_.walk_start_t) : 0.0;
                return Result<Image>::success(render_(elapsed));
            }
            const RecordingClock& clk_;
            CruiseGateSim& sim_;
            std::function<Image(double)> render_;
        } frames(clock, sim, render_cruise_frame);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            const bool is_escape =
                (l.find("近距离大面积立体巨石/岩崖") != std::string::npos ||
                 l.find("视觉地标持续未前进") != std::string::npos ||
                 l.find("执行 S-curve 掉头") != std::string::npos ||
                 l.find("自动退步转视角优雅掉头") != std::string::npos);
            if (is_escape) {
                const double rel = (sim.walk_start_t > 0.0) ? (clock.now_s() - sim.walk_start_t) : 0.0;
                if (rel < 8.2 && sim.premature_turn_t < 0.0) {
                    sim.premature_turn_t = rel;
                }
                if (sim.escape_t < 0.0) {
                    sim.escape_t = clock.now_s();
                }
            }
        };
        ctx.is_stopping = [&]() {
            return sim.frames >= 480 || (sim.escape_t > 0.0 && (clock.now_s() - sim.escape_t) >= 0.4) ||
                   (sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 18.0);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.walk_start_t > 0.0);
        // 确认前向巡航期间 4.2s 连续暴露下未被 1.2s 误打断！
        EXPECT_TRUE(sim.premature_turn_t < 0.0);
        // 8.4s 停滚撞墙后必须在 <8.0s 内脱困！
        EXPECT_TRUE(sim.escape_t > sim.walk_start_t + 8.2);
        EXPECT_TRUE((sim.escape_t - (sim.walk_start_t + 8.4)) < 8.0);
    }
}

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
            EXPECT_TRUE(sim.reported_yaw_px >= 1450 && sim.reported_yaw_px <= 2020);
            EXPECT_TRUE(sim.reported_yaw_deg >= 162 && sim.reported_yaw_deg <= 226);
            EXPECT_TRUE(std::abs(sim.stepped_net_dx) >= 1450.0 && std::abs(sim.stepped_net_dx) <= 2050.0);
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
                            // 当 SmoothTurnServo 转到 ~520px (<80%) 时推进模拟时钟越过 5.0s 超时退出，
                            // 制造未转足进入 scan_360 + 回正归零的精确复现路径。
                            if (!sim_.forced_servo_timeout && sim_.peak_before_unwind >= 480.0) {
                                sim_.forced_servo_timeout = true;
                                clk_.advance(5.1);
                            }
                            if (sim_.saw_raise_scan && sim_.peak_before_unwind >= 400.0 &&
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
                if (sim_.saw_raise_scan && !sim_.saw_unwind_to_zero) {
                    // scan_360 期间持续无海，按真机 ~0.45s/帧（含 ONNX 推理+截屏）推进验证 max_sweep_s=2.8s 快速结束。
                    clk_.advance(0.45);
                    return Result<Image>::success(mk_(OceanSide::None, OceanSide::None));
                }
                if (sim_.saw_unwind_to_zero) {
                    // 回正归零并倒退后：先呈现对侧角落露海（复现 fallback_side==opp_side 但 sent_yaw_dx==0）；
                    // 仅在后端实发 >=480px 真实转镜后才切为完整对侧开阔海岸使闭环收敛。
                    if (sim_.post_unwind_abs_dx >= 480.0) {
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
            if (l.find("跳过地图寻路直接补转并锁") != std::string::npos) {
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
        EXPECT_TRUE(sim.saw_unwind_to_zero);
        EXPECT_FALSE(sim.saw_zero_px_fake_log);
        EXPECT_TRUE(sim.saw_recovery_flip_log);
        EXPECT_TRUE(sim.post_unwind_abs_dx >= 480.0);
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
PETIT_TEST(v10_r9_place_stag_sprint_or_recent_boulder_skips_reseat_under_8s) {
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

    // 前置核验：模拟夜间端点 A 高饱和石板蓝灰 3D 棱面礁石（H≈108, S≈140, B-R≈50, G-R≈20）须被准确检出！
    {
        CoordMapper pm(1280, 720);
        EXPECT_TRUE(pm.apply_profile_file(preset_720).ok());
        Image rock_f(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = rock_f.row(y);
            for (int x = 0; x < 1280; ++x) {
                if (x < 440) {
                    row[x * 3 + 0] = 200; row[x * 3 + 1] = 126; row[x * 3 + 2] = 20;
                } else {
                    row[x * 3 + 0] = 48; row[x * 3 + 1] = 148; row[x * 3 + 2] = 56;
                }
            }
        }
        for (int y = 80; y < 370; ++y) {
            std::uint8_t* row = rock_f.row(y);
            for (int x = 440; x < 920; ++x) {
                const int facet = ((x + y) / 22) % 4;
                // 精准对齐夜间端点 A 实拍色域：B∈[84,132], G∈[58,94], R∈[38,68], S≈132..145, G-R≈20..26
                row[x * 3 + 0] = static_cast<std::uint8_t>(facet == 0 ? 84 : (facet == 1 ? 102 : (facet == 2 ? 120 : 138)));
                row[x * 3 + 1] = static_cast<std::uint8_t>(facet == 0 ? 58 : (facet == 1 ? 70 : (facet == 2 ? 84 : 100)));
                row[x * 3 + 2] = static_cast<std::uint8_t>(facet == 0 ? 38 : (facet == 1 ? 47 : (facet == 2 ? 56 : 68)));
            }
        }
        const auto sc = segment_coastal_scene(rock_f.view(), nullptr, &pm, false);
        const auto bh = detect_close_3d_boulder_block(rock_f.view(), sc.ocean.mask_small.view(), sc.pier_mask_small.view());
        EXPECT_TRUE(bh.detected);
        EXPECT_TRUE(bh.area_px_720 >= 80000);
    }

    // 遍历子测 A (mode=0: vis_sprinting_now=true 无巨石) 与子测 B (mode=1: vis_sprinting_now=false + 近 4.8s 巨石压力)
    for (const int mode : {0, 1}) {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct SkipReseatSim {
            int frames = 0;
            double walk_start_t = -1.0;
            int reseat_logs = 0;
            bool saw_place_escape = false;
            double escape_t = -1.0;
        } sim;

        struct SkipReseatBackend final : public ITouchBackend {
            SkipReseatBackend(SkipReseatSim& s, const RecordingClock& c) : sim_(s), clk_(c) {}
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
            SkipReseatSim& sim_;
            const RecordingClock& clk_;
        } backend(sim, clock);

        struct SkipReseatFrames final : public IFrameSource {
            SkipReseatFrames(const CoordMapper& m, const RecordingClock& c, SkipReseatSim& s, int md,
                             std::function<void(Image&, Point, double)> dj)
                : mapper_(m), clk_(c), sim_(s), mode_(md), dj_(std::move(dj)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                const double el = (sim_.walk_start_t > 0.0) ? (clk_.now_s() - sim_.walk_start_t) : 0.0;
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
                if (mode_ == 1 && el >= 1.60 && el < 2.20) {
                    // 越过开局宽限期后短暂出现 0.60s 夜间蓝灰 3D 真礁（刷新 last_boulder_pressure_t，但不满 1.25s 直接巨石掉头），
                    // 并在 el∈[1.55, 6.25) 隐藏地标使 place_stag 在距巨石压力 ~4.1s..4.5s (严格 >3.5s 且 <=6.5s) 首次命中！
                    for (int y = 90; y < 365; ++y) {
                        std::uint8_t* row = img.row(y);
                        for (int x = 440; x < 920; ++x) {
                            const int facet = ((x + y) / 22) % 4;
                            row[x * 3 + 0] = static_cast<std::uint8_t>(facet == 0 ? 84 : (facet == 1 ? 102 : (facet == 2 ? 120 : 138)));
                            row[x * 3 + 1] = static_cast<std::uint8_t>(facet == 0 ? 58 : (facet == 1 ? 70 : (facet == 2 ? 84 : 100)));
                            row[x * 3 + 2] = static_cast<std::uint8_t>(facet == 0 ? 38 : (facet == 1 ? 47 : (facet == 2 ? 56 : 68)));
                        }
                    }
                }
                const bool show_marks = (mode_ == 0) || (el < 1.55 || el >= 6.25);
                if (show_marks) {
                    for (const auto& mk : kMarks) {
                        img.fill_rect_bgr({mk.x, mk.y, mk.w, mk.h}, mk.b, mk.g, mk.r);
                        img.fill_rect_bgr({mk.x + 6, mk.y + 5, mk.w / 3, mk.h / 3},
                                          static_cast<std::uint8_t>(std::min(255, mk.b + 48)),
                                          static_cast<std::uint8_t>(std::min(255, mk.g + 48)),
                                          static_cast<std::uint8_t>(std::min(255, mk.r + 48)));
                    }
                }
                dj_(img, mapper_.point("joystick_center"), mapper_.scale());
                draw_sprint_button_overlay(img, mapper_.point("sprint_button"), mapper_.scale(), mode_ == 0);
                return Result<Image>::success(std::move(img));
            }
            const CoordMapper& mapper_;
            const RecordingClock& clk_;
            SkipReseatSim& sim_;
            int mode_;
            std::function<void(Image&, Point, double)> dj_;
        } frames(mapper, clock, sim, mode, draw_pushed_joy);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (l.find("视觉地标检出原地零推进") != std::string::npos) {
                ++sim.reseat_logs;
            }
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
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.walk_start_t > 0.0);
        EXPECT_EQ(sim.reseat_logs, 0);
        EXPECT_TRUE(sim.saw_place_escape);
        EXPECT_TRUE(sim.escape_t > sim.walk_start_t && (sim.escape_t - sim.walk_start_t) < 8.0);
    }
}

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

PETIT_TEST(v10_r10_tight_shore_curve_carve_and_no_drift_out) {
    // R10 前端根因（#498）纯合成回归：
    // 1) 核验 CoastalContourTracker 向海收敛阈值收紧至 ~78px（52px 不盲纠偏、88px 即收敛，凸弯向海切角更果断）；
    // 2) 运动学闭环模拟（L/R 对称）：高速疾跑沿向海侧外拐凸弯前行时，向海压弯摇杆 + 凸弯强镜头跟随
    //    将离岸距牢牢锁紧（不甩上干沙滩丢海、0 假掉头、0 踩深水）。
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::exists(preset_720));
    CoordMapper mapper(1280, 720);
    EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

    auto make_curved_shore = [](OceanSide side, double shore_dist_px, double bend_slope) {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            // y < 380 为前方：bend_slope > 0 表示前方海岸向海侧外拐（凸弯，直走会漂上干沙滩）
            const double ahead_frac = std::max(0.0, (380.0 - static_cast<double>(y)) / 300.0);
            const double bend_px = bend_slope * ahead_frac * ahead_frac;
            const double edge_x = (side == OceanSide::Left)
                                      ? (640.0 - shore_dist_px - bend_px)
                                      : (640.0 + shore_dist_px + bend_px);
            for (int x = 0; x < 1280; ++x) {
                const bool is_oc = (side == OceanSide::Left) ? (static_cast<double>(x) < edge_x)
                                                             : (static_cast<double>(x) >= edge_x);
                if (is_oc) {
                    row[x * 3 + 0] = 204; row[x * 3 + 1] = 132; row[x * 3 + 2] = 22;
                } else {
                    row[x * 3 + 0] = 152; row[x * 3 + 1] = 186; row[x * 3 + 2] = 212;
                }
            }
        }
        return img;
    };

    // 1) 静态收敛阈值与凸弯向海切角单测（L/R 对称）
    for (const OceanSide side : {OceanSide::Left, OceanSide::Right}) {
        petit::coastal::CoastalContourTracker trk(petit::coastal::PatrolTrackerConfig::tight_shore());
        trk.reset(side);
        const auto sc_close = segment_coastal_scene(make_curved_shore(side, 52.0, 0.0).view(), nullptr, &mapper, false);
        const auto dec_close = trk.step_from_scene(sc_close, {}, {}, &mapper);
        EXPECT_FALSE(dec_close.should_converge_seaward);

        const auto sc_mid = segment_coastal_scene(make_curved_shore(side, 92.0, 140.0).view(), nullptr, &mapper, false);
        const auto dec_mid = trk.step_from_scene(sc_mid, {}, {}, &mapper);
        EXPECT_TRUE(dec_mid.should_converge_seaward);
        constexpr double kFwdAngle = -VirtualJoystick::kPi * 0.5;
        const double sea_pull_rad = (side == OceanSide::Left)
                                        ? (kFwdAngle - dec_mid.recommended_move_angle_rad)
                                        : (dec_mid.recommended_move_angle_rad - kFwdAngle);
        EXPECT_TRUE(sea_pull_rad >= 0.35);
    }

    // 2) 运动学闭环模拟：直道 -> 向海凸弯（持续外漂扰动）-> 直道，L/R 双侧验证紧贴海边不甩出
    for (const OceanSide side : {OceanSide::Left, OceanSide::Right}) {
        RecordingClock clock;
        struct KinSim {
            OceanSide side = OceanSide::Left;
            int frames = 0;
            double shore_dist_px = 68.0;
            double max_shore_dist_px = 68.0;
            double min_shore_dist_px = 68.0;
            double last_move_angle = -VirtualJoystick::kPi * 0.5;
            bool move_held = false;
            int seaward_carve_moves = 0;
            int seaward_cam_steps = 0;
            int cam_start_x = 0;
            bool cam_down = false;
        } sim;
        sim.side = side;

        struct KinBackend final : public ITouchBackend {
            KinBackend(KinSim& s, const CoordMapper& m) : sim_(s), mapper_(m) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int x0, int, int x1, int, int, int, int) override {
                apply_cam_dx(x1 - x0);
                return true;
            }
            bool touch_down(int ct, int x, int y, int) override {
                if (ct == VirtualJoystick::kMoveContact) { sim_.move_held = true; update_move(x, y); }
                if (ct == VirtualJoystick::kCameraContact) { sim_.cam_down = true; sim_.cam_start_x = x; }
                return true;
            }
            bool touch_move(int ct, int x, int y, int) override {
                if (ct == VirtualJoystick::kMoveContact) update_move(x, y);
                if (ct == VirtualJoystick::kCameraContact && sim_.cam_down) {
                    apply_cam_dx(x - sim_.cam_start_x);
                    sim_.cam_start_x = x;
                }
                return true;
            }
            bool touch_up(int ct) override {
                if (ct == VirtualJoystick::kMoveContact) sim_.move_held = false;
                if (ct == VirtualJoystick::kCameraContact) sim_.cam_down = false;
                return true;
            }
            void update_move(int x, int y) {
                const Point jc = mapper_.point("joystick_center");
                const double dx = static_cast<double>(x - jc.x);
                const double dy = static_cast<double>(y - jc.y);
                if (std::hypot(dx, dy) < 12.0) return;
                sim_.last_move_angle = std::atan2(dy, dx);
                constexpr double kFwdAngle = -VirtualJoystick::kPi * 0.5;
                const double sea_rad = (sim_.side == OceanSide::Left)
                                           ? (kFwdAngle - sim_.last_move_angle)
                                           : (sim_.last_move_angle - kFwdAngle);
                if (sea_rad >= 0.16) ++sim_.seaward_carve_moves;
            }
            void apply_cam_dx(int dx) {
                const bool seaward = (sim_.side == OceanSide::Left) ? (dx < -4) : (dx > 4);
                if (seaward) {
                    ++sim_.seaward_cam_steps;
                    // 相机朝海侧转正，减小前方离岸外漂趋势
                    sim_.shore_dist_px = std::max(44.0, sim_.shore_dist_px - std::min(16.0, std::abs(dx) * 0.08));
                }
            }
            KinSim& sim_;
            const CoordMapper& mapper_;
        } backend(sim, mapper);

        struct KinFrames final : public IFrameSource {
            KinFrames(KinSim& s, const CoordMapper& m,
                      std::function<Image(OceanSide, double, double)> render_fn)
                : sim_(s), mapper_(m), render_(std::move(render_fn)) {}
            Result<Image> capture() override {
                ++sim_.frames;
                const bool in_bend = (sim_.frames >= 5 && sim_.frames <= 20);
                const double bend_slope = in_bend ? 110.0 : 0.0;
                if (sim_.move_held) {
                    // 高速疾跑沿凸弯切线每拍天然向外漂 +18px，左摇杆向海压弯 sin(sea_rad) 直接抵消外漂
                    constexpr double kFwdAngle = -VirtualJoystick::kPi * 0.5;
                    const double sea_rad = (sim_.side == OceanSide::Left)
                                               ? (kFwdAngle - sim_.last_move_angle)
                                               : (sim_.last_move_angle - kFwdAngle);
                    const double drift = (in_bend ? 18.0 : 2.0) - 52.0 * std::sin(sea_rad);
                    sim_.shore_dist_px = std::clamp(sim_.shore_dist_px + drift, 36.0, 420.0);
                    sim_.max_shore_dist_px = std::max(sim_.max_shore_dist_px, sim_.shore_dist_px);
                    sim_.min_shore_dist_px = std::min(sim_.min_shore_dist_px, sim_.shore_dist_px);
                }
                Image img = render_(sim_.side, sim_.shore_dist_px, bend_slope);
                // 绘制异形非周期滚动地标（12 组独立尺寸与色块，避开周期混叠误判原地停滞）
                const int dy_scroll = (sim_.frames * 38) % 560;
                const int land_x0 = (sim_.side == OceanSide::Left) ? 840 : 120;
                for (int i = 0; i < 12; ++i) {
                    const int mx = land_x0 + ((i * 73) % 240);
                    const int my = 70 + ((i * 59 + dy_scroll) % 560);
                    const int mw = 28 + (i % 4) * 7;
                    const int mh = 22 + ((i * 3) % 4) * 6;
                    img.fill_rect_bgr({mx, my, mw, mh},
                                      static_cast<std::uint8_t>(68 + (i * 11) % 60),
                                      static_cast<std::uint8_t>(104 + (i * 13) % 55),
                                      static_cast<std::uint8_t>(142 + (i * 17) % 50));
                    img.fill_rect_bgr({mx + 5, my + 4, mw / 3, mh / 3}, 38, 56, 78);
                }
                draw_sprint_button_overlay(img, mapper_.point("sprint_button"), mapper_.scale(), true);
                return Result<Image>::success(std::move(img));
            }
            KinSim& sim_;
            const CoordMapper& mapper_;
            std::function<Image(OceanSide, double, double)> render_;
        } frames(sim, mapper, make_curved_shore);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.is_stopping = [&]() { return sim.frames >= 28; };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"sprint_mode":"always","continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.turnarounds, 0);
        EXPECT_TRUE(sim.seaward_carve_moves >= 1);
        EXPECT_TRUE(sim.seaward_cam_steps >= 1);
        EXPECT_TRUE(sim.max_shore_dist_px <= 165.0);
        EXPECT_TRUE(sim.min_shore_dist_px >= 34.0);
    }
}

PETIT_TEST(v10_sp02_sprint_mode_tristate_contract_and_behavior) {
    // SP-02 跨端三态「跑步设置」契约与运行时行为单测：
    // Part A：smart / always / off（含大小写不敏感）解析、非法类型/未知枚举硬拒、缺省回退向后兼容、16 键 semanticHash 零漂移；
    // Part B：运行期三态行为验证（off=0 疾跑点击；smart=直道开跑 + 急弯退跑控速 + 回正复跑；always=全段持续疾跑）。
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::exists(preset_720));

    // ---- Part A: 解析、严格校验与 16 键黄金哈希零漂移 ----
    {
        const auto v_legacy_true = parse_and_validate_patrol_fishing_config(
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_TRUE(v_legacy_true.ok);
        EXPECT_EQ(static_cast<int>(v_legacy_true.config.effective_sprint_mode()),
                  static_cast<int>(PatrolSprintMode::Always));
        EXPECT_TRUE(v_legacy_true.config.effective_continuous_sprint());

        const auto v_legacy_false = parse_and_validate_patrol_fishing_config(
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_TRUE(v_legacy_false.ok);
        EXPECT_EQ(static_cast<int>(v_legacy_false.config.effective_sprint_mode()),
                  static_cast<int>(PatrolSprintMode::Off));
        EXPECT_FALSE(v_legacy_false.config.effective_continuous_sprint());

        const auto v_smart = parse_and_validate_patrol_fishing_config(
            R"({"patrol_only":true,"use_map":false,"sprint_mode":"SMART","continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_TRUE(v_smart.ok);
        EXPECT_EQ(static_cast<int>(v_smart.config.effective_sprint_mode()),
                  static_cast<int>(PatrolSprintMode::Smart));
        EXPECT_TRUE(v_smart.config.effective_smart_sprint());
        EXPECT_TRUE(v_smart.config.effective_continuous_sprint());
        // 16 键 semanticHash 必须与老 continuous_sprint=true 完全一致（零漂移）！
        EXPECT_EQ(v_smart.semantic_hash, v_legacy_true.semantic_hash);

        const auto v_always = parse_and_validate_patrol_fishing_config(
            R"({"patrol_only":true,"use_map":false,"sprint_mode":"Always","continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_TRUE(v_always.ok);
        EXPECT_EQ(static_cast<int>(v_always.config.effective_sprint_mode()),
                  static_cast<int>(PatrolSprintMode::Always));
        EXPECT_TRUE(v_always.config.effective_continuous_sprint());
        EXPECT_EQ(v_always.semantic_hash, v_legacy_true.semantic_hash);

        const auto v_off = parse_and_validate_patrol_fishing_config(
            R"({"patrol_only":true,"use_map":false,"sprint_mode":"Off","continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_TRUE(v_off.ok);
        EXPECT_EQ(static_cast<int>(v_off.config.effective_sprint_mode()),
                  static_cast<int>(PatrolSprintMode::Off));
        EXPECT_FALSE(v_off.config.effective_continuous_sprint());
        EXPECT_EQ(v_off.semantic_hash, v_legacy_false.semantic_hash);

        const auto v_bad_type = parse_and_validate_patrol_fishing_config(R"({"sprint_mode":123})");
        EXPECT_FALSE(v_bad_type.ok);
        EXPECT_EQ(v_bad_type.reject_code, "CONFIG_TYPE_MISMATCH");

        const auto v_bad_enum = parse_and_validate_patrol_fishing_config(R"({"sprint_mode":"turbo"})");
        EXPECT_FALSE(v_bad_enum.ok);
        EXPECT_EQ(v_bad_enum.reject_code, "CONFIG_INVALID_ENUM");
    }

    // ---- Part B: 三态巡逻实跑行为验证 ----
    auto make_scene_frame = [](double shore_dist_px, double bend_slope, int frame_idx,
                               const CoordMapper& mapper, bool sprinting_glow) {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            const double ahead_frac = std::max(0.0, (380.0 - static_cast<double>(y)) / 300.0);
            const double edge_x = 640.0 + shore_dist_px + bend_slope * ahead_frac * ahead_frac;
            for (int x = 0; x < 1280; ++x) {
                if (static_cast<double>(x) >= edge_x) {
                    row[x * 3 + 0] = 204; row[x * 3 + 1] = 132; row[x * 3 + 2] = 22;
                } else {
                    row[x * 3 + 0] = 152; row[x * 3 + 1] = 186; row[x * 3 + 2] = 212;
                }
            }
        }
        const int dy_scroll = frame_idx * 20;
        for (int i = 0; i < 16; ++i) {
            const int raw_y = i * 44 + dy_scroll;
            const int wrap_id = raw_y / 560;
            const int mx = 210 + ((i * 89 + wrap_id * 43) % 410);
            const int my = 70 + (raw_y % 560);
            const int mw = 28 + ((i + wrap_id) % 4) * 7;
            const int mh = 22 + (((i + wrap_id) * 3) % 4) * 6;
            const int lum = 108 + ((i + wrap_id) * 13) % 52;
            // 中性浅灰贝壳/鹅卵石地标（绝不撞暖棕木码头色域）
            img.fill_rect_bgr({mx, my, mw, mh},
                              static_cast<std::uint8_t>(lum + 4),
                              static_cast<std::uint8_t>(lum),
                              static_cast<std::uint8_t>(lum - 4));
            img.fill_rect_bgr({mx + 5, my + 4, mw / 3, mh / 3}, 76, 74, 72);
        }
        draw_sprint_button_overlay(img, mapper.point("sprint_button"), mapper.scale(), sprinting_glow);
        return img;
    };

    auto run_sprint_scenario = [&](std::string_view json_cfg, bool inject_bend_phase) {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct Sim {
            int frames = 0;
            bool sprint_glow = false;
            int total_sprint_taps = 0;
            int phase = 1; // 1=straight, 2=bend, 3=resume straight
            int bend_start_frame = -1;
            int bend_end_frame = -1;
            int phase1_taps = 0;
            int phase2_bend_taps = 0;
            int phase3_resume_taps = 0;
            int phase2_move_releases = 0;
            bool inject_bend = false;
        } sim;
        sim.inject_bend = inject_bend_phase;

        const Point sp = mapper.point("sprint_button");
        struct Backend final : public ITouchBackend {
            Backend(Sim& s, Point sp_pt) : sim_(s), sp_(sp_pt) {}
            bool click(int x, int y, int, int) override {
                on_tap(x, y);
                return true;
            }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int ct, int x, int y, int) override {
                if (ct != VirtualJoystick::kMoveContact) on_tap(x, y);
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int ct) override {
                if (ct == VirtualJoystick::kMoveContact) {
                    if (sim_.phase == 2) {
                        ++sim_.phase2_move_releases;
                    }
                    sim_.sprint_glow = false;
                }
                return true;
            }
            void on_tap(int x, int y) {
                if (std::hypot(static_cast<double>(x - sp_.x), static_cast<double>(y - sp_.y)) <= 60.0) {
                    ++sim_.total_sprint_taps;
                    sim_.sprint_glow = true;
                    if (sim_.phase == 1) {
                        ++sim_.phase1_taps;
                        if (sim_.inject_bend && sim_.bend_start_frame < 0) {
                            sim_.bend_start_frame = sim_.frames + 2;
                            sim_.bend_end_frame = sim_.frames + 8;
                        }
                    } else if (sim_.phase == 2) {
                        ++sim_.phase2_bend_taps;
                    } else {
                        ++sim_.phase3_resume_taps;
                    }
                }
            }
            Sim& sim_;
            Point sp_;
        } backend(sim, sp);

        struct Frames final : public IFrameSource {
            Frames(Sim& s, const CoordMapper& m,
                   std::function<Image(double, double, int, const CoordMapper&, bool)> render_fn)
                : sim_(s), mapper_(m), render_(std::move(render_fn)) {}
            Result<Image> capture() override {
                ++sim_.frames;
                if (sim_.inject_bend && sim_.bend_start_frame > 0) {
                    if (sim_.frames >= sim_.bend_start_frame && sim_.frames <= sim_.bend_end_frame) {
                        sim_.phase = 2;
                    } else if (sim_.frames > sim_.bend_end_frame) {
                        sim_.phase = 3;
                    }
                }
                const bool in_bend = (sim_.phase == 2);
                const double dist = in_bend ? 136.0 : 78.0;
                const double bend = in_bend ? 76.0 : 0.0;
                return Result<Image>::success(render_(dist, bend, sim_.frames, mapper_, sim_.sprint_glow));
            }
            Sim& sim_;
            const CoordMapper& mapper_;
            std::function<Image(double, double, int, const CoordMapper&, bool)> render_;
        } frames(sim, mapper, make_scene_frame);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.is_stopping = [&]() {
            if (sim.frames >= 70) return true;
            if (!sim.inject_bend) return sim.frames >= 36;
            return sim.phase == 3 && (sim.phase3_resume_taps >= 1 || sim.frames >= sim.bend_end_frame + 26);
        };
        const auto res = run_coastal_fishing_from_json(ctx, json_cfg);
        return std::make_pair(res, sim);
    };

    // 1) sprint_mode = "off" -> 全程步行，0 次疾跑点击
    {
        const auto [res, sim] = run_sprint_scenario(
            R"({"patrol_only":true,"use_map":false,"sprint_mode":"off","use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})",
            false);
        EXPECT_EQ(res.turnarounds, 0);
        EXPECT_EQ(sim.total_sprint_taps, 0);
    }

    // 2) sprint_mode = "smart" -> 直道自动开跑 + 中急弯主动松杆退跑且禁补点 + 回正直道无缝复跑
    {
        const auto [res, sim] = run_sprint_scenario(
            R"({"patrol_only":true,"use_map":false,"sprint_mode":"smart","use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})",
            true);
        EXPECT_EQ(res.turnarounds, 0);
        EXPECT_TRUE(sim.phase1_taps >= 1);
        EXPECT_TRUE(sim.phase2_move_releases >= 1);
        EXPECT_EQ(sim.phase2_bend_taps, 0);
        EXPECT_TRUE(sim.phase3_resume_taps >= 1);
    }

    // 3) sprint_mode = "always" -> 同弯道场景对比：直道开跑且入中急弯持续维持疾跑（0 主动退跑）
    {
        const auto [res, sim] = run_sprint_scenario(
            R"({"patrol_only":true,"use_map":false,"sprint_mode":"always","use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})",
            true);
        EXPECT_EQ(res.turnarounds, 0);
        EXPECT_TRUE(sim.phase1_taps >= 1);
        EXPECT_EQ(sim.phase2_move_releases, 0);
    }
}

// 34. R11 根因 1 纯合成回归（L/R 严格对称）：
//     海葵连通浅滩中 raw_ocean_dist_px≈180px、guard_ocean_dist_px≈44px (on_tidal_flat=true) 时：
//     - CoastalContourTracker::step_from_scene 与主巡海闭环严格禁止向海侧压弯 (should_converge_seaward=false)；
//     - 左摇杆绝不偏向海侧 10-11 点方向（seaward_deg <= 0°），保持沿海岸切线直行或微向陆保通，且 L/R 严格镜像对称。
PETIT_TEST(v10_r11_tidal_flat_gdist_44_blocks_seaward_carve_lr) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::exists(preset_720));
    CoordMapper mapper(1280, 720);
    EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

    auto make_tidal_flat_frame = [](OceanSide side, double deep_dist_px, double bend_slope, int frame_idx) {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            const double ahead_frac = std::max(0.0, (380.0 - static_cast<double>(y)) / 300.0);
            const double bend_px = bend_slope * ahead_frac * ahead_frac;
            const double deep_edge = (side == OceanSide::Left)
                                         ? (640.0 - deep_dist_px - bend_px)
                                         : (640.0 + deep_dist_px + bend_px);
            // 紧邻深海的浅青水带延伸至距玩家 44px（真实 gdist≈44px），脚下覆盖连通翠绿海葵浅滩（on_tidal_flat=true 且不踩深水）。
            const double aqua_edge = (side == OceanSide::Left) ? (640.0 - 44.0) : (640.0 + 44.0);
            const double flat_far_edge = (side == OceanSide::Left) ? 940.0 : 340.0;
            for (int x = 0; x < 1280; ++x) {
                const bool is_deep = (side == OceanSide::Left) ? (static_cast<double>(x) < deep_edge)
                                                               : (static_cast<double>(x) >= deep_edge);
                const bool is_aqua = (side == OceanSide::Left)
                                         ? (!is_deep && static_cast<double>(x) < aqua_edge)
                                         : (!is_deep && static_cast<double>(x) >= aqua_edge);
                const bool is_flat = (side == OceanSide::Left)
                                         ? (!is_deep && !is_aqua && static_cast<double>(x) < flat_far_edge)
                                         : (!is_deep && !is_aqua && static_cast<double>(x) >= flat_far_edge);
                if (is_deep) {
                    row[x * 3 + 0] = 192; row[x * 3 + 1] = 124; row[x * 3 + 2] = 20; // 深蓝海面
                } else if (is_aqua) {
                    row[x * 3 + 0] = 112; row[x * 3 + 1] = 178; row[x * 3 + 2] = 62; // 连通冷翡翠浅水带（不并入深海，gdist≈44px）
                } else if (is_flat) {
                    row[x * 3 + 0] = 74;  row[x * 3 + 1] = 170; row[x * 3 + 2] = 84; // 连通翠绿海葵浅滩主体
                } else {
                    row[x * 3 + 0] = 148; row[x * 3 + 1] = 186; row[x * 3 + 2] = 214; // 远侧暖沙滩
                }
            }
        }
        // 在中景浅滩及外侧沙滩绘制非周期滚动鹅卵石/贝壳地标（覆盖中心陆地里程计观测带，避免纯色浅滩误判静止）。
        const int dy_scroll = frame_idx * 24;
        const int land_x0 = (side == OceanSide::Left) ? 660 : 320;
        for (int i = 0; i < 16; ++i) {
            const int raw_y = i * 42 + dy_scroll;
            const int wrap_id = raw_y / 540;
            const int mx = land_x0 + ((i * 67 + wrap_id * 31) % 300);
            const int my = 70 + (raw_y % 540);
            const int lum = 112 + ((i + wrap_id) * 11) % 44;
            img.fill_rect_bgr({mx, my, 26, 20},
                              static_cast<std::uint8_t>(lum + 4),
                              static_cast<std::uint8_t>(lum),
                              static_cast<std::uint8_t>(lum - 4));
            img.fill_rect_bgr({mx + 6, my + 5, 10, 8}, 64, 62, 60);
        }
        return img;
    };

    double mean_sea_deg_l = 0.0;
    double mean_sea_deg_r = 0.0;

    for (const OceanSide side : {OceanSide::Left, OceanSide::Right}) {
        // 1) 静态场景直测：on_tidal_flat=true、raw≈180px 且 gdist≈44px 时 tracker 严禁向海收敛。
        const Image probe_img = make_tidal_flat_frame(side, 180.0, 48.0, 0);
        const CoastalSceneSegment sc = segment_coastal_scene(probe_img.view(), nullptr, &mapper, false);
        EXPECT_TRUE(sc.on_tidal_flat);
        petit::coastal::CoastalContourTracker trk(petit::coastal::PatrolTrackerConfig::tight_shore());
        trk.reset(side);
        const auto dec = trk.step_from_scene(sc, {}, {}, &mapper);
        EXPECT_FALSE(dec.ocean_lost);
        EXPECT_TRUE(dec.plan_2d.has_value());
        EXPECT_TRUE(dec.plan_2d->player_ocean_dist_px >= 140.0);
        EXPECT_FALSE(dec.should_converge_seaward);
        constexpr double kFwd = -VirtualJoystick::kPi * 0.5;
        const double rec_sea_rad = (side == OceanSide::Left)
                                       ? (kFwd - dec.recommended_move_angle_rad)
                                       : (dec.recommended_move_angle_rad - kFwd);
        EXPECT_TRUE(rec_sea_rad <= 1e-6);

        // 2) 全闭环巡海回放（L/R 均实测左摇杆绝对不向海侧偏转，保持直行或微陆保通且 0 掉头）。
        RecordingClock clock;
        struct Sim {
            int frames = 0;
            int samples = 0;
            int seaward_violations = 0;
            double max_sea_deg = -999.0;
            double sum_sea_deg = 0.0;
        } sim;

        const Point jc = mapper.point("joystick_center");
        struct Backend final : public ITouchBackend {
            Backend(Sim& s, Point jc_pt, OceanSide sd) : sim_(s), jc_(jc_pt), side_(sd) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int ct, int x, int y, int) override {
                if (ct == VirtualJoystick::kMoveContact) {
                    const double dx = static_cast<double>(x - jc_.x);
                    const double dy = static_cast<double>(y - jc_.y);
                    if (std::hypot(dx, dy) >= 20.0) {
                        const double ang = std::atan2(dy, dx);
                        constexpr double kFwdA = -VirtualJoystick::kPi * 0.5;
                        double sr = (side_ == OceanSide::Left) ? (kFwdA - ang) : (ang - kFwdA);
                        while (sr > VirtualJoystick::kPi) sr -= 2.0 * VirtualJoystick::kPi;
                        while (sr < -VirtualJoystick::kPi) sr += 2.0 * VirtualJoystick::kPi;
                        const double sd = sr * 180.0 / VirtualJoystick::kPi;
                        sim_.max_sea_deg = std::max(sim_.max_sea_deg, sd);
                        sim_.sum_sea_deg += sd;
                        ++sim_.samples;
                        if (sd > 0.5) ++sim_.seaward_violations;
                    }
                }
                return true;
            }
            bool touch_up(int) override { return true; }
            Sim& sim_;
            Point jc_;
            OceanSide side_;
        } backend(sim, jc, side);

        struct Frames final : public IFrameSource {
            Frames(Sim& s, OceanSide sd, std::function<Image(OceanSide, double, double, int)> fn)
                : sim_(s), side_(sd), fn_(std::move(fn)) {}
            Result<Image> capture() override {
                const int idx = sim_.frames++;
                return Result<Image>::success(fn_(side_, 180.0, 48.0, idx));
            }
            Sim& sim_;
            OceanSide side_;
            std::function<Image(OceanSide, double, double, int)> fn_;
        } frames(sim, side, make_tidal_flat_frame);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.is_stopping = [&]() { return sim.frames >= 16; };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"sprint_mode":"smart","use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.turnarounds, 0);
        EXPECT_TRUE(sim.samples >= 6);
        EXPECT_EQ(sim.seaward_violations, 0);
        EXPECT_TRUE(sim.max_sea_deg <= 0.5);
        const double mean_deg = sim.sum_sea_deg / static_cast<double>(sim.samples);
        EXPECT_TRUE(mean_deg >= -9.0 && mean_deg <= 0.5);
        if (side == OceanSide::Left) mean_sea_deg_l = mean_deg;
        else mean_sea_deg_r = mean_deg;
    }
    // L/R 严格对称校验：左右海面镜像下的平均保通偏角误差 <= 1.0°。
    EXPECT_NEAR(mean_sea_deg_l, mean_sea_deg_r, 1.0);
}

// 35. R11 根因 2 纯合成回归：
//     Smart 疾跑在浅滩畅通段 (dist≈150px, gdist≈46px) 正常开跑并稳定维持；
//     步行态下遇急弯/大偏岸绝不徒劳调用 release_move 刷高摇杆代次；
//     真疾跑态下遇真急弯/大偏岸退跑遵循 >=2.5s 冷却滞回，且 release_move -> 下次 touch_down 间隔严格 >=55ms。
PETIT_TEST(v10_r11_smart_sprint_no_walking_release_churn_and_dwell_55ms) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::exists(preset_720));
    CoordMapper mapper(1280, 720);
    EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

    auto make_frame = [&](bool tidal_mode, double shore_dist_px, double bend_slope, int frame_idx, bool sprint_glow) {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            const double ahead_frac = std::max(0.0, (380.0 - static_cast<double>(y)) / 300.0);
            const double edge_x = 640.0 + shore_dist_px + bend_slope * ahead_frac * ahead_frac;
            for (int x = 0; x < 1280; ++x) {
                if (static_cast<double>(x) >= edge_x) {
                    row[x * 3 + 0] = 192; row[x * 3 + 1] = 124; row[x * 3 + 2] = 20; // 深海蓝
                } else if (tidal_mode && x >= 686) {
                    row[x * 3 + 0] = 112; row[x * 3 + 1] = 178; row[x * 3 + 2] = 62; // 连通冷翡翠浅水带（距玩家 46px）
                } else if (tidal_mode && x >= 340) {
                    row[x * 3 + 0] = 74;  row[x * 3 + 1] = 170; row[x * 3 + 2] = 84; // 连通翠绿海葵浅滩主体
                } else {
                    row[x * 3 + 0] = 152; row[x * 3 + 1] = 186; row[x * 3 + 2] = 212; // 暖沙滩
                }
            }
        }
        const int dy_scroll = frame_idx * 22;
        for (int i = 0; i < 16; ++i) {
            const int raw_y = i * 42 + dy_scroll;
            const int wrap_id = raw_y / 540;
            const int mx = 260 + ((i * 71 + wrap_id * 37) % 340);
            const int my = 70 + (raw_y % 540);
            const int lum = 112 + ((i + wrap_id) * 13) % 48;
            img.fill_rect_bgr({mx, my, 26, 20},
                              static_cast<std::uint8_t>(lum + 4),
                              static_cast<std::uint8_t>(lum),
                              static_cast<std::uint8_t>(lum - 4));
            img.fill_rect_bgr({mx + 6, my + 5, 10, 8}, 64, 62, 60);
        }
        draw_sprint_button_overlay(img, mapper.point("sprint_button"), mapper.scale(), sprint_glow);
        return img;
    };

    // 子测 A：海葵浅滩畅通段 (dist≈150px, gdist≈46px) -> Smart 正常放行开启疾跑且持续稳定 0 误松杆。
    {
        RecordingClock clock;
        struct Sim {
            int frames = 0;
            bool sprint_glow = false;
            int sprint_taps = 0;
            int move_downs = 0;
            int move_ups_during_cruise = 0;
        } sim;

        const Point sp = mapper.point("sprint_button");
        struct Backend final : public ITouchBackend {
            Backend(Sim& s, Point sp_pt) : sim_(s), sp_(sp_pt) {}
            bool click(int x, int y, int, int) override { on_tap(x, y); return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int ct, int x, int y, int) override {
                if (ct == VirtualJoystick::kMoveContact) ++sim_.move_downs;
                else on_tap(x, y);
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int ct) override {
                if (ct == VirtualJoystick::kMoveContact) {
                    if (sim_.frames >= 3 && sim_.frames < 22) ++sim_.move_ups_during_cruise;
                    sim_.sprint_glow = false;
                }
                return true;
            }
            void on_tap(int x, int y) {
                if (std::hypot(static_cast<double>(x - sp_.x), static_cast<double>(y - sp_.y)) <= 60.0) {
                    ++sim_.sprint_taps;
                    sim_.sprint_glow = true;
                }
            }
            Sim& sim_;
            Point sp_;
        } backend(sim, sp);

        struct Frames final : public IFrameSource {
            Frames(Sim& s, RecordingClock& c, std::function<Image(bool, double, double, int, bool)> fn)
                : sim_(s), clock_(c), fn_(std::move(fn)) {}
            Result<Image> capture() override {
                const int idx = sim_.frames++;
                clock_.advance(0.14);
                return Result<Image>::success(fn_(true, 150.0, 0.0, idx, sim_.sprint_glow));
            }
            Sim& sim_;
            RecordingClock& clock_;
            std::function<Image(bool, double, double, int, bool)> fn_;
        } frames(sim, clock, make_frame);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames; ctx.touch = &touch; ctx.clock = &clock;
        ctx.mapper = &mapper; ctx.hud_probe = &hud;
        ctx.is_stopping = [&]() { return sim.frames >= 22; };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"sprint_mode":"smart","use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.turnarounds, 0);
        EXPECT_TRUE(sim.sprint_taps >= 1);
        EXPECT_EQ(sim.move_ups_during_cruise, 0);
        EXPECT_TRUE(sim.move_downs <= 2);
    }

    // 子测 B：步行态（无黄光）遇大偏岸/弯道 -> 0 次徒劳 release_move 重建摇杆！
    {
        RecordingClock clock;
        struct Sim {
            int frames = 0;
            int move_downs = 0;
            int cruise_ups = 0;
        } sim;

        struct Backend final : public ITouchBackend {
            explicit Backend(Sim& s) : sim_(s) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int ct, int, int, int) override {
                if (ct == VirtualJoystick::kMoveContact) ++sim_.move_downs;
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int ct) override {
                if (ct == VirtualJoystick::kMoveContact && sim_.frames >= 2 && sim_.frames < 18) {
                    ++sim_.cruise_ups;
                }
                return true;
            }
            Sim& sim_;
        } backend(sim);

        struct Frames final : public IFrameSource {
            Frames(Sim& s, std::function<Image(bool, double, double, int, bool)> fn)
                : sim_(s), fn_(std::move(fn)) {}
            Result<Image> capture() override {
                const int idx = sim_.frames++;
                // 全程保持 sprint_glow=false（步行态），进入 165px 偏岸中弯，验证绝不为“退跑”而松杆重建！
                const double dist = (idx >= 4) ? 165.0 : 80.0;
                const double bend = (idx >= 4) ? 95.0 : 0.0;
                return Result<Image>::success(fn_(false, dist, bend, idx, false));
            }
            Sim& sim_;
            std::function<Image(bool, double, double, int, bool)> fn_;
        } frames(sim, make_frame);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames; ctx.touch = &touch; ctx.clock = &clock;
        ctx.mapper = &mapper; ctx.hud_probe = &hud;
        ctx.is_stopping = [&]() { return sim.frames >= 18; };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"sprint_mode":"smart","use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.turnarounds, 0);
        EXPECT_EQ(sim.cruise_ups, 0);
        EXPECT_EQ(sim.move_downs, 1);
    }

    // 子测 C：真疾跑态遇真偏岸急弯退跑 -> 验证 release_move -> 下次 touch_down 间隔 >=55ms，且遵循 >=2.5s 冷却滞回！
    {
        RecordingClock clock;
        struct Sim {
            int frames = 0;
            bool force_sprint_glow = false;
            int slowdown_releases = 0;
            double last_up_s = -1e9;
            double min_repress_gap_ms = 1e9;
            std::vector<double> release_times;
        } sim;

        const Point sp = mapper.point("sprint_button");
        struct Backend final : public ITouchBackend {
            Backend(Sim& s, RecordingClock& c, Point sp_pt) : sim_(s), clock_(c), sp_(sp_pt) {}
            bool click(int x, int y, int, int) override { on_tap(x, y); return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int ct, int x, int y, int) override {
                if (ct == VirtualJoystick::kMoveContact) {
                    if (sim_.last_up_s > 0.0) {
                        const double gap_ms = (clock_.now_s() - sim_.last_up_s) * 1000.0;
                        sim_.min_repress_gap_ms = std::min(sim_.min_repress_gap_ms, gap_ms);
                    }
                } else {
                    on_tap(x, y);
                }
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int ct) override {
                if (ct == VirtualJoystick::kMoveContact && sim_.frames >= 4 && sim_.frames < 36) {
                    ++sim_.slowdown_releases;
                    sim_.last_up_s = clock_.now_s();
                    sim_.release_times.push_back(sim_.last_up_s);
                }
                return true;
            }
            void on_tap(int x, int y) {
                if (std::hypot(static_cast<double>(x - sp_.x), static_cast<double>(y - sp_.y)) <= 60.0) {
                    sim_.force_sprint_glow = true;
                }
            }
            Sim& sim_;
            RecordingClock& clock_;
            Point sp_;
        } backend(sim, clock, sp);

        struct Frames final : public IFrameSource {
            Frames(Sim& s, RecordingClock& c, std::function<Image(bool, double, double, int, bool)> fn)
                : sim_(s), clock_(c), fn_(std::move(fn)) {}
            Result<Image> capture() override {
                const int idx = sim_.frames++;
                clock_.advance(0.15);
                // 第 10 帧起持续 160px 直岸偏离（不触发 force_pivot，专测 smart_need_slowdown）并保持 sprint_glow=true：
                // 两次 smart_need_slowdown 退跑间距必须 >=2.45s，且每次松杆重按物理间隔 >=55ms！
                const bool off_shore = (idx >= 10);
                const double dist = off_shore ? 160.0 : 78.0;
                const double bend = 0.0;
                return Result<Image>::success(fn_(false, dist, bend, idx, sim_.force_sprint_glow));
            }
            Sim& sim_;
            RecordingClock& clock_;
            std::function<Image(bool, double, double, int, bool)> fn_;
        } frames(sim, clock, make_frame);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames; ctx.touch = &touch; ctx.clock = &clock;
        ctx.mapper = &mapper; ctx.hud_probe = &hud;
        ctx.is_stopping = [&]() { return sim.frames >= 36; };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"sprint_mode":"smart","use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.turnarounds, 0);
        EXPECT_TRUE(sim.slowdown_releases >= 1);
        EXPECT_TRUE(sim.min_repress_gap_ms >= 55.0);
        for (std::size_t i = 1; i < sim.release_times.size(); ++i) {
            EXPECT_TRUE((sim.release_times[i] - sim.release_times[i - 1]) >= 2.45);
        }
    }
}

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
            EXPECT_TRUE(sim.reported_yaw_px >= 1600 && sim.reported_yaw_px <= 2020);
            EXPECT_TRUE(std::abs(sim.stepped_net_dx) >= 1600.0 && std::abs(sim.stepped_net_dx) <= 2050.0);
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
PETIT_TEST(v10_r13_pier_phase2_no_reverse_deck_reject_and_ramp_uturn_guard) {
    CoordMapper mapper(1280, 720);
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    if (std::filesystem::is_regular_file(preset_720)) {
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());
    }

    auto flip_img_h = [](const ImageView& src) {
        Image out(src.width(), src.height(), src.channels(), 0);
        for (int y = 0; y < src.height(); ++y) {
            const std::uint8_t* sr = src.row(y);
            std::uint8_t* dr = out.row(y);
            for (int x = 0; x < src.width(); ++x) {
                const int rx = src.width() - 1 - x;
                for (int c = 0; c < src.channels(); ++c) {
                    dr[rx * src.channels() + c] = sr[x * src.channels() + c];
                }
            }
        }
        return out;
    };

    auto make_dawn_lavender_sand_320 = []() {
        Image img(320, 180, PixelFormat::BGR24, 0);
        for (int y = 0; y < 180; ++y) {
            std::uint8_t* row = img.row(y);
            const double t = static_cast<double>(y) / 179.0;
            const std::uint8_t b = static_cast<std::uint8_t>(std::lround(174.0 - 18.0 * t));
            const std::uint8_t g = static_cast<std::uint8_t>(std::lround(154.0 - 16.0 * t));
            const std::uint8_t r = static_cast<std::uint8_t>(std::lround(162.0 - 16.0 * t));
            for (int x = 0; x < 320; ++x) {
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = r;
            }
        }
        return img;
    };

    // ---- (a1) 白盒双侧对称验证：t0187s 等价屏底桥尾（pier_top_y>=400, total_px>=3500, !pier_sf）+ 白浪扩展 + 开阔沙滩交回 ----
    {
        Image bgr_r = make_dawn_lavender_sand_320();
        // 右上清晰深海 + 紧贴海面的高亮近岸白浪带（验证 total_px>=3500 时 extend_ocean_with_surf 正常生效）。
        bgr_r.fill_rect_bgr({258, 0, 62, 118}, 195, 122, 22);
        bgr_r.fill_rect_bgr({236, 0, 22, 118}, 228, 226, 222);
        // 屏底右后方木码头残尾（y∈[116,170] -> 720p y∈[464,680]，不在脚前也不在侧前）。
        bgr_r.fill_rect_bgr({224, 116, 86, 54}, 52, 102, 162);

        Image oc_mask_r(320, 180, PixelFormat::Gray8, 0);
        Image pier_mask_r(320, 180, PixelFormat::Gray8, 0);
        for (int y = 0; y < 118; ++y) {
            for (int x = 258; x < 320; ++x) oc_mask_r.row(y)[x] = 255;
        }
        for (int y = 116; y < 170; ++y) {
            for (int x = 224; x < 310; ++x) pier_mask_r.row(y)[x] = 255;
        }

        const Image bgr_l = flip_img_h(bgr_r.view());
        const Image oc_mask_l = flip_img_h(oc_mask_r.view());
        const Image pier_mask_l = flip_img_h(pier_mask_r.view());

        const std::array<std::tuple<OceanSide, const Image*, const Image*, const Image*>, 2> sides{{
            {OceanSide::Right, &bgr_r, &oc_mask_r, &pier_mask_r},
            {OceanSide::Left, &bgr_l, &oc_mask_l, &pier_mask_l},
        }};
        for (const auto& [side, bgr_p, oc_p, pm_p] : sides) {
            const PierObstacleState p_st = analyze_pier_obstacle(pm_p->view());
            const bool pier_sf = is_pier_in_side_front(p_st);
            EXPECT_TRUE(p_st.total_px >= 3500);
            EXPECT_TRUE(p_st.pier_top_y_720.has_value() && *p_st.pier_top_y_720 >= 400.0);
            EXPECT_FALSE(pier_sf);
            EXPECT_FALSE(p_st.in_no_go_zone);
            EXPECT_EQ(p_st.near_feet_px, 0);
            EXPECT_TRUE(pier_phase2_allow_surf_extension(p_st, pier_sf));

            const Image ext = extend_ocean_with_surf(bgr_p->view(), oc_p->view(), pm_p->view());
            EXPECT_FALSE(ext.empty());
            const CoastlineAnalysis ca_raw = analyze_coastline(oc_p->view(), side, 115.0);
            const CoastlineAnalysis ca_ext = analyze_coastline(ext.view(), side, 115.0);
            EXPECT_TRUE(ca_ext.ocean_ratio > ca_raw.ocean_ratio);
            EXPECT_TRUE(ca_ext.ocean_ratio >= 0.075);

            const CoastalSceneSegment sc = segment_coastal_scene(bgr_p->view(), nullptr, &mapper, false);
            EXPECT_TRUE(sc.beach_sand_ratio >= 0.30);
            EXPECT_TRUE(pier_phase2_should_handoff(
                ca_ext, side, p_st, pier_sf, ca_raw.ocean_ratio, ca_raw.ocean_ratio, sc.beach_sand_ratio));
            EXPECT_TRUE(pier_phase2_should_handoff_on_exit(
                p_st, pier_sf, ca_ext.ocean_ratio, ca_raw.ocean_ratio, ca_raw.ocean_ratio));
            EXPECT_TRUE(is_pier_clear_for_inland_bypass_success(p_st));
            EXPECT_FALSE(is_pier_guarded_walk_blocked(p_st));
        }
    }

    // ---- (a2) 闭环主循环双侧回归：t0187s 平滑淡紫灰沙滩 + 屏底桥尾 -> Phase 2 零倒车退回坡道、直接干净交回巡海 ----
    for (const OceanSide side : {OceanSide::Right, OceanSide::Left}) {
        struct Phase2Sim {
            int frames = 0;
            bool in_bypass = false;
            bool entered_phase2_scene = false;
            int bypass_frames = 0;
            bool saw_handoff_log = false;
            bool saw_deep_inland_log = false;
            int back_seaward_moves_in_phase2 = 0;
        } sim;

        RecordingClock clock;
        const Point joy_center = mapper.point("joystick_center");
        const double outer_r = VirtualJoystick::kDefaultRadius720;
        const double seaward_sign = (side == OceanSide::Right) ? 1.0 : -1.0;

        class Phase2Touch final : public ITouchBackend {
        public:
            Phase2Touch(Phase2Sim& s, Point jc, double r, double sea_s)
                : sim_(s), jc_(jc), r_(r), sea_s_(sea_s) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int ct, int x, int y, int) override {
                if (ct == VirtualJoystick::kMoveContact) check_vec(x, y);
                return true;
            }
            bool touch_move(int ct, int x, int y, int) override {
                if (ct == VirtualJoystick::kMoveContact) check_vec(x, y);
                return true;
            }
            bool touch_up(int) override { return true; }

        private:
            void check_vec(int x, int y) {
                if (!sim_.entered_phase2_scene) return;
                const double dx = static_cast<double>(x - jc_.x);
                const double dy = static_cast<double>(y - jc_.y);
                const double d = std::hypot(dx, dy);
                if (d < r_ * 0.25) return;
                const double dx_n = dx / d;
                const double dy_n = dy / d;
                // back_seaward_angle 在屏幕上对应 dy > 0（后退）且 dx 与海侧同号。
                if (dy_n > 0.35 && (dx_n * sea_s_) > 0.35) {
                    ++sim_.back_seaward_moves_in_phase2;
                }
            }
            Phase2Sim& sim_;
            Point jc_;
            double r_;
            double sea_s_;
        } backend(sim, joy_center, outer_r, seaward_sign);

        class Phase2Frames final : public IFrameSource {
        public:
            Phase2Frames(OceanSide s, Phase2Sim& st, std::function<Image()> make_sand,
                         std::function<Image(const ImageView&)> flip_fn)
                : side_(s), sim_(st), make_sand_(std::move(make_sand)), flip_(std::move(flip_fn)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                Image img = make_sand_();
                if (!sim_.in_bypass) {
                    // 入口先给 2 帧清晰海面 + 前方横亘木码头，稳定锁定海侧并进入 bypass_pier_obstacle。
                    img.fill_rect_bgr({210, 0, 110, 180}, 195, 122, 20);
                    if (f >= 2) {
                        img.fill_rect_bgr({115, 22, 130, 56}, 52, 102, 162);
                    }
                } else {
                    const int bf = sim_.bypass_frames++;
                    if (bf < 4) {
                        // Phase 1 前 4 拍：滚动画布累计真实 inland_moved_s >= 0.40s，且码头在侧前逐步逼近清空。
                        const int shift = (bf * 9) % 24;
                        for (int y = 0; y < 180; y += 16) {
                            if (((y + shift) / 16) % 2 == 0) {
                                img.fill_rect_bgr({0, y, 220, 8}, 168, 152, 156);
                            }
                        }
                        img.fill_rect_bgr({225, 0, 95, 180}, 195, 122, 20);
                        img.fill_rect_bgr({150, 28, 110, 52}, 52, 102, 162);
                    } else {
                        // Phase 2（t0187s 等价场景）：完全静态的平滑淡紫灰沙滩（帧差 MAD ≈ 0）+
                        // 右上远角清晰海面（oc≈0.068，偏内陆 err>300px）+ 右下角后方木码头残尾（total_px>=3500, top_y>=460, !pier_sf）。
                        sim_.entered_phase2_scene = true;
                        img.fill_rect_bgr({268, 0, 52, 122}, 195, 122, 20);
                        img.fill_rect_bgr({235, 118, 75, 48}, 52, 102, 162);
                    }
                }
                if (side_ == OceanSide::Left) {
                    img = flip_(img.view());
                }
                return Result<Image>::success(std::move(img));
            }

        private:
            OceanSide side_;
            Phase2Sim& sim_;
            std::function<Image()> make_sand_;
            std::function<Image(const ImageView&)> flip_;
        } frames(side, sim, make_dawn_lavender_sand_320, flip_img_h);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view line) {
            if (line.find("启动斜前绕码头状态机") != std::string_view::npos) {
                sim.in_bypass = true;
            }
            if (line.find("交回巡海") != std::string_view::npos ||
                line.find("交回主巡海") != std::string_view::npos) {
                sim.saw_handoff_log = true;
            }
            if (line.find("改走受限深内陆绕桥走廊") != std::string_view::npos) {
                sim.saw_deep_inland_log = true;
            }
        };
        int post_handoff_frames = 0;
        ctx.is_stopping = [&]() {
            if (sim.saw_handoff_log) {
                ++post_handoff_frames;
            }
            return sim.frames >= 120 || post_handoff_frames >= 3;
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.in_bypass);
        EXPECT_TRUE(sim.entered_phase2_scene);
        EXPECT_TRUE(sim.saw_handoff_log);
        EXPECT_FALSE(sim.saw_deep_inland_log);
        EXPECT_EQ(sim.back_seaward_moves_in_phase2, 0);
        EXPECT_TRUE(res.obstacle_bypasses >= 1);
        EXPECT_EQ(res.turnarounds, 0);
    }

    // ---- (b1) 白盒验证：甲板/白伞场景（即使外海 oc=25% 清晰可见）严禁判绕桥成功且立即拦停 ----
    {
        CoastlineAnalysis clear_sea{};
        clear_sea.ocean_ratio = 0.25;
        clear_sea.front_ocean_ratio = 0.12;
        clear_sea.steer_err_x_720 = 15.0;

        // b1-1: 脚下木板 >= 2000px
        PierObstacleState on_deck_feet{};
        on_deck_feet.total_px = 18000;
        on_deck_feet.near_feet_px = 2400;
        on_deck_feet.ahead_px = 5000;
        on_deck_feet.side_front_px = 6000;
        on_deck_feet.in_no_go_zone = false;
        EXPECT_FALSE(is_pier_clear_for_inland_bypass_success(on_deck_feet));
        EXPECT_TRUE(is_pier_guarded_walk_blocked(on_deck_feet));
        EXPECT_FALSE(pier_phase2_should_handoff(
            clear_sea, OceanSide::Left, on_deck_feet, is_pier_in_side_front(on_deck_feet), 0.25, 0.25, 0.40));
        EXPECT_FALSE(pier_phase2_should_handoff_on_exit(
            on_deck_feet, is_pier_in_side_front(on_deck_feet), 0.25, 0.25, 0.25));

        // b1-2: 处于木码头禁区（in_no_go_zone == true）
        PierObstacleState on_deck_nogo{};
        on_deck_nogo.total_px = 36000;
        on_deck_nogo.ahead_px = 34000;
        on_deck_nogo.near_feet_px = 800;
        on_deck_nogo.side_front_px = 34000;
        on_deck_nogo.detected = true;
        on_deck_nogo.in_no_go_zone = true;
        EXPECT_FALSE(is_pier_clear_for_inland_bypass_success(on_deck_nogo));
        EXPECT_TRUE(is_pier_guarded_walk_blocked(on_deck_nogo));

        // b1-3: 实机 t0221s 白绿遮阳伞遮挡脚下木板（near_feet=400, in_no_go_zone=false, 但 ahead=15.2k, sf_px=17.1k, bot_y=566）
        PierObstacleState umbrella_deck{};
        umbrella_deck.total_px = 20048;
        umbrella_deck.ahead_px = 15200;
        umbrella_deck.near_feet_px = 400;
        umbrella_deck.side_front_px = 17056;
        umbrella_deck.pier_top_y_720 = 278.0;
        umbrella_deck.pier_bottom_y_720 = 566.0;
        umbrella_deck.in_no_go_zone = false;
        umbrella_deck.blocking_center = false;
        EXPECT_TRUE(is_pier_in_side_front(umbrella_deck));
        EXPECT_FALSE(is_pier_clear_for_inland_bypass_success(umbrella_deck));
        EXPECT_TRUE(is_pier_guarded_walk_blocked(umbrella_deck));
        EXPECT_FALSE(pier_phase2_should_handoff(
            clear_sea, OceanSide::Left, umbrella_deck, true, 0.25, 0.25, 0.40));
    }

    // ---- (b2) 闭环回归（双侧）：try_inland_bypass_with_recovery 期间站在甲板（外海 oc=25% 清晰可见）绝不误报绕桥成功 ----
    for (const OceanSide side : {OceanSide::Left, OceanSide::Right}) {
        struct DeckRejectSim {
            int frames = 0;
            bool in_inland_bridge = false;
            int inland_frames = 0;
            bool saw_false_bridge_success = false;
            bool saw_deck_reject_warn = false;
            bool saw_uturn_after_reject = false;
        } sim;

        RecordingClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;

        class DeckRejectFrames final : public IFrameSource {
        public:
            DeckRejectFrames(OceanSide s, DeckRejectSim& st, std::function<Image(const ImageView&)> flip_fn)
                : side_(s), sim_(st), flip_(std::move(flip_fn)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                Image img(320, 180, PixelFormat::BGR24, 0);
                // 构造高纹理干沙滩 + 25% 清晰外海。
                for (int y = 0; y < 180; ++y) {
                    std::uint8_t* row = img.row(y);
                    const int band = (((y + (sim_.in_inland_bridge ? f * 7 : 0)) / 10) & 1);
                    for (int x = 0; x < 320; ++x) {
                        if (x < 92) {
                            row[x * 3 + 0] = 195;
                            row[x * 3 + 1] = 122;
                            row[x * 3 + 2] = 20;
                        } else {
                            row[x * 3 + 0] = static_cast<std::uint8_t>(band ? 170 : 188);
                            row[x * 3 + 1] = static_cast<std::uint8_t>(band ? 192 : 206);
                            row[x * 3 + 2] = static_cast<std::uint8_t>(band ? 204 : 218);
                        }
                    }
                }
                if (!sim_.in_inland_bridge) {
                    // 静止前方大木码头，使 bypass_pier_obstacle Phase 1 停滞中止并切入 try_inland_bypass_with_recovery。
                    if (f >= 2) {
                        img.fill_rect_bgr({78, 22, 130, 64}, 52, 102, 162);
                    }
                } else {
                    const int inf = sim_.inland_frames++;
                    // 先放行前走腿若干帧以逼近完结校验，随后脚下与中前出现紧贴外海的木码头甲板（near_feet>=4k, oc≈25%），
                    // 专门压测 L3592-3611 完结硬校验绝不能把甲板误报为「深内陆绕桥成功」！
                    if (inf >= 8) {
                        img.fill_rect_bgr({84, 58, 128, 62}, 52, 102, 162);
                    }
                }
                if (side_ == OceanSide::Right) {
                    img = flip_(img.view());
                }
                return Result<Image>::success(std::move(img));
            }

        private:
            OceanSide side_;
            DeckRejectSim& sim_;
            std::function<Image(const ImageView&)> flip_;
        } frames(side, sim, flip_img_h);

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view line) {
            if (line.find("改走受限深内陆绕桥走廊") != std::string_view::npos) {
                sim.in_inland_bridge = true;
            }
            if (line.find("深内陆绕桥成功") != std::string_view::npos) {
                sim.saw_false_bridge_success = true;
            }
            if (line.find("禁止误报成功") != std::string_view::npos) {
                sim.saw_deck_reject_warn = true;
            }
            if (line.find("木码头绕行与深内陆绕桥均受阻") != std::string_view::npos) {
                sim.saw_uturn_after_reject = true;
            }
        };
        ctx.is_stopping = [&]() { return sim.frames >= 220 || sim.saw_uturn_after_reject; };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.in_inland_bridge);
        EXPECT_FALSE(sim.saw_false_bridge_success);
        EXPECT_EQ(res.obstacle_bypasses, 0);
        EXPECT_TRUE(sim.saw_deck_reject_warn);
        EXPECT_TRUE(sim.saw_uturn_after_reject);
    }

    // ---- (c) 闭环回归（双侧）：贴坡道口失败分支绝不原地直接面向坡道上坡（掉头前拉离 + 掉头后正前坡道横向避让） ----
    for (const OceanSide init_side : {OceanSide::Right, OceanSide::Left}) {
        struct RampUturnSim {
            int frames = 0;
            bool in_pre_turn_pull = false;
            bool in_uturn = false;
            bool uturn_done = false;
            bool in_post_turn_guard = false;
            bool saw_pre_turn_pull_log = false;
            bool saw_post_turn_guard_log = false;
            int pre_turn_inland_moves = 0;
            int post_turn_escape_moves = 0;
            double post_turn_away_yaw_dx = 0.0;
            double uturn_yaw_accum = 0.0;
        } sim;

        RecordingClock clock;
        const Point joy_center = mapper.point("joystick_center");
        const double outer_r = VirtualJoystick::kDefaultRadius720;
        const double init_inland_sign = (init_side == OceanSide::Left) ? 1.0 : -1.0;
        const OceanSide flipped_side = (init_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
        const double post_inland_sign = (flipped_side == OceanSide::Left) ? 1.0 : -1.0;

        class RampUturnTouch final : public ITouchBackend {
        public:
            RampUturnTouch(RampUturnSim& s, Point jc, double r, double init_in_s, double post_in_s)
                : sim_(s), jc_(jc), r_(r), init_in_s_(init_in_s), post_in_s_(post_in_s) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int x1, int, int x2, int, int, int ct, int) override {
                if (ct == VirtualJoystick::kCameraContact || x1 != x2) {
                    const double dx = static_cast<double>(x2 - x1);
                    if (sim_.in_uturn) sim_.uturn_yaw_accum += std::abs(dx);
                    if (sim_.in_post_turn_guard) sim_.post_turn_away_yaw_dx += dx;
                }
                return true;
            }
            bool touch_down(int ct, int x, int y, int) override {
                if (ct == VirtualJoystick::kMoveContact) on_move(x, y);
                if (ct == VirtualJoystick::kCameraContact) cam_last_x_ = x;
                return true;
            }
            bool touch_move(int ct, int x, int y, int) override {
                if (ct == VirtualJoystick::kMoveContact) on_move(x, y);
                if (ct == VirtualJoystick::kCameraContact) {
                    const double dx = static_cast<double>(x - cam_last_x_);
                    cam_last_x_ = x;
                    if (sim_.in_uturn) sim_.uturn_yaw_accum += std::abs(dx);
                    if (sim_.in_post_turn_guard) sim_.post_turn_away_yaw_dx += dx;
                }
                return true;
            }
            bool touch_up(int) override { return true; }

        private:
            void on_move(int x, int y) {
                const double dx = static_cast<double>(x - jc_.x);
                const double dy = static_cast<double>(y - jc_.y);
                const double d = std::hypot(dx, dy);
                if (d < r_ * 0.25) return;
                const double dx_n = dx / d;
                if (sim_.in_pre_turn_pull && (dx_n * init_in_s_) > 0.35) {
                    ++sim_.pre_turn_inland_moves;
                }
                if (sim_.in_post_turn_guard && (dx_n * post_in_s_) > 0.35) {
                    ++sim_.post_turn_escape_moves;
                }
            }
            RampUturnSim& sim_;
            Point jc_;
            double r_;
            double init_in_s_;
            double post_in_s_;
            int cam_last_x_ = 640;
        } backend(sim, joy_center, outer_r, init_inland_sign, post_inland_sign);

        class RampUturnFrames final : public IFrameSource {
        public:
            RampUturnFrames(OceanSide init_s, OceanSide flip_s, RampUturnSim& st,
                            std::function<Image(const ImageView&)> flip_fn)
                : init_side_(init_s), flipped_side_(flip_s), sim_(st), flip_(std::move(flip_fn)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                const bool flipped_view = sim_.uturn_done || (sim_.in_uturn && sim_.uturn_yaw_accum >= 1200.0);
                const OceanSide view_side = flipped_view ? flipped_side_ : init_side_;
                Image img(320, 180, PixelFormat::BGR24, 0);
                // 静止干沙滩 + 25% 清晰海面（默认构造海在右侧，若 view_side==Left 则镜像）。
                img.fill_bgr(178, 198, 210);
                img.fill_rect_bgr({224, 0, 96, 180}, 195, 122, 20);
                if (!sim_.in_uturn && !sim_.uturn_done) {
                    // 静止近距木码头坡道口（脚下+前方大片木板），逼出绕桥失败进入 L5949 掉头保护分支。
                    if (f >= 2) {
                        img.fill_rect_bgr({118, 28, 125, 86}, 52, 102, 162);
                    }
                } else if (sim_.uturn_done) {
                    // 掉头后立刻呈现 t0210s 式正前方木码头上坡，验证后置防贴脸护栏必然触发并侧撤+偏镜。
                    img.fill_rect_bgr({96, 20, 145, 76}, 52, 102, 162);
                }
                if (view_side == OceanSide::Left) {
                    img = flip_(img.view());
                }
                return Result<Image>::success(std::move(img));
            }

        private:
            OceanSide init_side_;
            OceanSide flipped_side_;
            RampUturnSim& sim_;
            std::function<Image(const ImageView&)> flip_;
        } frames(init_side, flipped_side, sim, flip_img_h);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view line) {
            if (line.find("先沿内陆/后方拉离安全距离再掉头") != std::string_view::npos) {
                sim.saw_pre_turn_pull_log = true;
                sim.in_pre_turn_pull = true;
            }
            if (line.find("木码头绕行与深内陆绕桥均受阻") != std::string_view::npos) {
                sim.in_pre_turn_pull = false;
                sim.in_uturn = true;
            }
            if (line.find("海岸掉头完成") != std::string_view::npos) {
                sim.in_uturn = false;
                sim.uturn_done = true;
            }
            if (line.find("掉头后正前方仍对准木码头坡道") != std::string_view::npos) {
                sim.saw_post_turn_guard_log = true;
                sim.in_post_turn_guard = true;
            }
        };
        ctx.is_stopping = [&]() {
            return sim.frames >= 280 ||
                   (sim.saw_post_turn_guard_log && std::abs(sim.post_turn_away_yaw_dx) >= 120.0);
        };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.saw_pre_turn_pull_log);
        EXPECT_TRUE(sim.pre_turn_inland_moves >= 1);
        EXPECT_TRUE(sim.uturn_done);
        EXPECT_TRUE(sim.saw_post_turn_guard_log);
        EXPECT_TRUE(sim.post_turn_escape_moves >= 1);
        // 掉头后避让视角必须严格朝向新海侧的内陆反侧（新海在左 -> +dx，新海在右 -> -dx）。
        EXPECT_TRUE((sim.post_turn_away_yaw_dx * post_inland_sign) >= 120.0);
    }

    // ---- (d) 可选本地真实 coastal_seg.onnx 对 R12 实机脱敏帧（原+镜）离线数值回归（无 artifacts 自动跳过） ----
    const std::filesystem::path res_dir(PETIT_REPO_RESOURCE_DIR);
    const std::filesystem::path seg_model = res_dir / "model" / "coastal" / "coastal_seg.onnx";
    const std::filesystem::path repo_root = res_dir.parent_path().parent_path();
    const std::filesystem::path r12_frames =
        repo_root / "artifacts" / "Next-Live-20261213" / "stage-g-720p-r12" / "frames";
    if (std::filesystem::is_regular_file(seg_model) && OrtRuntime::instance().available() &&
        std::filesystem::is_regular_file(r12_frames / "stage-g-720p-r12_t0187s_masked.png") &&
        std::filesystem::is_regular_file(r12_frames / "stage-g-720p-r12_t0221s_masked.png")) {
        CoastalAiBundle ai;
        std::string err;
        EXPECT_TRUE(ai.segmenter.load(seg_model, 2, &err));
        EXPECT_TRUE(ai.segmenter.ready());

        auto eval_real = [&](const char* tag, OceanSide side, bool mirror) {
            auto loaded = load_png_file(r12_frames / (std::string("stage-g-720p-r12_") + tag + "_masked.png"));
            EXPECT_TRUE(loaded.ok() && !loaded.value.empty());
            Image cur = mirror ? flip_img_h(loaded.value.view()) : std::move(loaded.value);
            const CoastalSceneSegment sc = segment_coastal_scene(cur.view(), &ai.segmenter, &mapper, true);
            EXPECT_TRUE(sc.used_coastal_seg_onnx);
            const PierObstacleState pst = analyze_pier_obstacle(sc.pier_mask_small.view());
            const bool pier_sf = is_pier_in_side_front(pst);
            Image surf;
            ImageView mask_v = sc.ocean.mask_small.view();
            if (pier_phase2_allow_surf_extension(pst, pier_sf)) {
                surf = extend_ocean_with_surf(cur.view(), sc.ocean.mask_small.view(), sc.pier_mask_small.view());
                if (!surf.empty()) mask_v = surf.view();
            }
            const CoastlineAnalysis ca = analyze_coastline(mask_v, side, 115.0);
            return std::tuple{sc, pst, pier_sf, ca};
        };

        // t0181s（原/镜）：正常开阔巡海 -> 允许 surf、直接可交回、非甲板威胁。
        for (const bool mir : {false, true}) {
            const OceanSide s = mir ? OceanSide::Left : OceanSide::Right;
            const auto [sc, pst, sf, ca] = eval_real("t0181s", s, mir);
            EXPECT_TRUE(pier_phase2_allow_surf_extension(pst, sf));
            EXPECT_TRUE(pier_phase2_should_handoff(
                ca, s, pst, sf, sc.raw_deep_ocean_ratio, sc.ocean.ocean_ratio, sc.beach_sand_ratio));
            EXPECT_TRUE(is_pier_clear_for_inland_bypass_success(pst));
        }

        // t0187s_orig：过桥后平滑淡紫灰沙滩 + 右上见海 -> 允许 surf、退出收尾必直接交回而非倒车退回坡道。
        {
            const auto [sc, pst, sf, ca] = eval_real("t0187s", OceanSide::Right, false);
            EXPECT_FALSE(sf);
            EXPECT_FALSE(pst.in_no_go_zone);
            EXPECT_TRUE(sc.beach_sand_ratio >= 0.30);
            EXPECT_TRUE(pier_phase2_allow_surf_extension(pst, sf));
            EXPECT_TRUE(pier_phase2_should_handoff_on_exit(
                pst, sf, ca.ocean_ratio, sc.ocean.ocean_ratio, sc.raw_deep_ocean_ratio));
            EXPECT_TRUE(is_pier_clear_for_inland_bypass_success(pst));
            EXPECT_FALSE(is_pier_guarded_walk_blocked(pst));
        }

        // t0198s / t0210s / t0221s（原+镜）：坡道口、正对上坡、白伞甲板均 100% 拒绝误报绕桥成功且拦停/触发掉头前拉离。
        for (const auto& [tag, orig_side] : std::array<std::pair<const char*, OceanSide>, 3>{{
                 {"t0198s", OceanSide::Right},
                 {"t0210s", OceanSide::Left},
                 {"t0221s", OceanSide::Left},
             }}) {
            for (const bool mir : {false, true}) {
                const OceanSide s = mir ? ((orig_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left)
                                        : orig_side;
                const auto [sc, pst, sf, ca] = eval_real(tag, s, mir);
                EXPECT_FALSE(is_pier_clear_for_inland_bypass_success(pst));
                EXPECT_TRUE(is_pier_guarded_walk_blocked(pst));
                EXPECT_TRUE(is_pier_close_before_uturn(pst));
                EXPECT_FALSE(pier_phase2_should_handoff(
                    ca, s, pst, sf, sc.raw_deep_ocean_ratio, sc.ocean.ocean_ratio, sc.beach_sand_ratio));
                EXPECT_FALSE(pier_phase2_should_handoff_on_exit(
                    pst, sf, ca.ocean_ratio, sc.ocean.ocean_ratio, sc.raw_deep_ocean_ratio));
            }
        }
    }
}

// ============================================================================
// R14 回归 1（根因 1）：宽海葵滩腹地解除禁向海压制并正常向深海收敛，
// 同时严格保留 R10 真贴深水空气墙保护（原+镜 L/R 对称）。
// ============================================================================
PETIT_TEST(v10_r14_wide_tidal_flat_unblocks_seaward_and_keeps_r10_wall_guard_lr) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::exists(preset_720));
    CoordMapper mapper(1280, 720);
    EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

    // 1) 纯几何白盒矩阵（L/R 对称）：
    for (const OceanSide side : {OceanSide::Left, OceanSide::Right}) {
        // 1080P R1 L79 实测宽海葵湾腹地：tidal=1, raw=538px, gdist=45px, oc=6% -> 必须解除浅滩压制。
        const auto far_l79 = evaluate_tidal_deep_wall_guard(true, 538.0, 45.0, 0.06, false, false, side);
        EXPECT_TRUE(far_l79.far_from_deep_ocean);
        EXPECT_FALSE(far_l79.surf_shore_close);
        EXPECT_FALSE(far_l79.tidal_deep_wall_close);
        EXPECT_NEAR(far_l79.effective_water_dist_px, 538.0, 1e-6);

        // 边界：raw>=250px 或 oc<12% 均立即解除浅滩压制。
        const auto far_raw = evaluate_tidal_deep_wall_guard(true, 250.0, 45.0, 0.20, false, false, side);
        EXPECT_TRUE(far_raw.far_from_deep_ocean);
        EXPECT_FALSE(far_raw.surf_shore_close);
        EXPECT_FALSE(far_raw.tidal_deep_wall_close);

        const auto far_oc = evaluate_tidal_deep_wall_guard(true, 180.0, 45.0, 0.11, false, false, side);
        EXPECT_TRUE(far_oc.far_from_deep_ocean);
        EXPECT_FALSE(far_oc.surf_shore_close);
        EXPECT_FALSE(far_oc.tidal_deep_wall_close);

        // R10 真贴深水空气墙：raw=150px (114..214px), gdist=44px, oc=25% (>=14%) -> 100% 保留保护。
        const auto wall_r10 = evaluate_tidal_deep_wall_guard(true, 150.0, 44.0, 0.25, false, false, side);
        EXPECT_FALSE(wall_r10.far_from_deep_ocean);
        EXPECT_TRUE(wall_r10.surf_shore_close);
        EXPECT_TRUE(wall_r10.tidal_deep_wall_close);
        EXPECT_NEAR(wall_r10.effective_water_dist_px, 44.0, 1e-6);

        const auto wall_edge = evaluate_tidal_deep_wall_guard(true, 214.0, 44.0, 0.14, false, false, side);
        EXPECT_FALSE(wall_edge.far_from_deep_ocean);
        EXPECT_TRUE(wall_edge.surf_shore_close);
        EXPECT_TRUE(wall_edge.tidal_deep_wall_close);

        // 过渡区 (230<raw<250, 0.12<=oc<0.14)：严禁 5° 反推内陆。
        const auto trans = evaluate_tidal_deep_wall_guard(true, 240.0, 45.0, 0.13, false, false, side);
        EXPECT_FALSE(trans.tidal_deep_wall_close);
    }

    auto make_tidal_scene = [](OceanSide side, double deep_dist_px, int frame_idx) {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        const double deep_edge = (side == OceanSide::Left) ? (640.0 - deep_dist_px) : (640.0 + deep_dist_px);
        const double aqua_edge = (side == OceanSide::Left) ? (640.0 - 44.0) : (640.0 + 44.0);
        const double flat_far_edge = (side == OceanSide::Left) ? 1080.0 : 200.0;
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 1280; ++x) {
                const bool is_deep = (side == OceanSide::Left) ? (static_cast<double>(x) < deep_edge)
                                                               : (static_cast<double>(x) >= deep_edge);
                const bool is_aqua = (side == OceanSide::Left)
                                         ? (!is_deep && static_cast<double>(x) < aqua_edge)
                                         : (!is_deep && static_cast<double>(x) >= aqua_edge);
                const bool is_flat = (side == OceanSide::Left)
                                         ? (!is_deep && !is_aqua && static_cast<double>(x) < flat_far_edge)
                                         : (!is_deep && !is_aqua && static_cast<double>(x) >= flat_far_edge);
                if (is_deep) {
                    row[x * 3 + 0] = 192; row[x * 3 + 1] = 124; row[x * 3 + 2] = 20;
                } else if (is_aqua) {
                    row[x * 3 + 0] = 112; row[x * 3 + 1] = 178; row[x * 3 + 2] = 62;
                } else if (is_flat) {
                    row[x * 3 + 0] = 74;  row[x * 3 + 1] = 170; row[x * 3 + 2] = 84;
                } else {
                    row[x * 3 + 0] = 148; row[x * 3 + 1] = 186; row[x * 3 + 2] = 214;
                }
            }
        }
        const int dy_scroll = frame_idx * 24;
        const int land_x0 = (side == OceanSide::Left) ? 660 : 320;
        for (int i = 0; i < 16; ++i) {
            const int raw_y = i * 42 + dy_scroll;
            const int wrap_id = raw_y / 540;
            const int mx = land_x0 + ((i * 67 + wrap_id * 31) % 300);
            const int my = 70 + (raw_y % 540);
            const int lum = 112 + ((i + wrap_id) * 11) % 44;
            img.fill_rect_bgr({mx, my, 26, 20},
                              static_cast<std::uint8_t>(lum + 4),
                              static_cast<std::uint8_t>(lum),
                              static_cast<std::uint8_t>(lum - 4));
            img.fill_rect_bgr({mx + 6, my + 5, 10, 8}, 64, 62, 60);
        }
        return img;
    };

    auto run_closed_loop = [&](OceanSide side, double deep_dist_px) {
        RecordingClock clock;
        struct Sim {
            int frames = 0;
            int samples = 0;
            int seaward_hits = 0;
            int seaward_violations = 0;
            double max_sea_deg = -999.0;
            double sum_sea_deg = 0.0;
        } sim;

        const Point jc = mapper.point("joystick_center");
        struct Backend final : public ITouchBackend {
            Backend(Sim& s, Point jc_pt, OceanSide sd) : sim_(s), jc_(jc_pt), side_(sd) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int ct, int x, int y, int) override {
                if (ct == VirtualJoystick::kMoveContact) {
                    const double dx = static_cast<double>(x - jc_.x);
                    const double dy = static_cast<double>(y - jc_.y);
                    if (std::hypot(dx, dy) >= 20.0) {
                        const double ang = std::atan2(dy, dx);
                        constexpr double kFwdA = -VirtualJoystick::kPi * 0.5;
                        double sr = (side_ == OceanSide::Left) ? (kFwdA - ang) : (ang - kFwdA);
                        while (sr > VirtualJoystick::kPi) sr -= 2.0 * VirtualJoystick::kPi;
                        while (sr < -VirtualJoystick::kPi) sr += 2.0 * VirtualJoystick::kPi;
                        const double sd = sr * 180.0 / VirtualJoystick::kPi;
                        sim_.max_sea_deg = std::max(sim_.max_sea_deg, sd);
                        sim_.sum_sea_deg += sd;
                        ++sim_.samples;
                        if (sd >= 8.0) ++sim_.seaward_hits;
                        if (sd > 0.5) ++sim_.seaward_violations;
                    }
                }
                return true;
            }
            bool touch_up(int) override { return true; }
            Sim& sim_;
            Point jc_;
            OceanSide side_;
        } backend(sim, jc, side);

        struct Frames final : public IFrameSource {
            Frames(Sim& s, OceanSide sd, double dist, std::function<Image(OceanSide, double, int)> fn)
                : sim_(s), side_(sd), dist_(dist), fn_(std::move(fn)) {}
            Result<Image> capture() override {
                const int idx = sim_.frames++;
                // 开局前 2 帧给出常规浅滩锁定侧别，随后切入目标海距（510px 宽滩腹地或 150px 真近深水墙）。
                const double d = (idx < 2) ? 160.0 : dist_;
                return Result<Image>::success(fn_(side_, d, idx));
            }
            Sim& sim_;
            OceanSide side_;
            double dist_;
            std::function<Image(OceanSide, double, int)> fn_;
        } frames(sim, side, deep_dist_px, make_tidal_scene);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.is_stopping = [&]() { return sim.frames >= 14; };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"sprint_mode":"smart","use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.turnarounds, 0);
        EXPECT_EQ(touch.active_count(), 0);
        return sim;
    };

    // 2) 全闭环宽海葵滩腹地（raw≈380px >= 250px, oc≈10..11% < 12%, gdist≈44px）：L/R 均解除浅滩压制并主动向深海收敛！
    double far_mean_l = 0.0;
    double far_mean_r = 0.0;
    for (const OceanSide side : {OceanSide::Left, OceanSide::Right}) {
        const auto sim = run_closed_loop(side, 380.0);
        EXPECT_TRUE(sim.samples >= 6);
        EXPECT_TRUE(sim.seaward_hits >= 4);
        const double mean_deg = sim.sum_sea_deg / static_cast<double>(sim.samples);
        EXPECT_TRUE(mean_deg >= 10.0);
        if (side == OceanSide::Left) far_mean_l = mean_deg;
        else far_mean_r = mean_deg;
    }
    EXPECT_NEAR(far_mean_l, far_mean_r, 3.0);

    // 3) 全闭环 R10 真贴深水空气墙（raw=150px, oc≈25%, gdist≈44px）：L/R 均保持 0 向海压弯防撞！
    double wall_mean_l = 0.0;
    double wall_mean_r = 0.0;
    for (const OceanSide side : {OceanSide::Left, OceanSide::Right}) {
        const auto sim = run_closed_loop(side, 150.0);
        EXPECT_TRUE(sim.samples >= 6);
        EXPECT_EQ(sim.seaward_violations, 0);
        EXPECT_TRUE(sim.max_sea_deg <= 0.5);
        const double mean_deg = sim.sum_sea_deg / static_cast<double>(sim.samples);
        EXPECT_TRUE(mean_deg >= -9.0 && mean_deg <= 0.5);
        if (side == OceanSide::Left) wall_mean_l = mean_deg;
        else wall_mean_r = mean_deg;
    }
    EXPECT_NEAR(wall_mean_l, wall_mean_r, 1.0);
}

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
            EXPECT_TRUE(sim.reported_yaw_px >= 1500 && sim.reported_yaw_px <= 1700);
            EXPECT_TRUE(std::abs(sim.yaw_at_turn_done) >= 1500.0 && std::abs(sim.yaw_at_turn_done) <= 1700.0);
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
PETIT_TEST(v10_r15_pier_phase1_wide_wall_pure_inland_and_ramp_tip_lr) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::exists(preset_720));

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

    // 1) 白盒对称矩阵：坡道探过中线逼近躯干/脚前 -> pure_inland_step=true；撤出后斜前；>=80px 纯直行。
    for (const OceanSide side : {OceanSide::Left, OceanSide::Right}) {
        auto make_state = [&](double clearance, double bot_y, bool blk_c, int near_f, int under_f) {
            PierObstacleState st{};
            st.total_px = 60000;
            st.ahead_px = 42000;
            st.side_front_px = 42000;
            st.near_feet_px = near_f;
            st.under_feet_px = under_f;
            st.blocking_center = blk_c;
            st.detected = true;
            st.in_no_go_zone = true;
            st.pier_top_y_720 = 110.0;
            st.pier_bottom_y_720 = bot_y;
            if (side == OceanSide::Left) {
                st.pier_left_x_720 = 100.0;
                st.pier_right_x_720 = 640.0 - clearance;
            } else {
                st.pier_left_x_720 = 640.0 + clearance;
                st.pier_right_x_720 = 1180.0;
            }
            return st;
        };

        // (a) 坡道探过中线（clearance=-60, bot_y=295）-> 强制纯横移不斜踩（原+镜）
        const auto d_protrude = evaluate_pier_phase1_step(
            side, make_state(-60.0, 295.0, false, 0, 0), false, true, 0.2, 0);
        EXPECT_FALSE(d_protrude.cleared_pier);
        EXPECT_TRUE(d_protrude.shifting_inland);
        EXPECT_TRUE(d_protrude.wide_wall_ahead);
        EXPECT_TRUE(d_protrude.pure_inland_step);

        // (b) 复现 720P R14 t0542s（clearance=-202, bot_y=398, nf=1088, blkC=true）-> 强制纯横移
        const auto d_t0542 = evaluate_pier_phase1_step(
            side, make_state(-202.0, 398.0, true, 1088, 0), true, true, 0.3, 0);
        EXPECT_FALSE(d_t0542.cleared_pier);
        EXPECT_TRUE(d_t0542.wide_wall_ahead);
        EXPECT_TRUE(d_t0542.pure_inland_step);

        // (c) 宽墙远距横亘（clearance=-230, bot_y=260）-> 强制纯横移
        const auto d_wide_far = evaluate_pier_phase1_step(
            side, make_state(-230.0, 260.0, true, 0, 0), false, false, 0.0, 0);
        EXPECT_TRUE(d_wide_far.wide_wall_ahead);
        EXPECT_TRUE(d_wide_far.pure_inland_step);

        // (d) 坡道撤出中线侧前方（clearance=+25, !blkC, nf=0, uf=0）-> 切回 45° 斜前内陆
        const auto d_diag = evaluate_pier_phase1_step(
            side, make_state(25.0, 310.0, false, 0, 0), true, true, 0.4, 0);
        EXPECT_FALSE(d_diag.cleared_pier);
        EXPECT_TRUE(d_diag.shifting_inland);
        EXPECT_FALSE(d_diag.wide_wall_ahead);
        EXPECT_FALSE(d_diag.pure_inland_step);

        // (e) 侧隙 >=80px 且脚底无板 -> 严格保持纯直行契约（shifting_inland=false, pure_inland_step=false）
        const auto d_straight = evaluate_pier_phase1_step(
            side, make_state(82.0, 350.0, true, 4000, 0), true, true, 0.4, 0);
        EXPECT_FALSE(d_straight.cleared_pier);
        EXPECT_FALSE(d_straight.shifting_inland);
        EXPECT_FALSE(d_straight.pure_inland_step);
    }

    // 2) 巨型主甲板 + 细窄探出坡道尖端（原+镜）：验证陆侧边界不被海侧大主甲板向海拉偏且严格镜像对称。
    {
        Image pier_r(320, 180, PixelFormat::Gray8, 0);
        // 海侧大主甲板：x∈[195,318), y∈[40,155) -> 123*115=14145 small px
        for (int y = 40; y < 155; ++y) {
            for (int x = 195; x < 318; ++x) pier_r.row(y)[x] = 255;
        }
        // 上方细窄坡道尖端探过中线至 x=100 (400px@720p)：x∈[100,195), y∈[30,52) -> 22px 窄条
        for (int y = 30; y < 52; ++y) {
            for (int x = 100; x < 195; ++x) pier_r.row(y)[x] = 255;
        }
        const Image pier_l = flip_h(pier_r.view());
        const PierObstacleState pr = analyze_pier_obstacle(pier_r.view());
        const PierObstacleState pl = analyze_pier_obstacle(pier_l.view());
        EXPECT_TRUE(pr.pier_left_x_720.has_value() && pl.pier_right_x_720.has_value());
        // 原 percentile(2%) 会丢弃约 320 small px 把左界拉偏至 >460；新 0.5%+前半屏 1% 应紧贴真实尖端 (<=432px)！
        EXPECT_TRUE(*pr.pier_left_x_720 <= 432.0);
        EXPECT_TRUE(*pl.pier_right_x_720 >= 848.0);
        EXPECT_NEAR(*pr.pier_left_x_720 + *pl.pier_right_x_720, 1280.0, 1e-6);
        EXPECT_NEAR(*pr.pier_right_x_720 + *pl.pier_left_x_720, 1280.0, 1e-6);
        EXPECT_EQ(pr.under_feet_px, pl.under_feet_px);
    }

    // 3) 端到端闭环（L/R 对称）：坡道探过中线逼近脚前时 Phase 1 发出纯内陆横移（|dy_norm|<0.15），撤出后转直行并干净交回。
    for (const OceanSide side : {OceanSide::Right, OceanSide::Left}) {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());
        const Point jc = mapper.point("joystick_center");
        const double outer_r = VirtualJoystick::kDefaultRadius720;
        const double inland_sign = (side == OceanSide::Left) ? 1.0 : -1.0;

        struct RampSim {
            int frames = 0;
            bool in_bypass = false;
            int bypass_frames = 0;
            int pure_inland_moves = 0;
            int diag_inland_during_wall = 0;
            int pure_fwd_after_clear = 0;
            bool saw_handoff = false;
        } sim;

        struct Backend final : public ITouchBackend {
            Backend(RampSim& s, Point j, double r, double in_s)
                : sim_(s), jc_(j), r_(r), in_s_(in_s) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int ct, int x, int y, int) override {
                if (ct == VirtualJoystick::kMoveContact) record(x, y);
                return true;
            }
            bool touch_move(int ct, int x, int y, int) override {
                if (ct == VirtualJoystick::kMoveContact) record(x, y);
                return true;
            }
            bool touch_up(int) override { return true; }
            void record(int x, int y) {
                if (!sim_.in_bypass) return;
                const double dx = static_cast<double>(x - jc_.x);
                const double dy = static_cast<double>(y - jc_.y);
                const double d = std::hypot(dx, dy);
                if (d < r_ * 0.25) return;
                const double dxn = dx / d;
                const double dyn = dy / d;
                if (sim_.bypass_frames >= 1 && sim_.bypass_frames <= 3) {
                    if ((dxn * in_s_) >= 0.90 && std::abs(dyn) <= 0.15) {
                        ++sim_.pure_inland_moves;
                    } else if ((dxn * in_s_) >= 0.45 && dyn <= -0.45) {
                        ++sim_.diag_inland_during_wall;
                    }
                } else if (sim_.bypass_frames >= 4 && sim_.bypass_frames <= 6) {
                    if (dyn <= -0.90 && std::abs(dxn) <= 0.20) {
                        ++sim_.pure_fwd_after_clear;
                    }
                }
            }
            RampSim& sim_;
            Point jc_;
            double r_;
            double in_s_;
        } backend(sim, jc, outer_r, inland_sign);

        struct Frames final : public IFrameSource {
            Frames(OceanSide s, RampSim& st, std::function<Image(const ImageView&)> fl)
                : side_(s), sim_(st), flip_(std::move(fl)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                Image img(320, 180, PixelFormat::BGR24, 0);
                img.fill_bgr(185, 205, 215);
                if (!sim_.in_bypass) {
                    img.fill_rect_bgr({205, 0, 115, 180}, 195, 125, 18);
                    if (f >= 2) {
                        // 复现 R14 t0542s 几何：海侧主甲板向下延伸 (bot_y>=400) + 上方坡道探过中线至 x=120 (cl=-160px) 且 near_feet<2500
                        img.fill_rect_bgr({200, 32, 60, 80}, 55, 105, 165);
                        img.fill_rect_bgr({120, 32, 95, 41}, 55, 105, 165);
                    }
                } else {
                    const int bf = sim_.bypass_frames++;
                    if (bf < 3) {
                        // 阶段 A：宽坡道探过中线且逼近脚前 -> 必须纯内陆横移，严禁 45° 斜踩！
                        const int sh = (bf * 8) % 24;
                        for (int y = 0; y < 180; y += 16) {
                            if (((y + sh) / 16) % 2 == 0) img.fill_rect_bgr({0, y, 205, 8}, 168, 188, 198);
                        }
                        img.fill_rect_bgr({205, 0, 115, 180}, 195, 125, 18);
                        img.fill_rect_bgr({200, 32, 60, 80}, 55, 105, 165);
                        img.fill_rect_bgr({120, 32, 95, 41}, 55, 105, 165);
                    } else if (bf < 6) {
                        // 阶段 B：已撤出侧隙 >=80px (x>=182 -> cl>=+88px) -> 必须纯直行越过码头
                        img.fill_rect_bgr({215, 0, 105, 180}, 195, 125, 18);
                        img.fill_rect_bgr({182, 42, 42, 48}, 55, 105, 165);
                    } else {
                        // 阶段 C：码头清离视野 -> 归岸交回
                        img.fill_rect_bgr({200, 0, 120, 180}, 195, 125, 18);
                    }
                }
                if (side_ == OceanSide::Left) img = flip_(img.view());
                return Result<Image>::success(std::move(img));
            }
            OceanSide side_;
            RampSim& sim_;
            std::function<Image(const ImageView&)> flip_;
        } frames(side, sim, flip_h);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (l.find("启动斜前绕码头状态机") != std::string_view::npos) sim.in_bypass = true;
            if (l.find("交回巡海") != std::string_view::npos || l.find("交回主巡海") != std::string_view::npos) {
                sim.saw_handoff = true;
            }
        };
        ctx.is_stopping = [&]() { return sim.frames >= 100 || sim.saw_handoff; };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.in_bypass);
        EXPECT_TRUE(sim.pure_inland_moves >= 1);
        EXPECT_EQ(sim.diag_inland_during_wall, 0);
        EXPECT_TRUE(sim.pure_fwd_after_clear >= 1);
        EXPECT_TRUE(sim.saw_handoff);
        EXPECT_EQ(res.turnarounds, 0);
    }
}

// ============================================================================
// R15 回归 2（根因 B）：脚底 y=470..540, x∈[0.40w,0.60w] 盲区踩板绝对禁止
// pier_visibly_behind / exited_after_pass 提前放行并触发 Phase 0 下坡脱困，
// 同时 t0187s 屏底侧角桥尾 (x>840 / x<440) 0 误拦（原+镜 L/R 对称）。
// ============================================================================
PETIT_TEST(v10_r15_under_feet_blind_zone_blocks_early_release_keeps_t0187s_lr) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::exists(preset_720));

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

    // 1) 纯掩膜白盒：木坡道恰好落入原盲区 y=472..540 (small y∈[118,135)), x∈[512,768] (small x∈[128,192))。
    {
        Image blind_plank(320, 180, PixelFormat::Gray8, 0);
        for (int y = 118; y < 135; ++y) {
            for (int x = 128; x < 192; ++x) blind_plank.row(y)[x] = 255;
        }
        const Image blind_plank_mir = flip_h(blind_plank.view());
        const PierObstacleState pst = analyze_pier_obstacle(blind_plank.view());
        const PierObstacleState pst_m = analyze_pier_obstacle(blind_plank_mir.view());

        // 原 ROI 全部漏检（ahead=0, near_feet=0, side_front=0），但新 under_feet_px 精确检出并全链硬封锁！
        EXPECT_EQ(pst.ahead_px, 0);
        EXPECT_EQ(pst.near_feet_px, 0);
        EXPECT_EQ(pst.side_front_px, 0);
        EXPECT_TRUE(pst.under_feet_px >= 15000);
        EXPECT_EQ(pst.under_feet_px, pst_m.under_feet_px);
        EXPECT_TRUE(pst.blocking_center);
        EXPECT_TRUE(pst.in_no_go_zone);
        EXPECT_TRUE(is_pier_in_side_front(pst));
        EXPECT_FALSE(pier_phase2_allow_surf_extension(pst, is_pier_in_side_front(pst)));
        EXPECT_FALSE(is_pier_clear_for_inland_bypass_success(pst));
        EXPECT_TRUE(is_pier_guarded_walk_blocked(pst));
        EXPECT_TRUE(is_pier_close_before_uturn(pst));

        CoastlineAnalysis open_sea{};
        open_sea.ocean_ratio = 0.25;
        open_sea.front_ocean_ratio = 0.20;
        open_sea.steer_err_x_720 = 0.0;
        for (const OceanSide side : {OceanSide::Left, OceanSide::Right}) {
            const PierObstacleState& cur_p = (side == OceanSide::Right) ? pst : pst_m;
            const auto p1 = evaluate_pier_phase1_step(side, cur_p, true, true, 1.0, 0);
            EXPECT_FALSE(p1.pier_visibly_behind);
            EXPECT_FALSE(p1.exited_after_pass);
            EXPECT_FALSE(p1.cleared_pier);
            EXPECT_TRUE(p1.shifting_inland);
            EXPECT_TRUE(p1.pure_inland_step);
            EXPECT_FALSE(pier_phase2_should_handoff(open_sea, side, cur_p, false, 0.20, 0.25, 0.55));
            EXPECT_FALSE(pier_phase2_should_handoff_on_exit(cur_p, false, 0.25, 0.25, 0.20));
        }
    }

    // 2) 对照反例（t0187s 等价屏底侧角桥尾 x>840 / x<440, y∈[472,660]）：under_feet_px==0，绝不误拦！
    {
        Image tail_r(320, 180, PixelFormat::Gray8, 0);
        for (int y = 118; y < 165; ++y) {
            for (int x = 212; x < 312; ++x) tail_r.row(y)[x] = 255;
        }
        const Image tail_l = flip_h(tail_r.view());
        const PierObstacleState pr = analyze_pier_obstacle(tail_r.view());
        const PierObstacleState pl = analyze_pier_obstacle(tail_l.view());
        EXPECT_EQ(pr.under_feet_px, 0);
        EXPECT_EQ(pl.under_feet_px, 0);
        EXPECT_FALSE(pr.in_no_go_zone);
        EXPECT_FALSE(pl.in_no_go_zone);
        EXPECT_FALSE(is_pier_in_side_front(pr));
        EXPECT_FALSE(is_pier_in_side_front(pl));
        EXPECT_TRUE(is_pier_clear_for_inland_bypass_success(pr));
        EXPECT_TRUE(is_pier_clear_for_inland_bypass_success(pl));
        EXPECT_FALSE(is_pier_guarded_walk_blocked(pr));
        EXPECT_FALSE(is_pier_guarded_walk_blocked(pl));

        const auto p1_r = evaluate_pier_phase1_step(OceanSide::Right, pr, true, true, 0.5, 0);
        const auto p1_l = evaluate_pier_phase1_step(OceanSide::Left, pl, true, true, 0.5, 0);
        EXPECT_TRUE(p1_r.pier_visibly_behind && p1_r.cleared_pier);
        EXPECT_TRUE(p1_l.pier_visibly_behind && p1_l.cleared_pier);
    }

    // 3) 闭环 Phase 0 下坡触发（L/R 对称）：仅在 y=472..540 盲区踩板（near_feet==0, under_feet>=12k）立即触发下坡脱困！
    for (const OceanSide side : {OceanSide::Right, OceanSide::Left}) {
        RecordingClock clock;
        CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());
        const Point jc = mapper.point("joystick_center");
        const double outer_r = VirtualJoystick::kDefaultRadius720;
        const double inland_sign = (side == OceanSide::Left) ? 1.0 : -1.0;

        struct Phase0Sim {
            int frames = 0;
            bool saw_phase0_log = false;
            bool saw_handoff = false;
            int back_inland_moves = 0;
        } sim;

        struct Backend final : public ITouchBackend {
            Backend(Phase0Sim& s, Point j, double r, double in_s)
                : sim_(s), jc_(j), r_(r), in_s_(in_s) {}
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int ct, int x, int y, int) override {
                if (ct == VirtualJoystick::kMoveContact) check(x, y);
                return true;
            }
            bool touch_move(int ct, int x, int y, int) override {
                if (ct == VirtualJoystick::kMoveContact) check(x, y);
                return true;
            }
            bool touch_up(int) override { return true; }
            void check(int x, int y) {
                const double dx = static_cast<double>(x - jc_.x);
                const double dy = static_cast<double>(y - jc_.y);
                const double d = std::hypot(dx, dy);
                if (d < r_ * 0.25) return;
                if ((dx / d) * in_s_ >= 0.45 && (dy / d) >= 0.45) ++sim_.back_inland_moves;
            }
            Phase0Sim& sim_;
            Point jc_;
            double r_;
            double in_s_;
        } backend(sim, jc, outer_r, inland_sign);

        struct Frames final : public IFrameSource {
            Frames(OceanSide s, Phase0Sim& st, std::function<Image(const ImageView&)> fl)
                : side_(s), sim_(st), flip_(std::move(fl)) {}
            Result<Image> capture() override {
                const int f = sim_.frames++;
                Image img(320, 180, PixelFormat::BGR24, 0);
                img.fill_bgr(185, 205, 215);
                img.fill_rect_bgr({210, 0, 110, 180}, 195, 125, 18);
                if (f >= 2 && !sim_.saw_phase0_log) {
                    // 木坡道横跨脚底盲区 y∈[118,142) (472..568@720p) 并紧贴海面 x∈[126,214)
                    img.fill_rect_bgr({126, 118, 88, 24}, 55, 105, 165);
                }
                if (side_ == OceanSide::Left) img = flip_(img.view());
                return Result<Image>::success(std::move(img));
            }
            OceanSide side_;
            Phase0Sim& sim_;
            std::function<Image(const ImageView&)> flip_;
        } frames(side, sim, flip_h);

        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        AlwaysIdleHudProbe hud;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (l.find("检测到已踩上木码头坡道") != std::string_view::npos) sim.saw_phase0_log = true;
            if (l.find("交回巡海") != std::string_view::npos || l.find("交回主巡海") != std::string_view::npos) {
                sim.saw_handoff = true;
            }
        };
        ctx.is_stopping = [&]() { return sim.frames >= 80 || sim.saw_handoff; };

        const auto res = run_coastal_fishing_from_json(
            ctx,
            R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(touch.active_count(), 0);
        EXPECT_TRUE(sim.saw_phase0_log);
        EXPECT_TRUE(sim.back_inland_moves >= 1);
        EXPECT_TRUE(sim.saw_handoff);
    }
}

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
PETIT_TEST(v10_r16_sprint_pier_early_brake_no_seaward_carve_and_single_frame_trigger_lr) {
    const std::filesystem::path preset_720 =
        std::filesystem::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(std::filesystem::exists(preset_720));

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

    // 构造 1280x720 合成帧（先按右海绘制，若 side==Left 水平镜像后再于固定右下角叠绘疾跑按钮状态）。
    auto make_frame = [&](OceanSide side,
                          bool sprint_lit,
                          const CoordMapper& mapper,
                          int pier_mode /*0=none, 1=early_warn(~11k..13k), 2=sprint_urgent(~20k), 3=walk_2tick(~38k)*/) {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        img.fill_bgr(185, 205, 215); // 干沙滩
        // 距中线 x=640 约 144px（76 < 144 < 150）：笔直海岸满足 Smart 疾跑巡航，且无码头时正常向海斜切收敛、不误触偏岸降速
        img.fill_rect_bgr({784, 0, 496, 720}, 195, 125, 18);
        if (pier_mode == 1) {
            // 初露端倪：x∈[780,928], y∈[92,176]（搭岸、镜像后 x∈[352,500] 避开 HUD、center_px≈4.0k<6k；total/sf≈12.4k <14k）
            img.fill_rect_bgr({780, 92, 148, 84}, 55, 105, 165);
        } else if (pier_mode == 2) {
            // 疾跑单帧触发区：x∈[780,928], y∈[92,200]（镜像后 x∈[352,500] 避开 HUD、center_px≈5.5k<6k、near_feet=0；sf≈16k >=14k，detected=false）
            img.fill_rect_bgr({780, 92, 148, 108}, 55, 105, 165);
        } else if (pier_mode == 3) {
            // 步行 2 帧去抖区：x∈[716,920], y∈[100,280]（镜像后 x∈[360,564] 避开 HUD，y<288 避开 feet_roi；ahead ≈ 36.7k ∈ [32k,48k)）
            img.fill_rect_bgr({716, 100, 204, 180}, 55, 105, 165);
        }
        if (side == OceanSide::Left) {
            img = flip_h(img.view());
        }
        draw_sprint_button_overlay(img, mapper.point("sprint_button"), mapper.scale(), sprint_lit);
        return img;
    };

    // 先验证三档合成帧的精确 pier 指标均落入目标区间且 L/R 严格对称（避免空壳测试）。
    {
        CoordMapper pm(1280, 720);
        EXPECT_TRUE(pm.apply_profile_file(preset_720).ok());
        for (const OceanSide side : {OceanSide::Left, OceanSide::Right}) {
            const Image f1 = make_frame(side, true, pm, 1);
            const auto sc1 = segment_coastal_scene(f1.view(), nullptr, &pm, false);
            const auto p1 = analyze_pier_obstacle(sc1.pier_mask_small.view());
            EXPECT_TRUE(p1.total_px >= 12000 || p1.ahead_px >= 12000 || p1.side_front_px >= 8000);
            EXPECT_FALSE(p1.detected);
            EXPECT_FALSE(p1.in_no_go_zone);
            EXPECT_TRUE(p1.ahead_px < 24000 && p1.side_front_px < 14000);

            const Image f2 = make_frame(side, true, pm, 2);
            const auto sc2 = segment_coastal_scene(f2.view(), nullptr, &pm, false);
            const auto p2 = analyze_pier_obstacle(sc2.pier_mask_small.view());
            EXPECT_TRUE(p2.ahead_px >= 24000 || p2.side_front_px >= 14000);
            EXPECT_FALSE(p2.detected);
            EXPECT_FALSE(p2.in_no_go_zone);
            EXPECT_EQ(p2.near_feet_px, 0);
            EXPECT_EQ(p2.under_feet_px, 0);

            const Image f3 = make_frame(side, false, pm, 3);
            const auto sc3 = segment_coastal_scene(f3.view(), nullptr, &pm, false);
            const auto p3 = analyze_pier_obstacle(sc3.pier_mask_small.view());
            EXPECT_TRUE(p3.detected);
            EXPECT_TRUE(p3.ahead_px >= 32000 && p3.ahead_px < 48000);
            EXPECT_EQ(p3.near_feet_px, 0);
            EXPECT_EQ(p3.under_feet_px, 0);
        }
    }

    // 子测 A：初露端倪预警（mode=1）：
    // - 疾跑态（sprint_lit=true）：立刻可控退跑（>=55ms 抬起结算防空圈），绝不向海斜切且不续点疾跑；
    // - 步行态（sprint_lit=false）：不乱调用 release_move（0 次 move_up），同样绝不向海斜切且不点疾跑。
    for (const OceanSide side : {OceanSide::Left, OceanSide::Right}) {
        for (const bool start_sprinting : {true, false}) {
            RecordingClock clock;
            CoordMapper mapper(1280, 720);
            EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());
            const Point jc = mapper.point("joystick_center");
            const Point sp = mapper.point("sprint_button");
            const double outer_r = 95.0 * mapper.scale();
            const double sea_sign = (side == OceanSide::Left) ? -1.0 : 1.0;

            struct WarnSim {
                int frames = 0;
                bool yellow_lit = false;
                bool move_held = false;
                int pre_cruise_frames = 0;
                int pre_seaward_moves = 0;
                bool in_warn_phase = false;
                bool stopping_triggered = false;
                int warn_frames = 0;
                int move_ups_during_warn = 0;
                int sprint_taps_during_warn = 0;
                int seaward_carve_during_warn = 0;
                double last_warn_sea_dxn = 0.0;
                double last_up_t = -1e9;
                double min_repress_gap_s = 1e9;
                bool saw_bypass = false;
            } sim;
            sim.yellow_lit = start_sprinting;

            struct Backend final : public ITouchBackend {
                Backend(WarnSim& s, RecordingClock& clk, Point jc, Point sp, double r, double ss)
                    : sim_(s), clk_(clk), jc_(jc), sp_(sp), r_(r), sea_s_(ss) {}
                bool click(int x, int y, int, int) override {
                    if (sim_.in_warn_phase && std::hypot(x - sp_.x, y - sp_.y) <= 42.0) {
                        ++sim_.sprint_taps_during_warn;
                    }
                    return true;
                }
                bool swipe(int, int, int, int, int, int, int) override { return true; }
                bool touch_down(int ct, int x, int y, int) override {
                    if (ct == VirtualJoystick::kMoveContact) {
                        sim_.move_held = true;
                        if (sim_.last_up_t > 0.0) {
                            sim_.min_repress_gap_s = std::min(sim_.min_repress_gap_s, clk_.now_s() - sim_.last_up_t);
                        }
                        check_move(x, y);
                    }
                    return true;
                }
                bool touch_move(int ct, int x, int y, int) override {
                    if (ct == VirtualJoystick::kMoveContact) check_move(x, y);
                    return true;
                }
                bool touch_up(int ct) override {
                    if (ct == VirtualJoystick::kMoveContact) {
                        sim_.move_held = false;
                        if (sim_.in_warn_phase && !sim_.stopping_triggered) {
                            ++sim_.move_ups_during_warn;
                            sim_.yellow_lit = false; // 游戏侧松杆即退出疾跑黄光
                            sim_.last_up_t = clk_.now_s();
                        }
                    }
                    return true;
                }
                void check_move(int x, int y) {
                    const double dx = static_cast<double>(x - jc_.x);
                    const double dy = static_cast<double>(y - jc_.y);
                    const double norm = std::hypot(dx, dy);
                    if (norm < r_ * 0.4) return;
                    const double sea_dxn = (dx / norm) * sea_s_;
                    if (!sim_.in_warn_phase) {
                        if (sea_dxn > 0.15) {
                            ++sim_.pre_seaward_moves;
                        }
                        return;
                    }
                    sim_.last_warn_sea_dxn = sea_dxn;
                    // 步行态第 1 拍从向海斜切平滑圆弧拉回正前时，drive_cruise 会产生 2 个 8ms 圆弧过渡点；
                    // 疾跑态松杆重建全程与步行态第 2 拍起均严禁出现任何向海斜切分量，且第 1 拍末点必须归正。
                    if (sim_.warn_frames >= 2 && sea_dxn > 0.05) {
                        ++sim_.seaward_carve_during_warn;
                    }
                }
                WarnSim& sim_;
                RecordingClock& clk_;
                Point jc_;
                Point sp_;
                double r_;
                double sea_s_;
            } backend(sim, clock, jc, sp, outer_r, sea_sign);

            struct Frames final : public IFrameSource {
                Frames(OceanSide s, WarnSim& st, const CoordMapper& m,
                       std::function<Image(OceanSide, bool, const CoordMapper&, int)> fn)
                    : side_(s), sim_(st), mapper_(m), make_(std::move(fn)) {}
                Result<Image> capture() override {
                    ++sim_.frames;
                    if (!sim_.in_warn_phase) {
                        if (sim_.move_held && ++sim_.pre_cruise_frames >= 2) {
                            sim_.in_warn_phase = true;
                        } else {
                            return Result<Image>::success(make_(side_, sim_.yellow_lit, mapper_, 0));
                        }
                    }
                    ++sim_.warn_frames;
                    return Result<Image>::success(make_(side_, sim_.yellow_lit, mapper_, 1));
                }
                OceanSide side_;
                WarnSim& sim_;
                const CoordMapper& mapper_;
                std::function<Image(OceanSide, bool, const CoordMapper&, int)> make_;
            } frames(side, sim, mapper, make_frame);

            TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
            AlwaysIdleHudProbe hud;
            TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &touch;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.log = [&](std::string_view l) {
                if (l.find("启动斜前绕码头状态机") != std::string_view::npos) sim.saw_bypass = true;
            };
            ctx.is_stopping = [&]() {
                if (sim.warn_frames >= 4 || sim.frames >= 25) {
                    sim.stopping_triggered = true;
                    return true;
                }
                return false;
            };

            const auto res = run_coastal_fishing_from_json(
                ctx,
                R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"sprint_mode":"smart","use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})");
            EXPECT_EQ(res.casts_attempted, 0);
            EXPECT_EQ(touch.active_count(), 0);
            EXPECT_FALSE(sim.saw_bypass);
            EXPECT_TRUE(sim.pre_seaward_moves >= 1); // 无码头基线确实在向海斜切，排除空壳断言
            EXPECT_EQ(sim.seaward_carve_during_warn, 0);
            EXPECT_TRUE(sim.last_warn_sea_dxn <= 0.05);
            EXPECT_EQ(sim.sprint_taps_during_warn, 0);
            if (start_sprinting) {
                EXPECT_EQ(sim.move_ups_during_warn, 1); // 仅刹车退跑 1 次，退回步行后不再乱松杆
                EXPECT_TRUE(sim.min_repress_gap_s >= 0.055);
            } else {
                EXPECT_EQ(sim.move_ups_during_warn, 0); // 步行态零多余 release_move
            }
        }
    }

    // 子测 B：疾跑态单帧触发 urgent_pier（mode=2 & mode=3 均 1 帧进绕桥）vs 步行态 2 帧去抖（mode=3 需 2 帧），L/R 对称。
    for (const OceanSide side : {OceanSide::Left, OceanSide::Right}) {
        struct TriggerCase {
            bool sprint_mode;
            int pier_mode;
            int expected_pier_frames;
        };
        const std::array<TriggerCase, 3> cases = {{
            {true, 2, 1},  // 疾跑态 side_front>=14k / ahead>=24k -> 第 1 帧单帧进绕桥
            {true, 3, 1},  // 疾跑态 detected (ahead∈[32k,48k)) -> 第 1 帧单帧进绕桥
            {false, 3, 2}, // 步行态 detected (ahead∈[32k,48k)) -> 保持连续 2 帧去抖
        }};
        for (const auto& tc : cases) {
            RecordingClock clock;
            CoordMapper mapper(1280, 720);
            EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

            struct TrigSim {
                int frames = 0;
                int pier_frames_seen = 0;
                int pier_frames_at_trigger = -1;
                bool in_bypass = false;
            } sim;

            struct Backend final : public ITouchBackend {
                bool click(int, int, int, int) override { return true; }
                bool swipe(int, int, int, int, int, int, int) override { return true; }
                bool touch_down(int, int, int, int) override { return true; }
                bool touch_move(int, int, int, int) override { return true; }
                bool touch_up(int) override { return true; }
            } backend;

            struct Frames final : public IFrameSource {
                Frames(OceanSide s, TrigSim& st, const CoordMapper& m, bool spr, int mode,
                       std::function<Image(OceanSide, bool, const CoordMapper&, int)> fn)
                    : side_(s), sim_(st), mapper_(m), spr_(spr), mode_(mode), make_(std::move(fn)) {}
                Result<Image> capture() override {
                    const int f = sim_.frames++;
                    if (f < 2) {
                        return Result<Image>::success(make_(side_, spr_, mapper_, 0));
                    }
                    if (!sim_.in_bypass) {
                        ++sim_.pier_frames_seen;
                        return Result<Image>::success(make_(side_, spr_, mapper_, mode_));
                    }
                    return Result<Image>::success(make_(side_, false, mapper_, 0));
                }
                OceanSide side_;
                TrigSim& sim_;
                const CoordMapper& mapper_;
                bool spr_;
                int mode_;
                std::function<Image(OceanSide, bool, const CoordMapper&, int)> make_;
            } frames(side, sim, mapper, tc.sprint_mode, tc.pier_mode, make_frame);

            TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
            AlwaysIdleHudProbe hud;
            TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &touch;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.log = [&](std::string_view l) {
                if (l.find("启动斜前绕码头状态机") != std::string_view::npos) {
                    sim.in_bypass = true;
                    if (sim.pier_frames_at_trigger < 0) {
                        sim.pier_frames_at_trigger = sim.pier_frames_seen;
                    }
                }
            };
            ctx.is_stopping = [&]() { return sim.in_bypass || sim.frames >= 20; };

            const std::string cfg_json = tc.sprint_mode
                ? R"({"patrol_only":true,"use_map":false,"continuous_sprint":true,"sprint_mode":"smart","use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})"
                : R"({"patrol_only":true,"use_map":false,"continuous_sprint":false,"use_onnx":false,"shore_mode":"contour_2d","patrol_mode":"loop","patrol_minutes":2.0})";
            const auto res = run_coastal_fishing_from_json(ctx, cfg_json);
            EXPECT_EQ(res.casts_attempted, 0);
            EXPECT_EQ(touch.active_count(), 0);
            EXPECT_TRUE(sim.in_bypass);
            EXPECT_EQ(sim.pier_frames_at_trigger, tc.expected_pier_frames);
        }
    }
}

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
