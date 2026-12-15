#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"

namespace petit {

class VirtualJoystick;

// 游戏内网络断线弹窗自动重连配置（对齐上游 MaaPetit #125/#249/#337）。
struct NetworkReconnectConfig {
    bool enabled = true;
    int max_retries = 3;             // 滑动窗口内最多重连次数 [1, 20]
    double max_wait_seconds = 90.0;  // 单次重连等待回主世界最长时长 [10.0, 600.0]
    double window_seconds = 600.0;   // 滑动限次窗口时长（默认 10 分钟）[30.0, 3600.0]

    static NetworkReconnectConfig from_json(std::string_view json_text);
};

// 5 态断线恢复结果（对齐上游 #337 NetworkRecoveryOutcome）。
enum class NetworkRecoveryOutcome {
    Ok,        // 未检测到断线弹窗
    Recovered, // 成功点击重连并连续 2 帧确认返回主世界 HUD
    Fatal,     // 致命止损（见 fatal_reason / error_code）
    Stopped,   // 任务被用户手动停止或截屏中断
    Handback,  // 启动阶段遇到热更新/重启弹窗，交回启动流处理（仅 handback_on_update=true）
};

// Fatal 细因：明确区分人工登录/风控、支付/纯退出硬阻断、滑窗限次熔断、禁用与入服超时。
enum class NetworkFatalReason {
    None,
    Disabled,
    ManualLoginRequired,
    BlockedModal,
    QuotaExceeded,
    Timeout,
};

const char* network_recovery_outcome_to_string(NetworkRecoveryOutcome outcome) noexcept;
const char* network_fatal_reason_to_code(NetworkFatalReason reason) noexcept;

// 居中模态框 OCR 分类结果（供纯离线单测直接验证三类硬阻断词表与安全按钮筛选）。
enum class NetworkModalKind {
    None,
    NetworkDisconnect,
    BlockedPayment,
    BlockedPureExit,
    BlockedManualLogin,
};

struct NetworkModalDecision {
    NetworkModalKind kind = NetworkModalKind::None;
    // 仅当 kind == NetworkDisconnect 时非空；任何阻断态或禁点词位置恒为 nullopt。
    std::optional<Point> click_xy;
    std::string risk_category; // 仅 BlockedManualLogin 时非空（remote_login / security_captcha / account_restricted / manual_login）
    std::string matched_text;
};

struct NetworkRecoveryResult {
    NetworkRecoveryOutcome outcome = NetworkRecoveryOutcome::Ok;
    NetworkFatalReason fatal_reason = NetworkFatalReason::None;
    std::string error_code;
    std::string message;
    int retries_in_window = 0;
    double elapsed_s = 0.0; // 本次检查/恢复实际消耗时钟时长（便于上层计时器扣除重连耗时）
    Image last_frame;

    bool ok_to_continue() const noexcept {
        return outcome == NetworkRecoveryOutcome::Ok || outcome == NetworkRecoveryOutcome::Recovered;
    }
    bool recovered() const noexcept { return outcome == NetworkRecoveryOutcome::Recovered; }
    bool is_fatal() const noexcept { return outcome == NetworkRecoveryOutcome::Fatal; }
};

// 基于 CoordMapper 动态映射居中网络弹窗裁切 ROI（720p 基线 (340, 160, 600, 360)，支持 16:10 竖向中心缩放）。
Rect network_modal_roi(const CoordMapper& mapper);
// 基于 CoordMapper 动态映射居中通用弹窗检查 ROI（720p 基线 (320, 180, 640, 380)）。
Rect center_dialog_roi(const CoordMapper& mapper);
// 返回 network_modal_roi 与 center_dialog_roi 的包围并集，用于单次 OCR 同时覆盖网络弹窗与居中大号登录/顶号框。
Rect network_modal_scan_roi(const CoordMapper& mapper);

// 极速纯视觉检测居中深炭顶栏 + 暖米白主体 + 底部深色胶囊弹窗（<0.3ms，无 OCR 开销）。
// 支持 16:10 / 异形屏双向多尺度探测与多行正文文字抗干扰，仅作 OCR 触发器且绝不盲点。
bool detect_center_prompt_modal(const ImageView& frame_bgr,
                                const CoordMapper& mapper,
                                std::optional<double> vscale_override = std::nullopt);

// 中心暖白/浅灰模态卡片快速视觉门控（先试标准深炭顶栏弹窗，再试无深炭顶栏/单按钮居中卡片并排除全屏雪地/白屏）。
// 安全约束：绝不直接点击，仅作热路径触发 OCR 核验的前置视觉门控。
bool detect_center_modal_visual_cue(const ImageView& frame_bgr, const CoordMapper& mapper);

// 居中弹窗 OCR 分类器：
// 1) 无条件前置硬阻断：人工登录/扫码/密码/验证码/异地顶号词、支付/充值词、纯退出确认弹窗词 100% 拒绝；
// 2) 严格避开左侧「退出游戏/退出/离开/取消」与付费按钮，仅返回安全重连按钮坐标；
// 3) 仅在断线正文 + 左侧退出钮 + 右侧无禁词 + 右侧深色胶囊视觉确认时，才允许右侧重连兜底点。
NetworkModalDecision classify_network_disconnect_hits(const std::vector<OcrHit>& hits,
                                                      const CoordMapper& mapper,
                                                      const ImageView* frame_bgr = nullptr,
                                                      bool has_welcome_toast = false);

// 移动端重连回主世界就绪判定：严禁居中弹窗未消、手机菜单展开或白/黑过场屏误判就绪；
// 不依赖任何 PC 端键鼠提示（如「显示鼠标」）。
bool is_main_world_ready_for_reconnect(TaskContext& ctx, const ImageView& frame_bgr);

// 游戏内网络波动/断线自动重连守卫：
// - 10 分钟滑动窗口最多重连 3 次（可配置），超限立即 QUOTA_EXCEEDED 熔断止损；
// - 遇到人工登录/扫码/密码/验证码/异地顶号词立即发射 @@PETIT:RISK@@ + post_stop 止损；
// - 遇到支付/充值或纯退出弹窗词零点击并立即 BLOCKED_MODAL 止损；
// - 单次重连有界等待（默认 90s），支持退回标题页自动点击进入、清理安全奖励遮罩与连续 2 帧主世界校验。
class NetworkReconnectGuard {
public:
    explicit NetworkReconnectGuard(NetworkReconnectConfig cfg = {});

    const NetworkReconnectConfig& config() const noexcept { return cfg_; }
    void reset() noexcept {
        retry_timestamps_.clear();
        last_visual_check_s_ = -1e9;
        last_unconditional_ocr_s_ = -1e9;
    }

    int retries_in_window(double now_s) const;

    NetworkRecoveryResult check_and_recover(TaskContext& ctx,
                                            const ImageView& frame_bgr,
                                            VirtualJoystick* stick = nullptr,
                                            bool require_visual_hint = false,
                                            bool handback_on_update = false,
                                            std::optional<double> max_wait_override_s = std::nullopt);

    // 正常热路径节流预检：min_interval_s 内零开销返回 Ok，到期默认先走快速视觉预检；
    // 当 require_visual_hint=true 且 unconditional_ocr_interval_s > 0 时，即使视觉预检一直未命中，
    // 至多间隔 unconditional_ocr_interval_s（默认 8.0s）必强制对并集弹窗 ROI 执行一次轻量 OCR 兜底核验。
    NetworkRecoveryResult check_throttled(TaskContext& ctx,
                                          const ImageView& frame_bgr,
                                          VirtualJoystick* stick = nullptr,
                                          double min_interval_s = 2.0,
                                          bool require_visual_hint = true,
                                          double unconditional_ocr_interval_s = 8.0);

private:
    void prune_window(double now_s);
    NetworkRecoveryResult make_fatal(TaskContext& ctx,
                                     VirtualJoystick* stick,
                                     NetworkFatalReason reason,
                                     std::string_view risk_category,
                                     std::string message,
                                     const ImageView& frame_bgr,
                                     double start_t,
                                     int retries);

    NetworkReconnectConfig cfg_{};
    std::vector<double> retry_timestamps_;
    double last_visual_check_s_ = -1e9;
    double last_unconditional_ocr_s_ = -1e9;
};

} // namespace petit
