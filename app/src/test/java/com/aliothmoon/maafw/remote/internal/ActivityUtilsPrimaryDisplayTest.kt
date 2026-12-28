package com.aliothmoon.maafw.remote.internal

import android.content.Intent
import android.view.Display
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * WP-3 主屏启动参数与安全迁回主屏单测（纯 JVM 依赖注入）：
 * - `displayId == 0` 默认 `excludeFromRecents = false`（不加 `FLAG_ACTIVITY_EXCLUDE_FROM_RECENTS`）；
 * - `displayId > 0` 后台模式原行为 100% 保持不变；
 * - `launchDisplayId` 与 `am start --display 0` 显式透传；
 * - 主屏安全迁回校验与滞留虚拟屏降级主屏冷启。
 */
class ActivityUtilsPrimaryDisplayTest {

    @Test
    fun `displayId 0 与后台虚拟屏的 excludeFromRecents 默认值及 Intent flags 严格区分`() {
        assertFalse(ActivityUtils.defaultExcludeFromRecents(Display.DEFAULT_DISPLAY))
        assertTrue(ActivityUtils.defaultExcludeFromRecents(1))
        assertTrue(ActivityUtils.defaultExcludeFromRecents(5))

        val primaryFlags = ActivityUtils.buildStartAppFlags(
            ActivityUtils.defaultExcludeFromRecents(Display.DEFAULT_DISPLAY),
        )
        assertTrue(primaryFlags and Intent.FLAG_ACTIVITY_NEW_TASK != 0)
        assertEquals(0, primaryFlags and Intent.FLAG_ACTIVITY_EXCLUDE_FROM_RECENTS)

        val primaryRepinFlags = ActivityUtils.buildRepinIntentFlags(Display.DEFAULT_DISPLAY)
        assertTrue(primaryRepinFlags and Intent.FLAG_ACTIVITY_NEW_TASK != 0)
        assertEquals(0, primaryRepinFlags and Intent.FLAG_ACTIVITY_EXCLUDE_FROM_RECENTS)

        val virtualFlags = ActivityUtils.buildStartAppFlags(ActivityUtils.defaultExcludeFromRecents(2))
        assertTrue(virtualFlags and Intent.FLAG_ACTIVITY_NEW_TASK != 0)
        assertTrue(virtualFlags and Intent.FLAG_ACTIVITY_EXCLUDE_FROM_RECENTS != 0)

        val virtualRepinFlags = ActivityUtils.buildRepinIntentFlags(2)
        assertTrue(virtualRepinFlags and Intent.FLAG_ACTIVITY_NEW_TASK != 0)
        assertTrue(virtualRepinFlags and Intent.FLAG_ACTIVITY_EXCLUDE_FROM_RECENTS != 0)
    }

    @Test
    fun `startActivity 与 startViaAmCommand 在 displayId 0 显式指定 launchDisplayId 与 --display 0`() {
        assertTrue(ActivityUtils.shouldSetLaunchDisplayId(Display.DEFAULT_DISPLAY))
        assertTrue(ActivityUtils.shouldSetLaunchDisplayId(2))
        assertFalse(ActivityUtils.shouldSetLaunchDisplayId(-1))

        val uri = "intent:#Intent;component=com.miHoYo.Planet/.MainActivity;end"
        assertArrayEquals(
            arrayOf("am", "start", "--display", "0", uri),
            ActivityUtils.buildAmStartArgs(uri, Display.DEFAULT_DISPLAY),
        )
        assertArrayEquals(
            arrayOf("am", "start", "--display", "3", uri),
            ActivityUtils.buildAmStartArgs(uri, 3),
        )
        assertArrayEquals(
            arrayOf("am", "start", uri),
            ActivityUtils.buildAmStartArgs(uri, -1),
        )
    }

    @Test
    fun `executeMoveTaskToPrimaryAndVerify 在短轮询内命中 Display 0 即刻成功，失败或超时返回 false`() {
        var now = 0L
        var checkCount = 0
        val movedTo = mutableListOf<Pair<String, Int>>()

        val ok = ActivityUtils.executeMoveTaskToPrimaryAndVerify(
            targetPackage = "com.miHoYo.Planet",
            moveTask = { pkg, displayId ->
                movedTo += pkg to displayId
                true
            },
            isOnPrimary = {
                checkCount++
                checkCount >= 2
            },
            sleepMs = { dt -> now += dt },
            nowMs = { now },
            settleTimeoutMs = 1_500L,
            pollIntervalMs = 150L,
        )
        assertTrue(ok)
        assertEquals(listOf("com.miHoYo.Planet" to Display.DEFAULT_DISPLAY), movedTo)
        assertEquals(2, checkCount)
        assertEquals(150L, now)

        // moveTask 失败直接返回 false，不空等
        var sleptOnFailure = false
        val moveFailed = ActivityUtils.executeMoveTaskToPrimaryAndVerify(
            targetPackage = "com.miHoYo.Planet",
            moveTask = { _, _ -> false },
            isOnPrimary = { true },
            sleepMs = { sleptOnFailure = true },
            nowMs = { 0L },
        )
        assertFalse(moveFailed)
        assertFalse(sleptOnFailure)

        // 始终未落位 Display #0，等到超时返回 false
        var timeoutNow = 0L
        val timedOut = ActivityUtils.executeMoveTaskToPrimaryAndVerify(
            targetPackage = "com.miHoYo.Planet",
            moveTask = { _, _ -> true },
            isOnPrimary = { false },
            sleepMs = { dt -> timeoutNow += dt },
            nowMs = { timeoutNow },
            settleTimeoutMs = 450L,
            pollIntervalMs = 150L,
        )
        assertFalse(timedOut)
        assertEquals(450L, timeoutNow)
    }

    @Test
    fun `executeStartAppOnPrimaryDisplay 目标滞留虚拟屏时先热迁回主屏，失败则降级主屏冷启`() {
        // 场景 1：目标未滞留虚拟屏（已在主屏 0），直接主屏启动不触发迁移
        val directEvents = mutableListOf<String>()
        val directOk = ActivityUtils.executeStartAppOnPrimaryDisplay(
            packageSpec = "com.miHoYo.Planet",
            targetPackage = "com.miHoYo.Planet",
            forceStop = false,
            runningDisplayId = Display.DEFAULT_DISPLAY,
            activeVirtualDisplayId = -1,
            moveToPrimaryAndVerify = {
                directEvents += "move:$it"
                true
            },
            startAppOnPrimary = { spec, force ->
                directEvents += "start:$spec:force=$force"
                true
            },
            logInfo = {},
            logWarn = {},
        )
        assertTrue(directOk)
        assertEquals(listOf("start:com.miHoYo.Planet:force=false"), directEvents)

        // 场景 2：目标滞留虚拟屏（displayId=2），先热迁成功再前置主屏（不杀进程）
        val migratedEvents = mutableListOf<String>()
        val migratedOk = ActivityUtils.executeStartAppOnPrimaryDisplay(
            packageSpec = "com.miHoYo.Planet/com.miHoYo.Planet.MainActivity",
            targetPackage = "com.miHoYo.Planet",
            forceStop = false,
            runningDisplayId = 2,
            activeVirtualDisplayId = 2,
            moveToPrimaryAndVerify = { pkg ->
                migratedEvents += "move:$pkg"
                true
            },
            startAppOnPrimary = { spec, force ->
                migratedEvents += "start:$spec:force=$force"
                true
            },
            logInfo = {},
            logWarn = {},
        )
        assertTrue(migratedOk)
        assertEquals(
            listOf(
                "move:com.miHoYo.Planet",
                "start:com.miHoYo.Planet/com.miHoYo.Planet.MainActivity:force=false",
            ),
            migratedEvents,
        )

        // 场景 3：目标滞留虚拟屏但热迁失败 → 降级 forceStop=true 在主屏冷启动避开旧 SingleTask
        val fallbackEvents = mutableListOf<String>()
        val fallbackOk = ActivityUtils.executeStartAppOnPrimaryDisplay(
            packageSpec = "com.miHoYo.Planet",
            targetPackage = "com.miHoYo.Planet",
            forceStop = false,
            runningDisplayId = 2,
            activeVirtualDisplayId = 2,
            moveToPrimaryAndVerify = { pkg ->
                fallbackEvents += "move:$pkg"
                false
            },
            startAppOnPrimary = { spec, force ->
                fallbackEvents += "start:$spec:force=$force"
                true
            },
            logInfo = {},
            logWarn = {},
        )
        assertTrue(fallbackOk)
        assertEquals(
            listOf("move:com.miHoYo.Planet", "start:com.miHoYo.Planet:force=true"),
            fallbackEvents,
        )
    }

    @Test
    fun `isStrictlyOnVirtualDisplay strictly rejects null, no-task, primary and wrong display`() {
        assertTrue(ActivityUtils.isStrictlyOnVirtualDisplay(runningDisplayId = 66, virtualDisplayId = 66))
        assertFalse(ActivityUtils.isStrictlyOnVirtualDisplay(runningDisplayId = null, virtualDisplayId = 66))
        assertFalse(ActivityUtils.isStrictlyOnVirtualDisplay(runningDisplayId = ActivityUtils.DISPLAY_NO_TASK, virtualDisplayId = 66))
        assertFalse(ActivityUtils.isStrictlyOnVirtualDisplay(runningDisplayId = Display.DEFAULT_DISPLAY, virtualDisplayId = 66))
        assertFalse(ActivityUtils.isStrictlyOnVirtualDisplay(runningDisplayId = 5, virtualDisplayId = 66))
        assertFalse(ActivityUtils.isStrictlyOnVirtualDisplay(runningDisplayId = 0, virtualDisplayId = 0))
        assertFalse(ActivityUtils.isStrictlyOnVirtualDisplay(runningDisplayId = -1, virtualDisplayId = -1))
    }

    @Test
    fun `executeEnsureAppOnDisplayStrict confirms pin, repins drift, and fails fast on dead process or timeout`() {
        // 1. 短窗内任务出现在目标虚拟屏 -> PINNED_ON_TARGET_DISPLAY
        var t1 = 0L
        var polls1 = 0
        val pinned = ActivityUtils.executeEnsureAppOnDisplayStrict(
            targetPackage = "com.miHoYo.Planet",
            displayId = 66,
            timeoutMs = 6_000L,
            pollIntervalMs = 300L,
            queryRunningDisplayId = {
                polls1++
                if (polls1 < 3) ActivityUtils.DISPLAY_NO_TASK else 66
            },
            probeLiveness = { ProcessLiveness.ALIVE },
            repin = { _, _ -> throw AssertionError("must not repin when landing on target display") },
            sleepMs = { dt -> t1 += dt },
            nowMs = { t1 },
            logInfo = {},
            logWarn = {},
        )
        assertTrue(pinned.ok)
        assertEquals(LaunchPinStatus.PINNED_ON_TARGET_DISPLAY, pinned.status)
        assertEquals(66, pinned.observedDisplayId)
        assertEquals(600L, pinned.elapsedMs)

        // 2. 漂移到主屏 0 -> 触发 repin；成功返 REPINNED_AFTER_DRIFT，失败返 DRIFT_REPIN_FAILED
        var repinCalled = 0
        val repinned = ActivityUtils.executeEnsureAppOnDisplayStrict(
            targetPackage = "com.miHoYo.Planet",
            displayId = 66,
            queryRunningDisplayId = { Display.DEFAULT_DISPLAY },
            probeLiveness = { ProcessLiveness.ALIVE },
            repin = { _, _ ->
                repinCalled++
                true
            },
            sleepMs = {},
            nowMs = { 0L },
            logInfo = {},
            logWarn = {},
        )
        assertTrue(repinned.ok)
        assertEquals(LaunchPinStatus.REPINNED_AFTER_DRIFT, repinned.status)
        assertEquals(1, repinCalled)

        val repinFailed = ActivityUtils.executeEnsureAppOnDisplayStrict(
            targetPackage = "com.miHoYo.Planet",
            displayId = 66,
            queryRunningDisplayId = { Display.DEFAULT_DISPLAY },
            probeLiveness = { ProcessLiveness.ALIVE },
            repin = { _, _ -> false },
            sleepMs = {},
            nowMs = { 0L },
            logInfo = {},
            logWarn = {},
        )
        assertFalse(repinFailed.ok)
        assertEquals(LaunchPinStatus.DRIFT_REPIN_FAILED, repinFailed.status)

        // 3. 进程彻底未拉起/已死亡 -> 在 1.5s 宽限 + 连续 2 次 DEAD 后快速失败，绝不等满 10s 宽松放行
        var tDead = 0L
        val dead = ActivityUtils.executeEnsureAppOnDisplayStrict(
            targetPackage = "com.miHoYo.Planet",
            displayId = 66,
            timeoutMs = 6_000L,
            pollIntervalMs = 300L,
            deadConfirmGraceMs = 1_500L,
            deadConfirmStreak = 2,
            queryRunningDisplayId = { ActivityUtils.DISPLAY_NO_TASK },
            probeLiveness = { ProcessLiveness.DEAD },
            repin = { _, _ -> false },
            sleepMs = { dt -> tDead += dt },
            nowMs = { tDead },
            logInfo = {},
            logWarn = {},
        )
        assertFalse(dead.ok)
        assertEquals(LaunchPinStatus.PROCESS_DEAD, dead.status)
        assertEquals(ProcessLiveness.DEAD, dead.processLiveness)
        // 宽限期内(0..1200ms)不累计死亡连击，宽限期过后(1500ms 第 1 次、1800ms 第 2 次)才快速失败
        assertEquals(1_800L, dead.elapsedMs)

        // 3b. 慢机容错：宽限期内(<1500ms)反复报 DEAD，宽限期满即刻转 ALIVE 并随后入屏 -> 绝不误杀
        var tSlow = 0L
        val slowPinned = ActivityUtils.executeEnsureAppOnDisplayStrict(
            targetPackage = "com.miHoYo.Planet",
            displayId = 66,
            timeoutMs = 6_000L,
            pollIntervalMs = 300L,
            deadConfirmGraceMs = 1_500L,
            deadConfirmStreak = 2,
            queryRunningDisplayId = { if (tSlow >= 2_100L) 66 else ActivityUtils.DISPLAY_NO_TASK },
            probeLiveness = { if (tSlow < 1_500L) ProcessLiveness.DEAD else ProcessLiveness.ALIVE },
            repin = { _, _ -> throw AssertionError("must not repin slow startup") },
            sleepMs = { dt -> tSlow += dt },
            nowMs = { tSlow },
            logInfo = {},
            logWarn = {},
        )
        assertTrue(slowPinned.ok)
        assertEquals(LaunchPinStatus.PINNED_ON_TARGET_DISPLAY, slowPinned.status)
        assertEquals(66, slowPinned.observedDisplayId)

        // 4. 6s 短窗超时仍无任务（进程存活/未知）-> 诚实返回 TIMEOUT_NO_TASK 而非假成功
        var tTimeout = 0L
        val timedOut = ActivityUtils.executeEnsureAppOnDisplayStrict(
            targetPackage = "com.miHoYo.Planet",
            displayId = 66,
            timeoutMs = 6_000L,
            pollIntervalMs = 300L,
            queryRunningDisplayId = { ActivityUtils.DISPLAY_NO_TASK },
            probeLiveness = { ProcessLiveness.ALIVE },
            repin = { _, _ -> false },
            sleepMs = { dt -> tTimeout += dt },
            nowMs = { tTimeout },
            logInfo = {},
            logWarn = {},
        )
        assertFalse(timedOut.ok)
        assertEquals(LaunchPinStatus.TIMEOUT_NO_TASK, timedOut.status)
        assertEquals(ActivityUtils.DISPLAY_NO_TASK, timedOut.observedDisplayId)
        assertEquals(6_000L, timedOut.elapsedMs)

        // 4b. 屏号持续不可观测(null)且存活探测为 UNKNOWN 超时 -> observedDisplayId 如实返回 null（不伪造 DISPLAY_NO_TASK）
        var tUnobsTimeout = 0L
        val unobsTimedOut = ActivityUtils.executeEnsureAppOnDisplayStrict(
            targetPackage = "com.miHoYo.Planet",
            displayId = 66,
            timeoutMs = 1_200L,
            pollIntervalMs = 300L,
            queryRunningDisplayId = { null },
            probeLiveness = { ProcessLiveness.UNKNOWN },
            repin = { _, _ -> false },
            sleepMs = { dt -> tUnobsTimeout += dt },
            nowMs = { tUnobsTimeout },
            logInfo = {},
            logWarn = {},
        )
        assertFalse(unobsTimedOut.ok)
        assertEquals(LaunchPinStatus.TIMEOUT_NO_TASK, unobsTimedOut.status)
        assertEquals(null, unobsTimedOut.observedDisplayId)

        // 5. API < Q 无法观测屏号但 ProcessLiveness 确认存活 -> UNOBSERVABLE_ALIVE
        val legacyAlive = ActivityUtils.executeEnsureAppOnDisplayStrict(
            targetPackage = "com.miHoYo.Planet",
            displayId = 66,
            queryRunningDisplayId = { null },
            probeLiveness = { ProcessLiveness.ALIVE },
            repin = { _, _ -> false },
            sleepMs = {},
            nowMs = { 0L },
            logInfo = {},
            logWarn = {},
        )
        assertTrue(legacyAlive.ok)
        assertEquals(LaunchPinStatus.UNOBSERVABLE_ALIVE, legacyAlive.status)
    }
}
