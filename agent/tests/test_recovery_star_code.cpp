#include <cstdio>
#include <string>
#include <vector>

#include "petit/coastal/coastal_micro_runner.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"
#include "../src/tasks/lifecycle/recovery_star_code.hpp"

namespace {

int g_failed = 0;

#define EXPECT_TRUE(cond)                                                                         \
    do {                                                                                          \
        if (!(cond)) {                                                                            \
            std::fprintf(stderr, "[FAIL] %s:%d: EXPECT_TRUE(%s)\n", __FILE__, __LINE__, #cond);   \
            ++g_failed;                                                                           \
        }                                                                                         \
    } while (0)

#define EXPECT_EQ(a, b)                                                                           \
    do {                                                                                          \
        if (!((a) == (b))) {                                                                      \
            std::fprintf(stderr, "[FAIL] %s:%d: EXPECT_EQ(%s, %s)\n", __FILE__, __LINE__, #a, #b);\
            ++g_failed;                                                                           \
        }                                                                                         \
    } while (0)

class FakeClock final : public petit::IClock {
public:
    double now_s() const override { return now_sec; }
    void sleep_s(double seconds) override {
        if (seconds > 0.0) now_sec += seconds;
    }
    double now_sec = 200.0;
};

class CountingTouchBackend final : public petit::ITouchBackend {
public:
    bool touch_down(int, int, int, int) override { ++ops; return true; }
    bool touch_move(int, int, int, int) override { ++ops; return true; }
    bool touch_up(int) override { ++ops; return true; }
    bool click(int, int, int, int) override { ++ops; return true; }
    bool swipe(int, int, int, int, int, int, int) override { ++ops; return true; }
    int ops = 0;
};

class DummyFrames final : public petit::IFrameSource {
public:
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(petit::Image(1280, 720, 3));
    }
};

void test_star_code_format_validation() {
    // 合法 8 位字母+数字组合
    {
        const auto r = petit::validate_auto_recovery_star_code("  AB12CD34 ");
        EXPECT_TRUE(r.valid);
        EXPECT_EQ(r.normalized, "AB12CD34");
    }
    {
        const auto r = petit::validate_auto_recovery_star_code("  a1b2c3d4 ");
        EXPECT_TRUE(r.valid);
        EXPECT_EQ(r.normalized, "A1B2C3D4");
    }
    // 非法情况：空、长度不对、纯数字、含非法字符，且错误信息严禁回显原始码
    const std::vector<std::string> bad = {"", "ABC123", "ABCD12345", "12345678", "AB12-D34"};
    for (const auto& s : bad) {
        const auto r = petit::validate_auto_recovery_star_code(s);
        EXPECT_TRUE(!r.valid);
        EXPECT_TRUE(!r.error_message.empty());
        if (!s.empty()) {
            EXPECT_TRUE(r.error_message.find(s) == std::string::npos);
        }
    }
}

void test_mutually_exclusive_config_and_zero_leak() {
    // 关闭指定星空码时，即使传了 star_code 也必须清空并走好友列表
    const auto friend_cfg = petit::AutoRecoveryStarCodeConfig::from_json(
        R"({"use_star_code":false,"star_code":"SECRET99"})");
    EXPECT_TRUE(friend_cfg.valid);
    EXPECT_TRUE(!friend_cfg.use_star_code);
    EXPECT_TRUE(friend_cfg.star_code.empty());

    // 开启指定星空码但码格式非法时，必须校验失败且错误信息不泄漏原始码
    const auto bad_cfg = petit::AutoRecoveryStarCodeConfig::from_json(
        R"({"use_star_code":true,"star_code":"BADCODE123"})");
    EXPECT_TRUE(!bad_cfg.valid);
    EXPECT_TRUE(bad_cfg.star_code.empty());
    EXPECT_TRUE(bad_cfg.error_message.find("BADCODE123") == std::string::npos);
}

void test_star_code_failure_never_falls_back_or_leaks() {
    FakeClock clock;
    CountingTouchBackend backend;
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    DummyFrames frames;

    std::vector<std::string> logs;
    petit::TaskContext ctx{};
    ctx.clock = &clock;
    ctx.touch = &guard;
    ctx.mapper = &mapper;
    ctx.frames = &frames;
    ctx.text_input = nullptr; // 文本输入不可用
    ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

    const std::string secret_code = "XY98ZT76";
    const auto cfg = petit::AutoRecoveryStarCodeConfig::from_json(
        R"({"use_star_code":true,"star_code":"XY98ZT76"})");
    EXPECT_TRUE(cfg.valid);
    EXPECT_TRUE(cfg.use_star_code);

    const auto res = petit::run_auto_recovery_with_star_code(ctx, cfg);
    EXPECT_TRUE(!res.ok);
    EXPECT_EQ(res.visit_mode, "star_code");
    EXPECT_EQ(res.failure_reason_code, "text_input_unavailable");
    // 绝不回退好友列表，零触控操作
    EXPECT_EQ(backend.ops, 0);

    // 严格校验：任何日志、遥测、摘要与错误标签中均不得出现原始星空码
    EXPECT_TRUE(res.summary.find(secret_code) == std::string::npos);
    EXPECT_TRUE(res.failure_reason_label.find(secret_code) == std::string::npos);
    for (const auto& line : logs) {
        EXPECT_TRUE(line.find(secret_code) == std::string::npos);
    }
}

void test_generic_config_ack_redacts_star_code_plaintext() {
    const std::string param = R"({
        "use_star_code": true,
        "star_code": "XY98ZT76",
        "visit_star_code": "AB12CD34",
        "_petit_stamp": {
            "schemaVersion": 2,
            "sessionId": "sess-1",
            "taskInstanceId": "inst-1",
            "taskName": "PetitAutoRecovery",
            "action": "PetitAutoRecovery",
            "sequence": 1,
            "configHash": "cfg-hash-1"
        }
    })";
    const auto ack = petit::coastal::evaluate_generic_config_ack_v2("PetitAutoRecovery", param);
    EXPECT_TRUE(ack.has_stamp);
    EXPECT_TRUE(ack.accepted);
    EXPECT_TRUE(ack.ack_line.find("XY98ZT76") == std::string::npos);
    EXPECT_TRUE(ack.ack_line.find("AB12CD34") == std::string::npos);
    EXPECT_TRUE(ack.ack_line.find("[REDACTED_SECRET]") != std::string::npos);
}

} // namespace

int main() {
    test_star_code_format_validation();
    test_mutually_exclusive_config_and_zero_leak();
    test_star_code_failure_never_falls_back_or_leaks();
    test_generic_config_ack_redacts_star_code_plaintext();
    if (g_failed == 0) {
        std::printf("[PASS] test_recovery_star_code: all tests passed.\n");
        return 0;
    }
    std::fprintf(stderr, "[FAIL] test_recovery_star_code: %d failure(s).\n", g_failed);
    return 1;
}
