#pragma once

#include <string_view>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/tasks.hpp"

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
};

// 检测暖米白居中模态弹窗（文本输入弹窗 / 确认弹窗），排除全屏纯白/浅灰底色误报。
bool is_text_input_modal_open(const ImageView& frame_bgr, const CoordMapper& mapper);

// 零 OCR 极速检测是否误入「拍照模式」（右侧深炭底条 x∈[1196,1280] + 中部纯白圆形快门钮 (1222,360)），
// 命中时点击右上角退出门钮 (1228,38) 即可退回主世界，防止巡海在拍照界面空手死循环。
bool is_photo_mode_open(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept;
bool dismiss_photo_mode_if_open(TaskContext& ctx,
                                const ImageView& frame_bgr,
                                VirtualJoystick* stick = nullptr);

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

struct UnstuckResult {
    bool attempted = false;
    bool recovered = false;
    int tier_used = 0; // 0=未触发, 1=游戏菜单脱离卡死, 2=拜访星球回家
    std::string message;
};

UnstuckResult try_unstuck_recovery(TaskContext& ctx,
                                   VirtualJoystick* stick,
                                   nav::NavSession* nav,
                                   const nav::UnstuckConfig& cfg,
                                   nav::UnstuckState& state);

} // namespace petit
