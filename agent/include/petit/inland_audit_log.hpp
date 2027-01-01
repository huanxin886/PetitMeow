#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>

#include "petit/json_lite.hpp"

namespace petit {

// PR #1535：鱼塘自动钓鱼结构化审计日志配置（严格 opt-in，默认关闭）。
struct InlandAuditConfig {
    bool enabled = false;  // 严格默认关闭；仅显式布尔 true 时启用
    std::string sid;       // 会话唯一标识；留空时由构造自动生成
    std::string strategy = "adaptive_flick";
    std::string target_quality = "all";
    std::string route = "white_line";
    std::string patrol_mode = "white_line";
    bool water_edge = false;
    bool approach_shore = true;
    bool motion_lead = false;
};

// 严格布尔开关解析（PR #1535）：仅当值为 JSON 布尔字面量 true 时返回 true，
// 拒绝字符串 "true"、整数 1、null 或缺失字段。
[[nodiscard]] bool is_inland_audit_enabled(const JsonValue* value) noexcept;
[[nodiscard]] bool is_inland_audit_enabled(const JsonValue& params,
                                           std::string_view key = "inland_audit_log") noexcept;

// PR #1535：鱼塘自动钓鱼低频结构化审计日志器。
// - 严格默认关闭（enabled = false）；
// - 固定单行输出格式：`[audit][fish] {json}`；
// - 对敏感键、内联凭据与 Windows/POSIX 路径递归脱敏；
// - 对高频 scan / patrol / confirm-fail 做签名与时间窗口节流；
// - 回调或序列化发生任何异常时立即自闭（enabled_ = false），绝不干扰正常钓鱼流程。
class InlandAuditLogger {
public:
    using SinkCallback = std::function<void(const std::string& line)>;

    static constexpr double kScanMinIntervalS = 8.0;
    static constexpr double kScanHeartbeatS = 20.0;
    static constexpr double kPatrolMinIntervalS = 6.0;
    static constexpr double kPatrolHeartbeatS = 25.0;
    static constexpr double kConfirmFailMinIntervalS = 5.0;
    static constexpr std::string_view kLogPrefix = "[audit][fish] ";

    explicit InlandAuditLogger(InlandAuditConfig cfg = {}, SinkCallback sink = {});

    [[nodiscard]] bool enabled() const noexcept { return enabled_; }
    void disable() noexcept { enabled_ = false; }
    [[nodiscard]] std::uint64_t seq() const noexcept { return seq_; }
    [[nodiscard]] int cast_count() const noexcept { return cast_; }
    [[nodiscard]] const std::string& sid() const noexcept { return sid_; }
    [[nodiscard]] const std::map<std::string, int, std::less<>>& counts() const noexcept {
        return counts_;
    }
    [[nodiscard]] int count(std::string_view key) const noexcept;

    // 脱敏原语：
    // - 敏感键子串命中（uid/token/secret/password/passwd/cookie/authorization/path/image/frame/screenshot）整值替换为 "<redacted>"；
    // - 字符串内联凭据与 Windows/POSIX 路径分别替换为 "<key>=<redacted>" / "<path>"。
    [[nodiscard]] static bool is_sensitive_key(std::string_view key) noexcept;
    [[nodiscard]] static std::string redact_string(std::string_view text);
    [[nodiscard]] static JsonValue sanitize_json(const JsonValue& value, std::string_view key = {});

    // 发射一条脱敏后的 `[audit][fish] {...}` 日志；关闭或异常自闭时返回 false。
    bool emit(std::string_view ev, const JsonValue::Object& fields = {});
    bool emit_session_start();

    // 高频扫描事件节流：同签名按 kScanHeartbeatS(20s) 心跳，异签名按 kScanMinIntervalS(8s) 限流。
    bool note_scan(double now_s,
                   std::string_view signature,
                   int detected_count,
                   int castable_count,
                   int ready_count,
                   bool can_scan = true,
                   std::string_view skip_reason = {},
                   const JsonValue::Object& extra_fields = {});

    // 巡航事件节流：同签名按 kPatrolHeartbeatS(25s) 心跳，异签名按 kPatrolMinIntervalS(6s) 限流。
    bool note_patrol(double now_s,
                     std::string_view signature,
                     std::string_view status,
                     const JsonValue::Object& extra_fields = {});

    // 确认事件：ok=true 立即输出；ok=false 按 kConfirmFailMinIntervalS(5s) 限流。
    bool note_confirm(double now_s,
                      bool ok,
                      std::string_view stage = "cast",
                      std::string_view result = {},
                      const JsonValue::Object& extra_fields = {});

    bool note_approach(bool ok,
                       int moved_pulses,
                       double cum_dx,
                       double cum_dy,
                       bool hit_airwall,
                       std::string_view cause = {},
                       const JsonValue::Object& extra_fields = {});

    bool begin_cast(std::string_view target_source = {},
                    bool chained = false,
                    const JsonValue::Object& extra_fields = {});

    bool note_cast_end(std::string_view outcome,
                       std::string_view cause = {},
                       bool early = false,
                       bool chained = false,
                       bool recast_used = false,
                       const JsonValue::Object& extra_fields = {});

    bool finish_summary(std::string_view ending,
                        std::string_view stop_reason,
                        bool runtime_stopped,
                        int casts,
                        int catches,
                        int eats,
                        std::string_view summary_text = {},
                        const JsonValue::Object& extra_fields = {});

private:
    void bump_count(std::string_view key, int delta = 1);

    InlandAuditConfig cfg_{};
    SinkCallback sink_;
    bool enabled_ = false;
    std::string sid_;
    std::uint64_t seq_ = 0;
    int cast_ = 0;
    std::map<std::string, int, std::less<>> counts_;

    bool has_last_scan_ = false;
    std::string last_scan_sig_;
    double last_scan_at_s_ = 0.0;

    bool has_last_patrol_ = false;
    std::string last_patrol_sig_;
    double last_patrol_at_s_ = 0.0;

    bool has_last_confirm_fail_ = false;
    double last_confirm_fail_at_s_ = 0.0;
};

} // namespace petit
