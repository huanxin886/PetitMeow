package com.aliothmoon.maafw.bridge;

/**
 * 点击的最短按住时长
 *
 * 游戏一般在每帧开头读一次触摸状态：按下与抬起落在同一帧间隙里，那一帧看到的就是「什么都没发生」。
 * 低帧率（< 18 FPS，单帧 > 55ms）下 MaaFramework 的 ~50ms 点击会偶发被整个吞掉。
 * 目标游戏锁 30 FPS，正常抖动到 28~29 FPS 时不应把 ~45ms 红线温和点按强行拉长到 ~70ms，
 * 因此阈值定为 18 FPS；低于 {@link #PAD_BELOW_FPS} 时至少跨 {@link #FRAMES} 帧，给帧时长抖动与事件分发留余量；
 * 帧率够高或取不到时不补等。{@link #CAP_MS} 远低于系统长按阈值（400~500ms），不会被当成长按
 *
 * 取值是按原理估的，尚未在具体游戏上实测，见 {@link DriverClass#touchUp} 里逐次点击的日志
 */
final class TapHoldPolicy {

    static final float PAD_BELOW_FPS = 18f;
    static final long CAP_MS = 190;
    static final int FRAMES = 2;
    /**
     * 全指手势流结束（ACTION_UP，活跃触点 1->0）到新流首指落屏（ACTION_DOWN，0->1）的最小跨帧间隔：
     * 30 FPS 下 1.5 帧 = 50ms，根治「松左摇杆 0-1ms 后立刻划镜头」同帧竞态被吞；
     * 低帧 (<18 FPS) 自动按 1.5 帧抬升并封顶 120ms；若上游 C++ TouchGuard 已等够则此处补等严格为 0ms（零叠加）。
     */
    static final long BASE_STREAM_RESET_GAP_MS = 50L;
    static final long STREAM_RESET_GAP_CAP_MS = 120L;

    private TapHoldPolicy() {
    }

    static long minHoldMs(float fps) {
        if (!(fps > 0f) || fps >= PAD_BELOW_FPS) {
            return 0L;
        }
        long frames = (long) Math.ceil(FRAMES * 1000.0 / fps);
        return Math.min(CAP_MS, frames);
    }

    /** 还需补等多久才能抬起；已按够时为 0 */
    static long padMs(long heldMs, float fps) {
        return Math.max(0L, minHoldMs(fps) - heldMs);
    }

    /** 全指手势流重置（ACTION_UP -> 新 ACTION_DOWN）所需最小间隔；未知或 >=18 FPS 时保底 50ms。 */
    static long minStreamResetGapMs(float fps) {
        if (!(fps > 0f) || fps >= PAD_BELOW_FPS) {
            return BASE_STREAM_RESET_GAP_MS;
        }
        long frames = (long) Math.ceil(1.5 * 1000.0 / fps);
        return Math.min(STREAM_RESET_GAP_CAP_MS, Math.max(BASE_STREAM_RESET_GAP_MS, frames));
    }

    /** 距上次手势流结束还需补等多久才能下发新 ACTION_DOWN；无历史流 (<0) 或已过足够时间时严格返回 0。 */
    static long streamResetPadMs(long elapsedSinceStreamEndMs, float fps) {
        if (elapsedSinceStreamEndMs < 0L) {
            return 0L;
        }
        return Math.max(0L, minStreamResetGapMs(fps) - elapsedSinceStreamEndMs);
    }
}
