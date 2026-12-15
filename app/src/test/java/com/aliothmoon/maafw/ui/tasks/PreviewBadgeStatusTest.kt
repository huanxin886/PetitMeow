package com.aliothmoon.maafw.ui.tasks

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.privileged.WatchdogState
import org.junit.Assert.assertEquals
import org.junit.Test

class PreviewBadgeStatusTest {

    @Test
    fun idleRunShowsReadyOnlyWhenAppRemainsOnDisplay() {
        assertEquals(PreviewBadgeStatus.READY, resolvePreviewBadgeStatus(WatchdogState.READY, running = false))
        assertEquals(PreviewBadgeStatus.IDLE, resolvePreviewBadgeStatus(WatchdogState.IDLE, running = false))
        // 任务刚停下但 2s 看门狗轮询尚未刷新时，不再残留运行态或坏态
        assertEquals(PreviewBadgeStatus.IDLE, resolvePreviewBadgeStatus(WatchdogState.WATCHING, running = false))
        assertEquals(PreviewBadgeStatus.IDLE, resolvePreviewBadgeStatus(WatchdogState.APP_DIED, running = false))
        assertEquals(PreviewBadgeStatus.IDLE, resolvePreviewBadgeStatus(WatchdogState.DISPLAY_DRIFT, running = false))
    }

    @Test
    fun activeRunShowsRunningImmediatelyAndSurfacesLostStates() {
        assertEquals(PreviewBadgeStatus.RUNNING, resolvePreviewBadgeStatus(WatchdogState.IDLE, running = true))
        assertEquals(PreviewBadgeStatus.RUNNING, resolvePreviewBadgeStatus(WatchdogState.READY, running = true))
        assertEquals(PreviewBadgeStatus.RUNNING, resolvePreviewBadgeStatus(WatchdogState.WATCHING, running = true))
        assertEquals(PreviewBadgeStatus.APP_STOPPED, resolvePreviewBadgeStatus(WatchdogState.APP_DIED, running = true))
        assertEquals(PreviewBadgeStatus.DISPLAY_DRIFT, resolvePreviewBadgeStatus(WatchdogState.DISPLAY_DRIFT, running = true))
    }

    @Test
    fun inactiveOrPrimaryMigratedPreviewResolvesExplicitHintInsteadOfSilentOneway() {
        // 有活跃虚拟屏 -> 可交互
        assertEquals(
            PreviewInteractiveState.INTERACTIVE,
            resolvePreviewInteractiveState(
                runMode = RunMode.BACKGROUND,
                privilegedConnected = true,
                activeVirtualDisplayId = 3,
                watchdogState = WatchdogState.IDLE,
                running = false,
            ),
        )
        // 尚未建屏 -> 明确提示后台虚拟屏未启动
        val noVd = resolvePreviewInteractiveState(
            runMode = RunMode.BACKGROUND,
            privilegedConnected = true,
            activeVirtualDisplayId = -1,
            watchdogState = WatchdogState.IDLE,
            running = false,
            hadActiveVirtualDisplay = false,
        )
        assertEquals(PreviewInteractiveState.VIRTUAL_DISPLAY_INACTIVE, noVd)
        assertEquals(R.string.preview_inactive_no_virtual_display, resolveInactivePreviewHintRes(noVd))

        // 曾有活跃虚拟屏后热迁至主屏（runMode 仍为 BACKGROUND 但 virtualDisplayId 已归 -1）-> 明确提示已切主屏
        val migrated = resolvePreviewInteractiveState(
            runMode = RunMode.BACKGROUND,
            privilegedConnected = true,
            activeVirtualDisplayId = -1,
            watchdogState = WatchdogState.IDLE,
            running = false,
            hadActiveVirtualDisplay = true,
        )
        assertEquals(PreviewInteractiveState.MIGRATED_TO_PRIMARY, migrated)
        assertEquals(R.string.preview_inactive_migrated_primary, resolveInactivePreviewHintRes(migrated))

        // 前台主屏模式 -> 明确提示已切主屏
        val foreground = resolvePreviewInteractiveState(
            runMode = RunMode.FOREGROUND,
            privilegedConnected = true,
            activeVirtualDisplayId = 3,
            watchdogState = WatchdogState.READY,
            running = false,
        )
        assertEquals(PreviewInteractiveState.MIGRATED_TO_PRIMARY, foreground)
    }
}
