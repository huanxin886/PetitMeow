#pragma once

#include <string_view>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/tasks.hpp"
#include "petit/water_vision.hpp"

namespace petit {

class VirtualJoystick;

// RAII 左摇杆释放守卫：在连续按住推杆（keep_holding=true）路径中确保任意早退/开图前必然松杆。
struct MoveReleaseGuard {
    VirtualJoystick* stick = nullptr;
    bool release_all_contacts = false;

    explicit MoveReleaseGuard(VirtualJoystick* s, bool all = false) noexcept
        : stick(s), release_all_contacts(all) {}
    ~MoveReleaseGuard() noexcept;

    MoveReleaseGuard(const MoveReleaseGuard&) = delete;
    MoveReleaseGuard& operator=(const MoveReleaseGuard&) = delete;

    void dismiss() noexcept { stick = nullptr; }
};

struct DialogueRecoveryResult {
    bool was_blocked = false;    // 首帧是否处于误触发对话 / 呼叫救援 / 来电 / 播报 / 输入弹窗态
    bool recovered = true;       // 未阻塞时为 true；阻塞时表示是否成功退出恢复正常态
    int actions_taken = 0;       // 恢复过程中实际发出的点击次数
    bool relocked_pitch = false; // 退出对话后是否重新压回顶部俯视角
    bool unsafe_blocked = false; // 是否因风控/支付/退出禁词或无法核验模态框安全性而被安全护栏阻断
};

// 检测暖米白居中模态弹窗（文本输入弹窗 / 确认弹窗），排除全屏纯白/浅灰底色误报。
bool is_text_input_modal_open(const ImageView& frame_bgr, const CoordMapper& mapper);

// 拍照模式跨 tick 退出限流预算：防止异常场景下高频振荡狂点右上角。
struct PhotoModeDismissBudget {
    int max_attempts = 3;
    double cooldown_s = 2.0;
    double reset_window_s = 60.0;
    int attempts = 0;
    double last_attempt_s = -1e9;
    bool exhausted_logged = false;
};

// 拍照模式右上角纯白「×」退出按钮统一锚点（720p 实测中心 (1240, 43)，按 TopRight 等比自适应）。
[[nodiscard]] Point photo_mode_exit_point(const CoordMapper& mapper) noexcept;

// 零 OCR 多特征结构指纹检测是否误入「拍照模式」：
// 需同时满足主世界角落 HUD 反向否决 + 四周半透明暗色圆角取景框 + 右侧居中同心圆环快门（含中心深色相机剪影）
// + 右上暗底纯白「×」退出图标 + 非全黑屏；命中经 2 帧确认后点击 photo_mode_exit_point 退回主世界。
bool is_photo_mode_open(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept;
bool dismiss_photo_mode_if_open(TaskContext& ctx,
                                const ImageView& frame_bgr,
                                VirtualJoystick* stick = nullptr,
                                PhotoModeDismissBudget* budget = nullptr);

// 检查底部播报区域 OCR 是否命中「每日星光播报 / 星光播报 / 每日播报 / 嗒啦」等播报关键词（同时排除付费禁词）。
bool has_broadcast_ocr_keyword(TaskContext& ctx, const ImageView& frame);

// 统计栅格中外海/深水格数量（用于识别黄昏误建的零水域废图）。
int count_water_deep_cells(const nav::WeightedTraversableGrid& grid) noexcept;

// 自动将镜头压至顶部全俯视角（真机实测极性：+dy 压向全俯视，-dy 抬向天空）。
bool lock_top_down_pitch(TaskContext& ctx, VirtualJoystick& stick, int passes = 5);

// 检测右下角或右上角的引导/赛季遮罩「跳过」按钮（如沐雪季引导页 (1155,650)），命中返回点击坐标。
std::optional<Point> find_corner_skip_button(TaskContext& ctx, const ImageView& fv);

// 全局误触发对话 / 呼叫救援 / 来电 / 每日星光播报自愈引擎：
// - 未触发任何异常交互态时零额外耗时极速返回 {was_blocked=false, recovered=true}；
// - 检测到异常交互态时：释放摇杆 -> 优先挂断来电/点「取消/再见」-> 纯剧情无退出词分支避开危险词点最底部安全胶囊
//   -> 推进气泡/暗色播报框 -> 连续 2 帧清除或 idle HUD 恢复后按需重锁俯视角。
DialogueRecoveryResult recover_from_accidental_dialogue(
    TaskContext& ctx,
    VirtualJoystick* stick = nullptr,
    double max_wait_s = 12.0,
    bool relock_pitch_after = true,
    const ImageView* initial_frame = nullptr);

// M 图建图与寻路强绑定入口：
// 1. 先执行误触发对话自愈；
// 2. 尝试加载既有岛屿缓存；
// 3. 若缺失缓存或 (require_valid_ocean && WaterDeep 格数 == 0) 且允许建图，自动调用 run_island_map_init 重建并重载；
// 4. 通过 io_auto_init_attempted 保证单次任务最多自动重建 1 次，失败后平滑降级绝不死循环。
bool ensure_island_map_ready(TaskContext& ctx,
                             nav::NavSession& nav,
                             std::string_view task_tag,
                             const nav::NavSessionOptions& nav_opt,
                             bool require_valid_ocean = false,
                             bool* io_auto_init_attempted = nullptr);

// 基于 RMX3888 实机标定的顶栏「回家」暖棕木门图标视觉特征（720P (700..756, 18..72) 门体 + 底部白字），
// 配合主世界背包 HUD 与 OCR 双模确认是否身处好友星球及是否已返航本岛。
bool has_top_home_return_visual_cue(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept;

// 基于带 Alpha 掩膜的顶栏「回家」门体+箭头模板（ui/return_home.png）检测好友星球返回按钮：
// 采用灰度 TM_CCOEFF_NORMED（score > 0.82）+ 掩膜区均亮 >= 125（防弹窗压暗误触发）。
std::optional<Point> find_top_home_return_template(const ImageView& frame_bgr,
                                                   const CoordMapper& mapper,
                                                   const ImageView& template_bgra,
                                                   double template_scale_factor = 1.0,
                                                   double* out_score = nullptr) noexcept;

// 回家落地本岛码头后的确定性脱困→留足缓冲→自动朝海走配置（标准大码头出生点固定出港动作）。
struct DockExitToCoastConfig {
    int pitch_passes = 5;
    bool align_camera_behind_spawn = true; // 落地/开局面向角色正面与大海时，先转镜 180° 对准角色背后看到码头桥
    bool force_turn_180_to_bridge = false; // 拜访返航刚落地标准出生点时强制先转 180° 对准角色背后（见绿树则跳过）
    double align_bridge_step_s = 1.20;     // 从码头台阶微左前(-PI/2 - 0.175 rad)正中切入码头桥入口时长
    double exit_dock_forward_s = 2.80;     // 沿码头桥直行下桥进入开阔沙滩的固定步进时长
    double lateral_buffer_s = 2.00;        // 下桥后沿开阔沙滩横向缓冲时长（优先西侧，遇阻切东侧，拆 4 段）
    double lateral_stall_mad = 4.5;        // 横向缓冲遇阻判据（连续 2 段帧差 MAD < 阈值即切另一侧）
    int max_sea_walk_steps = 6;            // 面向大海后的视觉闭环最大步数
    double sea_walk_step_s = 0.50;         // 远岸朝海步长
    double sea_walk_fine_step_s = 0.35;    // 近岸（ocean_ratio >= 0.22）微调步长
    double target_ocean_ratio = 0.30;      // 黄金海岸线停步深海占比阈值
    double target_ahead_water = 0.28;      // 前方水域停步阈值
    double target_feet_water = 0.03;       // 脚下浅水防涉水停步阈值
    double coast_ready_min_ratio = 0.14;   // 侧转 90° 后巡海交棒最低海面占比
    bool enable_visual_sea_scan = true;    // 先验 180° 未见海时自动 360° 视觉环扫锁海
};

struct DockExitToCoastResult {
    bool completed = false;
    bool reached_coast = false;
    bool used_visual_scan = false;
    int buffer_direction = 1; // +1=东侧缓冲（右移，侧转 -90° 海在右），-1=西侧缓冲（左移，侧转 +90° 海在左）
    int sea_walk_steps = 0;
    double final_ocean_ratio = 0.0;
    bool final_pier_detected = false;
    OceanSide final_side = OceanSide::None;
    std::string message;
};

// 从本岛码头落地态执行：压全俯视 -> 直线出码头 -> 留足横向安全缓冲（卡滞自适应换边）->
// 转镜面向大海并视觉闭环走到黄金海岸线 -> 背离码头侧转 90° 交棒巡海姿态。
DockExitToCoastResult navigate_out_of_dock_to_coast(TaskContext& ctx,
                                                    VirtualJoystick& stick,
                                                    const DockExitToCoastConfig& cfg = {});

struct UnstuckResult {
    bool attempted = false;
    bool recovered = false;
    bool exited_dock_to_coast = false;
    OceanSide dock_exit_side = OceanSide::None; // 一次性出码头后已锁定的巡海海侧方向，供上层直承免 360° 重扫
    int tier_used = 0; // 0=未触发, 2=拜访星球回家并出码头朝海
    std::string message;
    std::string failure_reason_code;  // 独立失败原因机器码（如 client_version_mismatch）
    std::string failure_reason_label; // 独立失败原因可读标签
};

UnstuckResult try_unstuck_recovery(TaskContext& ctx,
                                   VirtualJoystick* stick,
                                   nav::NavSession* nav,
                                   const nav::UnstuckConfig& cfg,
                                   nav::UnstuckState& state);

// ---- #385 出车站 / 回家后自定义步进解析与安全执行器（默认空步骤零侵入，不改动既有码头脱困闭环） ----

enum class PostHomeMoveKind {
    Forward,
    Backward,
    Left,
    Right,
    Angle,
    Wait,
    Off,
};

struct PostHomeMovementStep {
    PostHomeMoveKind kind = PostHomeMoveKind::Off;
    double duration_s = 0.0; // 有效范围 [0.01, 30.0]s
    double angle_deg = 0.0;  // kind == Angle 时生效（0°=前, +90°=右, 180°=后, -90°=左）
    bool sprint = false;     // 可选疾跑（仅移动类步骤生效）
};

struct PostHomeMovementResult {
    bool ok = true;
    int steps_executed = 0;
    double total_duration_s = 0.0;
    std::string message;
};

// 解析回家后自定义移动步骤：
// 支持 #385 二元组列表 [["backward","2"],["right","0.7"],["wait","0.5"],["off","1"]]、
// w/a/s/d 简写、对象数组 {"dir":"w"|"angle","duration_s":1.5,"angle_deg":45,"sprint":true}
// 以及包装对象 {"custom_movement":true|false,"movements":...}；严格校验时长范围与数值合法性。
Result<std::vector<PostHomeMovementStep>> parse_post_home_movement_steps(
    std::string_view json_text,
    double max_step_duration_s = 30.0);

// 安全执行回家后自定义步进序列：长步进分片轮询 ctx.should_stop()、可选疾跑、
// 退出或中断经 MoveReleaseGuard 确保释放全部触点；空步骤列表零触控直接返回成功。
PostHomeMovementResult execute_post_home_movements(
    TaskContext& ctx,
    VirtualJoystick& stick,
    const std::vector<PostHomeMovementStep>& steps,
    double max_step_duration_s = 30.0);

// 零侵入回家后扩展入口：post_home_steps 为空时与 try_unstuck_recovery 完全等价；
// 非空且成功返航本岛时在回家后按序执行自定义步进。
UnstuckResult try_unstuck_recovery_with_post_home_steps(
    TaskContext& ctx,
    VirtualJoystick* stick,
    nav::NavSession* nav,
    const nav::UnstuckConfig& cfg,
    nav::UnstuckState& state,
    const std::vector<PostHomeMovementStep>& post_home_steps);

// 俯仰压底执行模式：
// - Auto：完整真机运行时会话（具备帧源及 resolver/coastal_ai 实时运行期组件）自动优先调用 #414 无参照光流闭环压底，
//   离线脚本单帧测试会话保持零抓帧固定步数下压，避免偷吃索引敏感脚本首帧；
// - OpticalFlow：强制启用无参照光流闭环压底（低纹理或抓帧失败仍平滑回退固定步数）；
// - FixedPasses：强制固定步数下压（零抓帧）。
enum class PitchLockMode {
    Auto,
    OpticalFlow,
    FixedPasses,
};

class ScopedPitchLockMode {
public:
    explicit ScopedPitchLockMode(PitchLockMode mode) noexcept;
    ~ScopedPitchLockMode() noexcept;

    ScopedPitchLockMode(const ScopedPitchLockMode&) = delete;
    ScopedPitchLockMode& operator=(const ScopedPitchLockMode&) = delete;

private:
    PitchLockMode prev_;
};

} // namespace petit
