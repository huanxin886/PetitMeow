package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.domain.RunMode

/**
 * 后台运行期的帧率观察钩子：只采样与写日志，失败不参与运行成败判定。
 * 纯手动预览态的 FPS 轮询由 [GameFpsWatcher.setPreviewActive] 独立维护，
 * 任务释放时调用 [GameFpsWatcher.stop] 仅解除运行期绑定，不打断附着中的纯预览帧率展示。
 */
class GameFpsHook(private val watcher: GameFpsWatcher) : RunEnvHook {

    override val id: String = "game-fps"
    override val anchor: Anchor = Anchor.AfterAccepted
    override val order: Int = HookOrder.GAME_FPS
    override val gating: Boolean = false

    override suspend fun engage(ctx: RunContext): EngageResult {
        if (ctx.runMode != RunMode.BACKGROUND) return EngageResult.Skipped()
        watcher.start(ctx.executionId)
        return EngageResult.Engaged(Release { watcher.stop() })
    }
}
