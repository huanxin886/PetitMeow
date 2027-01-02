#pragma once

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/cast_strategy.hpp"
#include "petit/tasks.hpp"
#include "petit/water_vision.hpp"

namespace petit {

class VirtualJoystick;

namespace nav {
class NavSession;
} // namespace nav

// ---- 1. PetitStartGame（完整进服状态机：连续 2 帧主世界 HUD 才返回成功） ----
struct StartGameConfig {
    std::string package = "com.miHoYo.Planet";
    double timeout_s = 300.0;      // [60, 900]；probe_only 模式支持 [1, 30]
    // 多阶段分段超时上限（秒，<= 0 表示关闭该阶段单独限时；总时长始终受 timeout_s 约束）：
    double launch_stage_timeout_s = 120.0; // 冷启动/黑屏/白屏到标题或登录界面
    double title_stage_timeout_s = 120.0;  // 标题/公告/开始游戏到点击进入主世界
    double world_stage_timeout_s = 150.0;  // 进服加载/进服弹窗到连续确认主世界 HUD
    bool auto_relaunch = true;
    int hud_confirm_frames = 2;    // 连续确认帧数，默认 2
    double poll_interval_s = 1.0;
    bool probe_only = false;       // 仅核验当前实景是否处于主世界 HUD（零点击、零重拉起）

    static StartGameConfig from_json(std::string_view json_text);
};

enum class StartGameStage {
    WaitingLaunch,
    TitleStart,
    TitleEnter,
    HotUpdate,
    RestartDialog,
    ManualLoginGuard,
    PostEntryPopup,
    ReadyHud,
    TimedOut,
    Stopped,
    CaptureFailed,
    ManualPolicyGuard,
};

const char* start_game_stage_to_string(StartGameStage stage);

struct StartGameResult {
    bool success = false;
    bool world_ready = false;
    bool hud_confirmed = false;
    StartGameStage last_stage = StartGameStage::WaitingLaunch;
    StartGameStage last_observed_stage = StartGameStage::WaitingLaunch;
    int start_clicks = 0;
    int enter_clicks = 0;
    int update_confirms = 0;
    int restart_confirms = 0;
    int relaunches = 0;
    int popups_dismissed = 0;
    bool login_guard_triggered = false;
    bool stop_requested = false;
    double elapsed_s = 0.0;
    std::string error_code;
    std::string last_probe_detail;
    std::string message;
};

struct ActiveTaskContext {
    std::string execution_id;
    std::string task_instance_id;
    int task_attempt = 1;
    std::int64_t display_generation = 0;
    std::string task_name;
    std::string entry;
    std::string result_file;
};

StartGameResult run_start_game(TaskContext& ctx, const StartGameConfig& cfg);
StartGameResult probe_world_ready(TaskContext& ctx, const StartGameConfig& cfg);

std::optional<ActiveTaskContext> read_active_task_context(const std::filesystem::path& result_dir);
std::optional<TaskStopAttribution> read_stop_signal(const std::filesystem::path& result_dir,
                                                    std::string_view expected_execution_id = {});
std::string format_start_game_result_json(const StartGameResult& r,
                                          const ActiveTaskContext& task_ctx,
                                          std::string_view action_name = "PetitStartGame");
bool write_task_result_atomic(const std::filesystem::path& result_dir,
                              const ActiveTaskContext& task_ctx,
                              std::string_view json_payload);

// ---- 2. 日常领奖 / 兑换码 / NPC 聊天 ----
struct ClaimMailConfig {
    bool delete_read_mail = false;
    static ClaimMailConfig from_json(std::string_view json_text);
};

struct ClaimEventsConfig {
    int max_rounds = 6; // [1, 30]
    static ClaimEventsConfig from_json(std::string_view json_text);
};

struct ClaimFootprintsConfig {
    int max_rounds = 40; // [1, 100]
    bool daily_only = false; // 钓鱼中顺手领奖仅处理「每日」，不进「常驻」浪费 UI 时间
    double poll_interval_s = 0.8; // 切页与灌注动态轮询周期（默认 0.8s，严禁固定 2.5s 盲等）
    int max_page_polls = 10;      // 切页与每日灌注最大轮询次数
    static ClaimFootprintsConfig from_json(std::string_view json_text);
};

struct ClaimEncyclopediaConfig {
    int max_rounds = 30; // [1, 100]
    static ClaimEncyclopediaConfig from_json(std::string_view json_text);
};

struct ClaimBazaarDailyConfig {
    int max_rounds = 12; // [1, 40]
    bool auto_return_home = false; // #1530 领奖完成后自动返回自家星球（默认关闭）
    static ClaimBazaarDailyConfig from_json(std::string_view json_text);
};

struct ClaimTaskResult {
    bool ok = true;
    int claimed_count = 0;
    int perm_claimed_count = 0;
    int daily_claimed_count = 0;
    int popups_dismissed = 0;
    int skipped_forbidden = 0;
    int tabs_visited = 0;
    bool claim_unverified = false;
    bool exited_to_hud = false;
    std::string error_code;
    std::string interrupt_reason;
    std::string message;
};

ClaimTaskResult run_claim_mail(TaskContext& ctx, const ClaimMailConfig& cfg);
ClaimTaskResult run_claim_events(TaskContext& ctx, const ClaimEventsConfig& cfg);
ClaimTaskResult run_claim_footprints(TaskContext& ctx, const ClaimFootprintsConfig& cfg);
ClaimTaskResult run_claim_encyclopedia(TaskContext& ctx, const ClaimEncyclopediaConfig& cfg);
ClaimTaskResult run_claim_bazaar_daily(TaskContext& ctx, const ClaimBazaarDailyConfig& cfg);

struct RedeemCodesConfig {
    bool use_builtin = true;
    std::string custom_codes;
    // App 层按需同步并过滤过期后的在线有效码 CSV；非空且 use_builtin=true 时替代本地 redeem_codes.json。
    std::string online_codes;
    // 当前账号哈希桶已记录终态（已兑换/失效）的跳过码 CSV（大小写不敏感匹配）。
    std::string skip_codes;
    static RedeemCodesConfig from_json(std::string_view json_text);
};

struct RedeemCodesResult {
    bool ok = true;
    int total_attempted = 0;
    int succeeded = 0;
    int already_or_invalid = 0;
    int retryable_errors = 0;
    int skipped_already_done = 0;
    // SHA-256 截断哈希键（"acct_<16hex>" 或 "default"），绝不存储或透传明文 UID。
    std::string account_hash = "default";
    std::vector<std::string> succeeded_codes;
    std::vector<std::string> terminal_codes;
    std::vector<std::string> retryable_codes;
    std::string error_code;
    std::string interrupt_reason;
    std::string message;
};

// 将 6..18 位数字 UID 单向哈希为 "acct_<16位小写hex>"；非法输入返回空串（严禁明文 UID 落盘或写日志）。
std::string hash_account_uid_for_storage(std::string_view raw_text);
// 对兑换码日志脱敏（长度 <= 4 输出 "***"，否则保留首 2 位 + "***" + 尾 2 位），严禁明文兑换码写入日志。
std::string mask_redeem_code_for_log(std::string_view code);
std::vector<std::string> load_builtin_redeem_codes(const ResourceResolver* resolver);
std::vector<std::string> merge_redeem_codes(const RedeemCodesConfig& cfg, const ResourceResolver* resolver);
RedeemCodesResult run_redeem_codes(TaskContext& ctx, const RedeemCodesConfig& cfg);

struct NpcChatConfig {
    std::string target_name;
    int rounds = 5; // [0, 150]（0 表示无限手动停止，默认 5）
    bool prefer_gold_choice = false; // 历史保留字段；运行期严禁盲点功能项或未知金色胶囊
    std::string nav_mode = "auto"; // "auto" | "nearby_only"
    double nav_timeout_s = 65.0;
    double round_timeout_s = 90.0;
    bool use_cached_map = true;
    std::string island_id;
    std::string target_preset; // 快捷预设友邻；target_name / custom_name 非空时优先生效
    double reacquire_wait_s = 2.5; // 主世界未立见交互提示时的就近重获等待窗（防转场淡入误切开图）

    static NpcChatConfig from_json(std::string_view json_text);
};

struct NpcChatResult {
    bool ok = true;
    int rounds_completed = 0;
    int text_modals_cancelled = 0;
    int nav_attempts = 0;
    std::string error_code;
    std::string interrupt_reason;
    std::string message;
};

NpcChatResult run_npc_chat(TaskContext& ctx, const NpcChatConfig& cfg);

// ---- 3. 手动抛竿·自动收线 & 防吞食/体力中断重瞄/焕彩解析共享工具 ----

struct CatchOcrInfo {
    std::optional<std::string> name;
    bool is_radiant = false;
    bool has_new_cue = false;
};

// 解析【焕彩】个体标记（严格区分「焕彩」与鱼种固有词「炫彩」，如薄荷炫彩灯鱼不误判）。
bool is_radiant_catch_text(const std::vector<std::string>& texts);
// 检测新图鉴/首次钓获提示词（#1301：已收录鱼种的焕彩个体也会弹出奶油气泡，需显式新图鉴线索才计为新图鉴）。
bool has_new_catch_cue_text(const std::vector<std::string>& texts);
// 识别联机好友/友邻渔获提示（#1092：避免他人钓获气泡在跑鱼后被误计为本人钓获）。
bool is_friend_catch_toast_text(std::string_view text);
bool is_friend_catch_toast_texts(const std::vector<std::string>& texts);
CatchOcrInfo extract_catch_info(const std::vector<std::string>& texts, bool dialogue_only = false);

// 进食前零 OCR 空闲守卫（#52）：确认非大地图、无友邻来电、无对话气泡、非活跃抛线/收线。
bool is_pre_eat_hud_ready(TaskContext& ctx, const ImageView& frame, bool require_idle_hud = true);

// 残留鱼线复核与自动收杆强类型结果：显式区分原本已空闲、收杆成功、收杆失败与中止，
// 杜绝旧 bool 返回值将「尝试收杆但超时未恢复」与「收杆成功」混为一谈。
enum class RetractLineOutcome {
    AlreadyIdle,
    RetractedToIdle,
    RetractFailed,
    Aborted,
};

[[nodiscard]] RetractLineOutcome retract_line_if_active_detailed(
    TaskContext& ctx,
    const ImageView& ref_frame,
    double settle_s = 0.0,
    Image* out_live_frame = nullptr,
    int max_attempts = 3);

// 体力中断时二次核验鱼线是否仍在水中，仅确认激活并成功恢复空闲时返回 true（避免零体力空挥二次误抛）。
bool retract_if_line_still_active(TaskContext& ctx,
                                  const ImageView& ref_frame,
                                  double settle_s = 0.18,
                                  Image* out_live_frame = nullptr,
                                  int max_attempts = 3);

// 带空闲预检与 0.12s 稳定复查的防吞食补食入口（#52）。
AutoEatResult run_safe_eat_guarded(TaskContext& ctx,
                                   const AutoEatConfig& cfg,
                                   bool force_attempt = false,
                                   double pre_eat_timeout_s = 2.6,
                                   double pre_eat_settle_s = 0.12,
                                   bool* out_pre_check_blocked = nullptr);

enum class AimCastStatus {
    HitCast,
    Released,
    Clamped,
    Cancelled,
    CastRejected,
    CompetitorAborted,
    StaminaExhausted,
    Stopped,
    CaptureFailed,
};

struct FishTrajectorySample {
    double t_s = 0.0;
    double x = 0.0;
    double y = 0.0;
};

// 鱼影 2D 鱼身轨迹追踪与低延迟鱼身补偿预判器：
// - 维护滑动观测窗口（至多 6 帧 / 1.4s），用时间指数加权回归估计平滑鱼身速度 (vx, vy) 与转向加速度 (ax, ay)；
// - 鱼影急停/掉头（速度点积 < 0）立即清零陈旧动量，不拖尾过冲；
// - 丢检/被浮标遮挡帧按衰减速度线性外推鱼身中心位置；
// - 严格以鱼身中心为基准做小幅响应延迟补偿（限幅 <=28px），绝不超前鱼头落入空水。
class FishTrajectoryTracker {
public:
    void reset(double now_s, double x, double y, double scale = 1.0);
    void seed_velocity(double vx, double vy, double scale = 1.0);
    void blend_velocity(double vx, double vy, double alpha, double scale = 1.0);
    void observe(double now_s, double x, double y, double scale = 1.0);
    void note_miss();

    bool initialized() const { return has_obs_; }
    int observation_count() const { return obs_count_; }
    double vx() const { return vx_; }
    double vy() const { return vy_; }
    double ax() const { return ax_; }
    double ay() const { return ay_; }
    double speed() const { return std::hypot(vx_, vy_); }

    std::pair<double, double> predict_position(double now_s, double scale = 1.0) const;
    std::pair<double, double> predict_intercept(double now_s,
                                                Point bobber_xy,
                                                double scale = 1.0,
                                                double reticle_speed_720 = 260.0) const;

private:
    std::vector<FishTrajectorySample> history_;
    bool has_obs_ = false;
    int obs_count_ = 0;
    int miss_streak_ = 0;
    double last_t_ = 0.0;
    double last_x_ = 0.0;
    double last_y_ = 0.0;
    double vx_ = 0.0;
    double vy_ = 0.0;
    double ax_ = 0.0;
    double ay_ = 0.0;
};

struct AimCastOutcome {
    AimCastStatus status = AimCastStatus::Cancelled;
    bool cast_released = false;
    bool hit_fish = false;
    bool clamped = false;
    bool cancelled = false;
    bool cast_rejected = false;
    bool invalid_knob_early_abort = false;
    bool dashed_aborted = false;
    bool competitor_aborted = false;
    bool stamina_exhausted = false;
    Point final_bobber{};
    Point final_fish{};
    // 闭环物理朝向传感器：记录零杆输入时首次检出的默认抛竿白圈与同帧鱼位（反映角色真实 3D 面朝方向与镜头平移）。
    std::optional<Point> initial_bobber;
    std::optional<Point> initial_fish;
    Image last_frame;
};

struct CastBodyPreAlignOutcome {
    bool aligned_pushed = false;
    bool stepped_back_from_near_deadzone = false;
    double fish_screen_deg = 0.0;
    double heading_diff_deg = 0.0;
    double push_duration_s = 0.0;
    double new_body_heading_screen_deg = 0.0;
};

// 按下抛竿前强制身体朝向预对准门禁（#712）：
// - 当 |θ_fish - ψ_body| > 45° 或 force_align=true（红球早停重对准）时短推左摇杆 0.08–0.12s 转向面对鱼影，根治背身/侧身死锁干沙红叉；
// - adjust_too_close_sector=true 且鱼影落在近距盲区（d < 145px，低于 d_min=173px）时，略退一步并回身面向鱼影。
CastBodyPreAlignOutcome ensure_body_facing_fish_before_cast(
    TaskContext& ctx,
    VirtualJoystick& stick,
    Point fish_xy,
    double body_heading_screen_deg = 0.0,
    bool mid_oblique_pitch = false,
    bool adjust_too_close_sector = false,
    bool force_align = false);

// 实心白圈正盖鱼身 (<=45px) 且 ONNX 实时确认实心命中 (solid>=85%) 时的有界遮挡豁免判定（<=3.0s 且 <=10 次漏检）。
inline bool should_exempt_solid_occlusion(bool ai_used,
                                          double p_solid,
                                          double d_body_720,
                                          double obs_age_s,
                                          int fish_miss_ticks) {
    return ai_used && (p_solid >= 0.85) && (d_body_720 <= 45.0) &&
           (obs_age_s >= 0.0) && (obs_age_s <= 3.0) && (fish_miss_ticks <= 10);
}

// 瞄准期局部裁窗鱼影检测回调：接收原图帧与 720p 尺度约 300x300 局部窗口 Rect，返回原图坐标系鱼影列表。
using LocalFishDetectFn = std::function<std::vector<FishShadow>(const ImageView&, const Rect&)>;

// 构造海岸场景专用的瞄准期局部裁窗检测回调（直接复用定点/停步缓存纯海面、码头与浅滩/沙滩排斥掩膜，零重跑 coastal_seg）。
LocalFishDetectFn make_coastal_local_fish_detect_fn(const CoordMapper& mapper,
                                                    const OceanSegmentResult& cached_ocean,
                                                    const FishDetectorOnnx* fish_onnx,
                                                    std::string_view target_quality = "all",
                                                    const ImageView& pier_mask_small = {},
                                                    double water_tol_px_720 = 6.0,
                                                    const ImageView& exclusion_mask_small = {});

// 构造通用缓存水域掩膜的瞄准期局部裁窗检测回调（供定点钓鱼运河/内陆河塘零重跑分割复用，
// 保持原场景过滤参数且严禁触发海面青色补水）。
LocalFishDetectFn make_water_mask_local_fish_detect_fn(
    const CoordMapper& mapper,
    const ImageView& water_mask_small,
    const FishDetectorOnnx* fish_onnx,
    std::string_view target_quality = "all",
    const ImageView& pier_mask_small = {},
    double water_tol_px_720 = 12.0,
    const LocalFishCropFilterOptions& filter_opts = {});

// 判断当前上下文是否具备有效浮标瞄准检测能力（真实模板就绪或离线测试注入检测钩子）。
bool has_effective_bobber_detector(const TaskContext& ctx) noexcept;

struct AimLocalCropMatchResult {
    std::optional<FishShadow> matched;
    std::optional<Rect> crop_roi;
    bool used_local_crop = false;
    bool fell_back_to_full = false;
    bool fallback_due_to_edge = false;
};

// 瞄准期 Coarse-to-Fine 局部裁窗追踪：已知上一帧目标位置且置信可靠时围绕 pred_xy 裁取局部窗口检测匹配；
// 失锁或目标逼近窗口边缘（触边）时即刻无感回退 full_detect_fn 全海面 ROI 复检。
AimLocalCropMatchResult detect_aim_fish_coarse_to_fine(
    const ImageView& frame_bgr,
    Point pred_xy,
    Point bobber_xy,
    BobberState bobber_state,
    double frame_s,
    double match_radius_px,
    bool allow_local_crop,
    const LocalFishDetectFn& local_detect_fn,
    const std::function<std::vector<FishShadow>(const ImageView&)>& full_detect_fn,
    double window_px_720 = 300.0,
    double edge_margin_px_720 = 32.0);

// 闭环浮标瞄准抛竿（v0.2.0 增强：显式回报瞄准中体力耗尽，支持长按期间局部裁窗/全视野重检鱼影、卡尔曼游速融合、4 套抛竿策略与可选松手前复核）。
AimCastOutcome aim_and_cast_reticle_guarded(
    TaskContext& ctx,
    Point target_xy,
    double fallback_hold_s,
    double timeout_s,
    bool strict_hit,
    bool cancel_down,
    OceanSide coast_side = OceanSide::None,
    bool guard_competitor = false,
    const ImageView& canal_mask_small = {},
    const std::function<std::vector<FishShadow>(const ImageView&)>& live_fish_detect_fn = {},
    std::optional<std::pair<double, double>> initial_fish_velocity = std::nullopt,
    CastStrategy cast_strategy = CastStrategy::V040Adaptive,
    const LocalFishDetectFn& local_fish_detect_fn = {},
    const std::function<bool(const ImageView&, Point)>& authorize_release = {},
    bool use_onnx = true,
    std::optional<Point> player_feet = std::nullopt,
    bool coastal_patrol = false);

inline constexpr double kReacquireFishRadiusPx720 = 145.0;

struct ReacquiredFish {
    FishShadow fish{};
    Image frame;
};

// 补食/收竿后在原地最多 3 帧 @ 150ms 内重锁距原鱼影中心 <=145px 且品质匹配的鱼影（#53）。
std::optional<ReacquiredFish> reacquire_nearby_fish(
    TaskContext& ctx,
    const FishShadow& original_target,
    const std::function<std::vector<FishShadow>(const ImageView&)>& detect_fn,
    const Image* first_frame = nullptr,
    double search_radius_px_720 = kReacquireFishRadiusPx720,
    int max_frames = 3,
    double interval_s = 0.15);

struct AutoReelConfig {
    int max_catches = 0; // [0, 200], 0=持续监听直至停止
    bool auto_eat = true;
    bool auto_refill_food_bag = false;
    bool ocr_catch_name = true;
    RadiantScreenshotConfig radiant_screenshot{};
    bool gentle_redline = true;
    bool use_knock_audio = true;
    double reel_timeout_s = 60.0; // [15.0, 120.0] 咬钩后拉鱼收线超时
    double max_idle_s = 0.0; // 单测可用，0=无上限

    static AutoReelConfig from_json(std::string_view json_text);
};

FixedFishingResult run_auto_reel(TaskContext& ctx, const AutoReelConfig& cfg);

// ---- 4. 巡逻钓鱼 / 赶海 / 自动信标寻路 ----
enum class PatrolSprintMode {
    Off,
    Smart,
    Always,
};

inline const char* patrol_sprint_mode_name(PatrolSprintMode mode) {
    switch (mode) {
        case PatrolSprintMode::Off: return "off";
        case PatrolSprintMode::Smart: return "smart";
        case PatrolSprintMode::Always: return "always";
    }
    return "always";
}

inline bool try_parse_patrol_sprint_mode(std::string_view raw, PatrolSprintMode& out) {
    std::string norm;
    norm.reserve(raw.size());
    for (unsigned char ch : raw) {
        if (ch >= 'A' && ch <= 'Z') {
            norm.push_back(static_cast<char>(ch - 'A' + 'a'));
        } else {
            norm.push_back(static_cast<char>(ch));
        }
    }
    if (norm == "off") {
        out = PatrolSprintMode::Off;
        return true;
    }
    if (norm == "smart") {
        out = PatrolSprintMode::Smart;
        return true;
    }
    if (norm == "always") {
        out = PatrolSprintMode::Always;
        return true;
    }
    return false;
}

struct PierBypassTuningConfig {
    // 1) 纯代码纹理门限（零额外 ONNX 模型）：剔除光滑湿沙滩误报，保留有木板缝/立柱/阴影的真实木码头。
    bool texture_filter_enabled = true;
    int texture_grad_thr = 10;              // [2, 60] 320x180 亮度 L1 梯度阈值 |dx|+|dy|
    double texture_min_grad_ratio = 0.06;   // [0.0, 0.80] 连通域内高梯度像素最低占比（保留傍晚平滑木斜坡，滤掉光滑湿滩）
    int texture_min_comp_area_720 = 3500;   // [500, 30000] 过滤后保留的最小连通域 720p 面积

    // 2) 移动端木码头触发门限（区分浅滩珊瑚区与普通沙滩岸线）。
    double tidal_ratio_guard = 0.25;        // [0.05, 0.90]
    int tidal_ahead_min_px = 60000;         // [4000, 120000]
    int tidal_feet_min_px = 22000;          // [2000, 60000]
    int under_feet_min_px = 10000;          // [1500, 50000]
    int eff_feet_min_px = 20000;            // [1500, 50000]
    int eff_feet_front_min_px = 12000;      // [1000, 40000]
    int ahead_min_px = 15000;               // [4000, 80000]
    int total_min_px = 22000;               // [6000, 120000]
    int total_ahead_min_px = 12500;         // [2000, 60000]

    // 3) 陆侧一次性绕桥执行预算与内陆墙早停阈值。
    double phase1_deadline_s = 9.5;         // [3.0, 30.0]
    double phase1_wide_deadline_s = 16.0;   // [5.0, 40.0]
    double phase1_wide_blind_s = 5.5;       // [1.0, 15.0]
    double phase2_deadline_s = 5.5;         // [2.0, 20.0]
    double phase2_wide_deadline_s = 8.0;    // [2.0, 25.0]
    double step_mag = 1.0;                  // [0.45, 1.0]
    double inland_grass_abort = 0.85;       // [0.05, 0.85]
    double inland_snow_abort = 0.26;        // [0.05, 0.85]
    double inland_sand_floor = 0.02;        // [0.0, 0.40]
    double inland_low_sand_grass_abort = 0.70; // [0.02, 0.70]
    double inland_low_sand_snow_abort = 0.12;  // [0.02, 0.70]

    // 4) 纯视角转向（固定左摇杆恒定海侧斜角，基于纯深海区边界线实时微调镜头偏航，贴紧深海碰撞体墙）。
    bool pure_yaw_steer_enabled = true;
    double pure_yaw_hug_walk_deg = 22.0;       // [0.0, 45.0] 恒定向深海侧顶前斜角（度，顶紧深海碰撞体线推进）
    double pure_yaw_aw_turn_thresh = 0.38;     // [0.08, 0.65] 正前方深海占比超限即向陆顺弯（防卡深海直角）
    double pure_yaw_target_offset_px = 0.0;    // [0.0, 90.0] 紧贴纯深海区目标水岸距（越小越紧贴深海边）
    double pure_yaw_target_ocean_ratio = 0.48; // [0.15, 0.55] 视野内目标深海斜侧面积占比（满足钓鱼模型视野）
    double pure_yaw_k_bearing = 0.60;          // [0.1, 4.0] 深海区边切向方位角增益 (px/deg)
    double pure_yaw_k_dist = 0.25;             // [0.05, 2.0] 深海水岸距误差增益 (px/px)
    double pure_yaw_k_ocean = 65.0;            // [0.0, 300.0] 深海面积占比误差增益 (px/ratio)
    double pure_yaw_max_dx = 20.0;             // [8.0, 110.0] 直线巡航单拍最大视角转向 (px，深海直角自适应放宽至22px)
    double pure_yaw_max_inland_dx = 11.0;      // [0.0, 80.0] 非前水墙时向陆最大转向 (px)

    // 4b) 原地 180° 掉头参数（热更新可调，适配真机/模拟器不同灵敏度，避免撞边界 20° 早退）。
    double uturn_min_turn_px = 640.0;          // [300.0, 1400.0] 视觉伺服最小掉头像素
    double uturn_fallback_yaw_px = 760.0;      // [450.0, 1800.0] 无海/盲区原地 180° 强制补转像素
    int phase1_clear_total_max_px = 5000;      // [1000, 40000] Phase 1 清桥最大残余总木板像素（防未过斜坡提前向海回切踩桥）
    int phase1_clear_side_max_px = 1500;       // [500, 20000] Phase 1 清桥最大残余侧前木板像素

    // 4c) 0.3.7 极速精准抛竿热更新微调参数（可选字段，所有策略共用安全默认值，绝不破坏既有 schema）。
    double v037_first_jump_frac = 0.88;        // [0.50, 0.96] 首跳阻尼比例（热更新可下调防过冲甩飞）
    double v037_min_solid_conf = 0.48;         // [0.40, 0.85] 实线框最小置信度（热更新可上调拦截反光误判）
    double v037_occluded_max_dist_720 = 48.0;  // [18.0, 140.0] 遮挡豁免最大允许距鱼心距离（由 135 收紧至 56，严禁远距盲抛）
    bool v037_require_real_fish_obs = false;   // 是否强制要求按下后观测到真实鱼影才允许遮挡放行（热更新可开启）
    double v037_release_max_drift_720 = 22.0;  // [4.0, 36.0] 松手刹车最大允许帧间漂移（防滑行途中抬指甩飞）
    double v037_nudge_settle_s = 0.05;         // [0.04, 0.30] 收心推杆后等待管线落地的最小窗口
    double v037_release_max_dist_720 = 42.0;   // [12.0, 60.0] 收心后允许松手的最大距鱼心距离（超限严禁贯通强抛）
    double v037_micro_sweep_step_720 = 22.0;   // [6.0, 30.0] 近距十字微扫步长（热更新可收紧）

    // 5) 热更新外部 JSON 文件路径（为空时 Android 端自动检测 /data/local/tmp/petit_pier_tuning.json）。
    std::string tuning_file;
    bool has_inline_override = false;
    std::string inline_override_json;
};

PierBypassTuningConfig resolve_effective_pier_tuning(const PierBypassTuningConfig& cfg,
                                                     std::string* out_source = nullptr,
                                                     const ResourceResolver* resolver = nullptr);

struct PatrolFishingConfig {
    int max_catches = 0;              // 0=不限（已由自定义停止条件接管；单测可显式指定正整数）
    double patrol_minutes = 0.0;      // 0=不限/24h兜底（已由自定义停止条件接管；单测可显式指定正数）
    std::string patrol_mode = "loop";  // "loop" | "one_way"
    std::string nav_mode = "coastal_visual"; // "coastal_visual" | "river_visual" | "map_patrol" | "white_line"
    std::string shore_mode = "contour_2d"; // "contour_2d" (默认 2D 等高线纯追踪) | "legacy_1d"
    std::string route_material = "white_line"; // nav_mode=="white_line" 时沿线材质
    std::string custom_hsv;
    int sunrise = 420;
    int sunset = 960;
    CastStrategy cast_strategy = CastStrategy::V040Adaptive;
    bool motion_lead = false;            // #884 甩狙 2.0 鱼影运动预判开关（默认关闭）
    bool auto_calibrate_reticle = true;  // #887 独立标定瞄准首次自动标定开关（默认开启）
    bool reticle_motion_lead = true;     // #887 独立标定瞄准移动鱼影提前量开关（默认开启）
    std::string target_quality = "all";
    bool avoid_competition = true;
    bool auto_eat = true;
    bool auto_refill_food_bag = false;
    // #933 海岸钓鱼食物耗尽时自动触发格连采购+便携厨具烹饪补给（默认关闭）
    bool auto_resupply_food = false;
    std::string resupply_recipe = "肉饼蒸蛋";
    bool has_explicit_resupply_recipe = false;
    int resupply_shop_loops = 10;          // [1, 50]
    std::string resupply_max_quality = "blue";
    int max_resupplies = 3;                // [1, 10]
    bool auto_claim_footprints = true;
    FootprintsScheduleConfig footprints_schedule{};
    bool custom_stop = false;
    int custom_target_catches = 0;            // 0 = 不限
    double custom_max_duration_minutes = 0.0; // 0 = 不限
    bool ocr_catch_name = true;
    RadiantScreenshotConfig radiant_screenshot{};
    bool gentle_redline = true;
    bool use_knock_audio = true;
    bool use_onnx = true;
    bool patrol_only = false;          // 仅执行海岸来回巡逻绕障测试，不掏竿也不钓鱼
    double bite_timeout_s = 20.0;      // [8.0, 40.0] 抛钩等咬超时（黄钩咬钩图标出现前）
    double reel_timeout_s = 60.0;      // [15.0, 120.0] 咬钩后拉鱼收线超时
    double offset_px_720 = 165.0;
    double contour_offset_px_720 = 55.0; // 2D 等高线模式基准离岸距离（默认 55px，障碍撞击后 +65px）
    // 统一地图寻路起步开关：开启时先用地图导航到开始点（或海边子配置），抵达后立即停止地图寻路交由 nav_mode 接管。
    bool map_nav_to_start = true;
    // 子开关：站在开始点上运行一次自动开图识位保存为本任务开始点，完成后由 App 自动关闭。
    bool init_start_point = false;
    // 子配置：寻路检查点密度（"low" | "medium" | "high"），控制中途打开 M 图校准频率。
    std::string map_checkpoint_density = "medium";
    // 子配置：地图寻路前往开始点/海边的单次超时时间（秒，范围 15..600，默认 90）。
    double map_nav_timeout_s = 90.0;
    // 兼容内部/单测布尔锁：false 时强制零开图。
    bool use_map = true;
    // true 时巡逻满推摇杆自动通过右下角跑步图标黄光闭环维持疾跑；false 时全程不点击疾跑按钮。
    bool continuous_sprint = true;
    // 上游 #507 鱼塘沿线可选直道自动疾跑开关（独立于海岸遗留 continuous_sprint/sprint_mode 覆写，默认关闭）。
    bool enable_sprint = false;
    // SP-02 三态跑步设置："smart"（智能疾跑） / "always"（持续疾跑） / "off"（不疾跑）。
    // 未显式指定 sprint_mode 时向后兼容按 continuous_sprint 推导（true->Always，false->Off）。
    PatrolSprintMode sprint_mode = PatrolSprintMode::Always;
    bool sprint_mode_explicit = false;
    bool use_cached_map = true;
    std::string island_id;
    bool auto_nav_to_coast = true; // 「启用地图寻路到开始点」的子配置：不在海边时优先自动寻路到海边
    bool enable_visit_unstuck = false;
    std::string visit_star_code;
    // 海岸巡逻长时间无鱼获自动停止阈值（分钟，默认 5；0 关闭；纯巡逻模式不生效）。
    int no_catch_stop_minutes = 5;
    // 巡逻/寻路途中碰到右下角黄色跳跃图标时是否自动按跳（默认关闭）。
    bool auto_jump = false;
    // 木码头纹理过滤与一次性绕桥热更新参数配置（支持 inline JSON 与 /data/local/tmp/petit_pier_tuning.json 热覆盖）。
    PierBypassTuningConfig pier_tuning{};

    bool effective_map_nav_to_start() const { return use_map && map_nav_to_start; }
    bool effective_use_map() const { return use_map && (map_nav_to_start || nav_mode == "map_patrol"); }
    PatrolSprintMode effective_sprint_mode() const {
        if (sprint_mode_explicit) return sprint_mode;
        if (!continuous_sprint) return PatrolSprintMode::Off;
        return (sprint_mode == PatrolSprintMode::Smart) ? PatrolSprintMode::Smart : PatrolSprintMode::Always;
    }
    bool effective_continuous_sprint() const { return effective_sprint_mode() != PatrolSprintMode::Off; }
    bool effective_smart_sprint() const { return effective_sprint_mode() == PatrolSprintMode::Smart; }
    bool effective_always_sprint() const { return effective_sprint_mode() == PatrolSprintMode::Always; }
    bool effective_use_cached_map() const { return effective_use_map() && use_cached_map; }
    bool effective_auto_nav_to_coast() const { return effective_map_nav_to_start() && auto_nav_to_coast; }
    bool effective_auto_claim_footprints() const { return patrol_only ? false : auto_claim_footprints; }
    int effective_max_catches() const {
        if (patrol_only) return 0;
        return custom_stop ? custom_target_catches : max_catches;
    }
    int effective_patrol_seconds() const {
        const double eff_min =
            custom_stop
                ? ((custom_max_duration_minutes > 0.0) ? custom_max_duration_minutes : kUnboundedStopMinutes)
                : ((patrol_minutes > 0.0) ? patrol_minutes : kUnboundedStopMinutes);
        const long long sec = std::llround(eff_min * 60.0);
        if (sec < 6) return 6;
        if (sec > 86400) return 86400;
        return static_cast<int>(sec);
    }
    int effective_no_catch_stop_seconds() const {
        if (patrol_only || no_catch_stop_minutes <= 0) return 0;
        const int clamped = (no_catch_stop_minutes > 999) ? 999 : no_catch_stop_minutes;
        return clamped * 60;
    }

    static PatrolFishingConfig from_json(std::string_view json_text, double default_offset = 165.0);
};

// 海岸巡逻有效无鱼获计时器：
// - 自动剔除暂停、加载、脱卡、重连等非有效钓鱼耗时（支持嵌套暂停作用域与外部累计暂停同步）；
// - 仅在真正成功钓获上鱼（或深度脱卡重新锁岸）后 reset；发现鱼影、空竿、逃脱均不重置。
class CoastalNoCatchTimer {
public:
    class ScopedPause {
    public:
        ScopedPause() = default;
        ScopedPause(CoastalNoCatchTimer& timer, double now_s, const IClock* clk = nullptr) noexcept
            : timer_(&timer), clock_(clk) {
            timer_->pause(now_s);
        }
        ~ScopedPause() noexcept { resume(); }
        ScopedPause(ScopedPause&& o) noexcept : timer_(o.timer_), clock_(o.clock_) {
            o.timer_ = nullptr;
            o.clock_ = nullptr;
        }
        ScopedPause& operator=(ScopedPause&& o) noexcept {
            if (this != &o) {
                resume();
                timer_ = o.timer_;
                clock_ = o.clock_;
                o.timer_ = nullptr;
                o.clock_ = nullptr;
            }
            return *this;
        }
        ScopedPause(const ScopedPause&) = delete;
        ScopedPause& operator=(const ScopedPause&) = delete;

        void resume(double now_s) noexcept {
            if (timer_ != nullptr) {
                timer_->resume(now_s);
                timer_ = nullptr;
                clock_ = nullptr;
            }
        }
        void resume() noexcept {
            if (timer_ != nullptr) {
                const double t = (clock_ != nullptr) ? clock_->now_s() : timer_->pause_started_s_;
                timer_->resume(t);
                timer_ = nullptr;
                clock_ = nullptr;
            }
        }

    private:
        CoastalNoCatchTimer* timer_ = nullptr;
        const IClock* clock_ = nullptr;
    };

    void start(double now_s, double timeout_s) noexcept {
        started_ = true;
        timeout_s_ = (timeout_s > 0.0) ? timeout_s : 0.0;
        anchor_s_ = now_s;
        excluded_s_ = 0.0;
        pause_depth_ = 0;
        pause_started_s_ = now_s;
        last_external_paused_total_s_ = 0.0;
    }

    void reset(double now_s) noexcept {
        if (!started_) return;
        anchor_s_ = now_s;
        excluded_s_ = 0.0;
        if (pause_depth_ > 0) {
            pause_started_s_ = now_s;
        }
    }

    void pause(double now_s) noexcept {
        if (!started_) return;
        if (pause_depth_ == 0) {
            pause_started_s_ = now_s;
        }
        ++pause_depth_;
    }

    void resume(double now_s) noexcept {
        if (!started_ || pause_depth_ == 0) return;
        --pause_depth_;
        if (pause_depth_ == 0) {
            const double delta = now_s - pause_started_s_;
            if (delta > 0.0) {
                excluded_s_ += delta;
            }
        }
    }

    void deduct(double delta_s) noexcept {
        if (!started_ || delta_s <= 0.0) return;
        if (pause_depth_ == 0) {
            excluded_s_ += delta_s;
        }
    }

    // 同步外部单调累计暂停秒数（如 RouteMetrics::paused_s()），仅扣减增量且在本地暂停期间不重复叠加。
    void sync_external_paused_total(double external_paused_total_s) noexcept {
        if (!started_ || external_paused_total_s <= last_external_paused_total_s_) return;
        const double delta = external_paused_total_s - last_external_paused_total_s_;
        last_external_paused_total_s_ = external_paused_total_s;
        if (pause_depth_ == 0 && delta > 0.0) {
            excluded_s_ += delta;
        }
    }

    ScopedPause pause_scope(const IClock* clk) noexcept {
        const double now_s = (clk != nullptr) ? clk->now_s() : pause_started_s_;
        return ScopedPause(*this, now_s, clk);
    }

    bool enabled() const noexcept { return started_ && timeout_s_ > 0.0; }
    bool is_paused() const noexcept { return pause_depth_ > 0; }
    double timeout_s() const noexcept { return timeout_s_; }

    double excluded_s(double now_s) const noexcept {
        if (!started_) return 0.0;
        double total = excluded_s_;
        if (pause_depth_ > 0 && now_s > pause_started_s_) {
            total += (now_s - pause_started_s_);
        }
        return total;
    }

    double elapsed_s(double now_s) const noexcept {
        if (!started_) return 0.0;
        const double raw = now_s - anchor_s_;
        const double eff = raw - excluded_s(now_s);
        return (eff > 0.0) ? eff : 0.0;
    }

    bool expired(double now_s) const noexcept {
        return enabled() && elapsed_s(now_s) >= timeout_s_;
    }

private:
    bool started_ = false;
    double timeout_s_ = 0.0;
    double anchor_s_ = 0.0;
    double excluded_s_ = 0.0;
    double pause_started_s_ = 0.0;
    unsigned pause_depth_ = 0;
    double last_external_paused_total_s_ = 0.0;
};

struct PatrolFishingResult {
    bool ok = true;
    int total_catches = 0;
    int new_catches = 0;
    int fish_sighted = 0;
    int casts_attempted = 0;
    int bite_timeouts = 0; // 抛钩等咬超时（未出现黄钩咬钩图标）
    int reel_timeouts = 0; // 咬钩后拉鱼收线超时
    int escaped = 0;       // 断线或未确认渔获脱钩
    int turnarounds = 0;
    int obstacle_bypasses = 0;
    int obstacle_bypass_attempts = 0;
    int competitor_switches = 0;
    int red_events = 0;
    int eat_attempts = 0;
    int footprints_claimed = 0;
    std::map<std::string, int> harvest_counts;
    std::string summary;
    std::string error_code;
    std::string interrupt_reason;
    std::string message;
    int radiant_catches = 0;
};

struct PiConfigStampInfo {
    bool present = false;
    int schema_version = 1;
    std::string session_id;
    std::string task_instance_id;
    std::string task_name;
    std::string entry_node;
    std::string action;
    int sequence = 0;
    std::string config_hash;
    std::string semantic_hash;
    std::optional<bool> require_patrol_only;
};

struct PatrolConfigValidationResult {
    bool ok = true;
    PatrolFishingConfig config{};
    PiConfigStampInfo stamp{};
    std::string reject_code;
    std::string reject_reason;
    std::string canonical_actual_values_json;
    std::string semantic_hash;
};

struct PatrolConfigRuntimeMeta {
    bool coastal_seg_ready = false;
    int contour_offset_px_720 = 55;
    std::string touch_backend;
};

// S1 规范化语义子集（16 键 ASCII 升序紧凑 JSON，零浮点）与 UTF-8 小写 SHA-256。
std::string sha256_hex_lower(std::string_view data);
std::string format_patrol_semantic_values_json(const PatrolFishingConfig& cfg,
                                               std::string_view action_name = "PetitCoastalFishing");
PatrolConfigValidationResult parse_and_validate_patrol_fishing_config(
    std::string_view json_text,
    double default_offset = 165.0,
    std::string_view action_name = "PetitCoastalFishing");
std::optional<std::string> format_patrol_config_ack_v2_line(
    const PatrolConfigValidationResult& validation,
    std::string_view action_name = "PetitCoastalFishing",
    const PatrolConfigRuntimeMeta* runtime_meta = nullptr);
bool emit_patrol_config_ack_v2(const TaskContext& ctx,
                               const PatrolConfigValidationResult& validation,
                               std::string_view action_name = "PetitCoastalFishing",
                               const PatrolConfigRuntimeMeta* runtime_meta = nullptr);
PatrolFishingResult run_coastal_fishing_from_json(
    TaskContext& ctx,
    std::string_view json_text,
    double default_offset = 165.0,
    std::string_view action_name = "PetitCoastalFishing",
    const PatrolConfigRuntimeMeta* runtime_meta = nullptr);

namespace detail {
// 掉头 fallback 若没转够 3 个 220px 水平步（≈160°），锁到的仍是原侧海面；
// 此处集中判定，避免零旋转预检再次制造假成功。
inline bool scan_ocean_hit_allowed(bool require_turn, int horizontal_steps, double ratio, double immediate_min) {
    if (ratio < immediate_min) return false;
    return !require_turn || horizontal_steps >= 3;
}

// 绕码头/深内陆绕桥实时内陆草地/雪地早停判定（豁免赶海浅滩与清晰可见海面，防止冲进果树草地纵深）。
bool should_abort_inland_bypass_for_terrain(const ImageView& frame_bgr,
                                            const CoastalSceneSegment& scene,
                                            double effective_ocean_ratio,
                                            bool blind_bridge_mode = false);

// 平视/抬头扫海的地平线远海 + 下方紧邻暖沙滩结构化评估结果（严格区分纯蓝天与真实远海沙滩）。
struct HorizonCoastCandidate {
    double score = 0.0;
    double horizon_ocean_ratio = 0.0;
    double supported_ocean_cols = 0.0;
    double open_beach_cols = 0.0;
    bool has_horizon_ocean = false;
    bool has_open_beach_band = false;
    double ocean_center_x_norm = 0.5;
};

HorizonCoastCandidate evaluate_horizon_coast_candidate(const ImageView& bgr_frame,
                                                       const CoastalSceneSegment& scene,
                                                       const CoordMapper* mapper = nullptr);
} // namespace detail

PatrolFishingResult run_coastal_fishing(TaskContext& ctx, const PatrolFishingConfig& cfg);
PatrolFishingResult run_river_fishing(TaskContext& ctx, const PatrolFishingConfig& cfg);
PatrolFishingResult run_bazaar_bridge_fishing(TaskContext& ctx, const PatrolFishingConfig& cfg);

struct CoastalPickupConfig {
    std::string filter_mode = "shell_coral"; // "all"|"shell_coral"|"shell"|"coral"|"none"
    bool block_snowball = true;
    std::string patrol_mode = "loop";        // "loop"|"one_way"
    std::string nav_mode = "hybrid_pd_map";  // "hybrid_pd_map" | "coastal_visual" | "map_patrol" | "white_line"
    bool auto_generate_hybrid_route = true;  // map_patrol / hybrid_pd_map 启动是否自动排序环岛真浅滩
    std::string route_material = "white_line";
    std::string custom_hsv;
    int sunrise = 420;
    int sunset = 960;
    double patrol_minutes = 5.0;
    double interval_minutes = 30.0;
    int max_cycles = 1;                      // [0, 50], 0=循环直至停止
    bool enable_tongs = true;
    bool auto_eat = true;
    bool auto_sprint = true;
    double beach_offset_px_720 = 225.0;
    bool map_nav_to_start = true;
    bool init_start_point = false;
    std::string map_checkpoint_density = "medium"; // "low" | "medium" | "high"
    double map_nav_timeout_s = 90.0;               // [15, 600] 地图寻路超时（秒）
    bool use_cached_map = true;
    std::string island_id;
    bool auto_nav_to_coast = true; // 「启用地图寻路到开始点」的子配置：不在海边时优先自动寻路到海边
    bool enable_visit_unstuck = false;
    std::string visit_star_code;

    bool shell_coral_pickup_enabled() const noexcept {
        return nav_mode != "coastal_visual" && filter_mode != "none" && filter_mode != "off";
    }

    static CoastalPickupConfig from_json(std::string_view json_text);
};

// 运行期单一事实源：纯 P/PD（coastal_visual）强制禁捡贝壳与珊瑚枝；其余模式按 filter_mode != "none" 决定。
inline bool is_shell_coral_pickup_enabled(const CoastalPickupConfig& cfg) noexcept {
    return cfg.shell_coral_pickup_enabled();
}

struct CoastalPickupResult {
    bool ok = true;
    int cycles_completed = 0;
    int items_picked = 0;
    int shells_picked = 0;
    int corals_picked = 0;
    int tongs_caught = 0;
    int radiant_catches = 0;
    int new_catches = 0;
    int shoals_swept = 0;
    int snowballs_blocked = 0;
    int pier_npc_avoided = 0;
    int water_evades = 0;
    int turnarounds = 0;
    std::map<std::string, int> harvest_counts;
    std::string error_code;
    std::string interrupt_reason;
    std::string message;
};

CoastalPickupResult run_coastal_pickup(TaskContext& ctx, const CoastalPickupConfig& cfg);

struct AutoNavigateConfig {
    std::string target_name;
    double timeout_s = 120.0; // [15, 600]
    bool allow_sprint = true;
    bool allow_jump = true;
    std::string target_type = "npc"; // "npc" | "coast"
    bool use_cached_map = true;
    std::string island_id;
    std::string map_checkpoint_density = "medium"; // "low" | "medium" | "high"
    bool auto_open_map_track = true; // NPC 寻路且屏幕上无交互/信标时自动开 M 图追踪

    static AutoNavigateConfig from_json(std::string_view json_text);
};

struct AutoNavigateResult {
    bool arrived = false;
    bool ok = true;
    int jumps = 0;
    int flank_unsticks = 0;
    int pitch_inversions = 0;
    int beacon_hits = 0;
    double elapsed_s = 0.0;
    std::string error_code;
    std::string interrupt_reason;
    std::string message;
};

// 移动端 M 图友邻追踪失败的结构化原因（供找友邻聊天室内首次开图失败快速止损）。
enum class MapTrackingFailure : std::uint8_t {
    None = 0,
    Stopped,
    DialogueOpen,
    InvalidTarget,
    ServiceUnavailableIndoor,
    MapOpenFailed,
    TargetNotFound,
    TrackingStartFailed,
};

// 移动端 M 图友邻追踪：开图 -> 友邻页签 -> 扫描 9 个头像槽匹配名称/别名 -> 点追踪 -> RAII 关闭地图（禁 keyevent 4）。
bool start_mobile_map_tracking(TaskContext& ctx,
                               std::string_view target_name,
                               MapTrackingFailure* out_failure = nullptr);

AutoNavigateResult run_auto_navigate(TaskContext& ctx, const AutoNavigateConfig& cfg);
AutoNavigateResult run_auto_navigate_with_nav(TaskContext& ctx,
                                              const AutoNavigateConfig& cfg,
                                              nav::NavSession* nav_session);

// ---- 5. 常驻探索辅助 / 烹饪 / 拾取 / 捕虫 / 钳子 / 节拍演奏 / UI 诊断 ----
struct ExplorationAssistConfig {
    bool enable_rhythm = true;
    bool enable_rhythm_audio = true; // PR #145：音频识别节奏挑战（不可用或静音时自动回退视觉）
    bool enable_rhythm_free_press = false; // PR #1712：自由按键阶段自动试按提示（默认关闭，优先读任务参数）
    bool has_explicit_rhythm_free_press = false;
    bool enable_dialogue = true;
    bool enable_auto_eat = true;
    bool enable_auto_reel = true;
    bool auto_reel_use_knock_audio = true; // 自动收线接入碰钩声双通道融合（严禁静默自动收竿）
    bool enable_planet_gift = false;       // PR #1871：靠近赠礼台或打开礼物面板后自动赠送友情惊喜礼盒（5s 冷却）
    bool enable_pickup = true;
    bool enable_auto_jump = true;
    bool enable_auto_sprint = false; // 默认关闭（#146 自动疾跑，需与虚拟摇杆外圈协同）
    bool enable_tongs = true;
    bool enable_bug_catch = true;
    bool enable_cooking = true;
    bool enable_crafting = false;
    bool enable_footprints = false;
    bool enable_encyclopedia = false;
    bool block_snowball = true;
    std::string pickup_mode = "tap"; // "tap"（点按，默认）| "hold"（长按采集花卉）| "step_forward"（向前一步砍树拾取）
    bool pickup_allow_pick = true;
    bool pickup_allow_harvest = true; // C++ 默认兼容既有单测；pipeline/interface 默认关闭对齐电脑端
    bool pickup_allow_snowball = false;
    bool pickup_allow_open = false;
    std::string pickup_whitelist;
    std::string pickup_blacklist;
    bool pause_on_choice = true;
    bool dialogue_skip_npc_menu = true; // 自动选择对话选项时避开敏感/功能菜单黑名单（#224/#300）
    std::string dialogue_choice_blacklist;
    double max_minutes = 0.0; // [0, 480], 0=持续
    int max_ticks = 0;        // 仅离线单测限制轮次，0=不限

    static ExplorationAssistConfig from_json(std::string_view json_text);
};

struct ExplorationAssistResult {
    bool ok = true;
    int rhythm_songs = 0;
    int dialogue_actions = 0;
    int dialogue_choice_blocked = 0;
    int dialogue_rebound_blocked = 0;
    int eat_actions = 0;
    int food_bag_misopens = 0;
    bool food_bag_circuit_broken = false;
    int fish_caught = 0;
    int planet_gifts_sent = 0;
    int pickups = 0;
    int pickups_rejected = 0;
    int jumps = 0;
    int auto_sprint_taps = 0;
    int tongs_caught = 0;
    int bugs_caught = 0;
    int cook_actions = 0;
    int craft_actions = 0;
    int footprints_claimed = 0;
    int encyclopedia_claimed = 0;
    std::string error_code;
    std::string interrupt_reason;
    std::string message;
};

ExplorationAssistResult run_exploration_assist(TaskContext& ctx, const ExplorationAssistConfig& cfg);

struct AutoCookingConfig {
    int max_dishes = 20; // [0, 200]
    bool skip_animation = true;
    bool auto_confirm = true;
    double idle_timeout_s = 0.0; // 单测可选

    static AutoCookingConfig from_json(std::string_view json_text);
};

struct AutoCookingResult {
    bool ok = true;
    int dishes_completed = 0;
    int skips = 0;
    int rewards = 0;
    int showcases = 0;
    std::string error_code;
    std::string interrupt_reason;
    std::string message;
};

AutoCookingResult run_auto_cooking(TaskContext& ctx, const AutoCookingConfig& cfg);

struct AutoPickupConfig {
    bool block_snowball = true;
    std::string pickup_mode = "tap"; // "tap" | "hold" | "step_forward"
    bool allow_pick = true;
    bool allow_harvest = true; // C++ 默认兼容既有单测；pipeline/interface 默认关闭对齐电脑端
    bool allow_snowball = false;
    bool allow_open = false;
    std::string whitelist;
    std::string blacklist;
    double max_minutes = 0.0; // [0, 480]
    int max_ticks = 0;

    static AutoPickupConfig from_json(std::string_view json_text);
};

ExplorationAssistResult run_auto_pickup(TaskContext& ctx, const AutoPickupConfig& cfg);

struct YellowCatchTaskConfig {
    int max_catches = 0; // [0, 200]
    bool auto_eat = true;
    double max_minutes = 0.0;
    int max_ticks = 0;
    bool use_cached_map = true;
    std::string island_id;

    static YellowCatchTaskConfig from_json(std::string_view json_text);
};

ExplorationAssistResult run_auto_bug_catch(TaskContext& ctx, const YellowCatchTaskConfig& cfg);
ExplorationAssistResult run_auto_tongs(TaskContext& ctx, const YellowCatchTaskConfig& cfg);

struct AutoRhythmConfig {
    int max_songs = 0;          // [0, 50]
    int replay_bias_ms = -15;   // [-100, 100]
    bool enable_rhythm_audio = true; // PR #145：音频识别节奏挑战（不可用或静音时自动回退视觉）
    bool enable_rhythm_free_press = false; // PR #1712：自由按键阶段自动试按提示（默认关闭）
    bool has_explicit_rhythm_free_press = false;
    double max_wait_s = 0.0;    // 单测可选

    static AutoRhythmConfig from_json(std::string_view json_text);
};

struct AutoRhythmResult {
    bool ok = true;
    int songs_completed = 0;
    int bars_replayed = 0;
    int notes_played = 0;
    std::string error_code;
    std::string interrupt_reason;
    std::string message;
};

AutoRhythmResult run_auto_rhythm(TaskContext& ctx, const AutoRhythmConfig& cfg);

// 星空街市循环节奏挑战（对标上游 PR #992）：自动报名、俯仰标定、展牌视觉寻路、匹配/提前开始、演奏与结算确认闭环。
struct RhythmChallengeConfig {
    int rounds = 2;                      // [1, 9999]
    int interval_s = 60;                 // [1, 9999] 未满员时尝试“提前开始”的间隔（秒）
    int replay_bias_ms = -15;            // [-100, 100]
    bool enable_rhythm_audio = true;     // 音频优先 + 视觉 24 谱面对齐回退
    double pitch_target_u = 0.60;        // 首次报名前固定的镜头归一化俯仰位置
    double pitch_tolerance_u = 0.025;    // 俯仰标定允许误差
    bool skip_pitch_init = false;        // 离线单测可选
    double first_signup_timeout_s = 45.0;
    double next_signup_timeout_s = 100.0;
    double queue_lost_timeout_s = 120.0;
    double settle_timeout_s = 100.0;

    static std::optional<int> parse_positive_1_9999(std::string_view text);
    static RhythmChallengeConfig from_json(std::string_view json_text, std::string* error_out = nullptr);
};

struct RhythmChallengeResult {
    bool ok = true;
    int rounds_completed = 0;
    int rounds_target = 0;
    int bars_replayed = 0;
    int notes_played = 0;
    std::string message;
};

// 从单次全屏 OCR 结果中识别节奏挑战界面状态（对标上游 PR #992 Screen）。
class RhythmChallengeScreen {
public:
    RhythmChallengeScreen(const CoordMapper& mapper, const std::vector<OcrHit>& hits);

    const OcrHit* find_exact_or_sub(std::string_view pattern, const Rect& ref_roi_720) const;
    const OcrHit* find_any(const std::vector<std::string_view>& keywords,
                           const Rect& ref_roi_720,
                           bool exact_match = false) const;

    std::optional<int> seats() const;
    const OcrHit* queue_badge() const;
    bool queued() const;
    const OcrHit* early_vote() const;
    bool result() const;
    bool stage_intro() const;
    bool stage_busy() const;

private:
    struct NormHit {
        std::string text;
        OcrHit box;
    };
    Rect map_ref_roi(const Rect& ref_roi_720) const;

    int frame_w_ = 1280;
    int frame_h_ = 720;
    std::vector<NormHit> hits_;
};

// 检测选中曲目/难度按钮是否呈黄色高亮底色（HSV 黄色占比 > 38%）。
bool is_rhythm_yellow_selected(const ImageView& frame_bgr, const Rect& box);

RhythmChallengeResult run_rhythm_challenge(TaskContext& ctx, const RhythmChallengeConfig& cfg);

struct InspectUiConfig {
    std::string tag = "manual";
    static InspectUiConfig from_json(std::string_view json_text);
};

struct InspectUiResult {
    bool ok = false;
    std::filesystem::path image_path;
    std::filesystem::path report_path;
    int ocr_hits_total = 0;
    std::string message;
};

InspectUiResult run_inspect_ui(TaskContext& ctx, const InspectUiConfig& cfg);

} // namespace petit
