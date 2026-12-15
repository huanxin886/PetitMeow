package com.aliothmoon.maafw.remote

import com.aliothmoon.maafw.constant.DefaultDisplayConfig
import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.privileged.FakePrivilegedService
import com.aliothmoon.maafw.remote.internal.FrameHealthStatus
import com.aliothmoon.maafw.remote.internal.FrameHealthVerdict
import com.aliothmoon.maafw.remote.internal.RecoveryAction
import com.aliothmoon.maafw.runner.DisplayErrorCodes
import java.util.concurrent.atomic.AtomicBoolean
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * WP-3 与 WP-1 `RemoteServiceImpl` 接线单测（纯 JVM 依赖注入）：
 * - `DisplayMode.PRIMARY` 硬隔离：`startRun` 绝不触发 `blankIfVacant`、`AppWatchdog`、`StaleFrameGuard`；
 * - `migrateAppToPrimaryDisplay` 严格按序先迁后拆与失败主屏冷启动兜底；
 * - WP-1 `computeBgrConsumerActive` 状态矩阵与纯预览 `GameFpsMonitor` 接线隔离。
 */
class RemoteServicePrimaryIsolationTest {

    @Test
    fun `PRIMARY 模式下 startRun 绝不触发虚拟屏看门狗、静帧守卫与空屏置黑，但先激活 BGR 消费`() {
        val events = mutableListOf<String>()

        val started = executeStartRun(
            displayMode = DisplayMode.PRIMARY,
            setBgrConsumerActive = { active -> events += "bgr:$active" },
            blankIfVacant = { events += "blank" },
            startRunner = {
                events += "runner_start"
                true
            },
            startWatchdog = { events += "watchdog_start" },
            startStaleFrameGuard = { events += "stale_guard_start" },
            syncKeepAlive = { events += "sync_keep_alive" },
            syncBgrConsumerOnReject = { events += "sync_bgr_reject" },
        )

        assertTrue(started)
        assertEquals(
            listOf("bgr:true", "runner_start", "sync_keep_alive"),
            events,
        )
    }

    @Test
    fun `BACKGROUND 模式下 startRun 按序激活 BGR、空屏置黑并启动看门狗与静帧守卫`() {
        val events = mutableListOf<String>()

        val started = executeStartRun(
            displayMode = DisplayMode.BACKGROUND,
            setBgrConsumerActive = { active -> events += "bgr:$active" },
            blankIfVacant = { events += "blank" },
            startRunner = {
                events += "runner_start"
                true
            },
            startWatchdog = { events += "watchdog_start" },
            startStaleFrameGuard = { events += "stale_guard_start" },
            syncKeepAlive = { events += "sync_keep_alive" },
            syncBgrConsumerOnReject = { events += "sync_bgr_reject" },
        )

        assertTrue(started)
        assertEquals(
            listOf("bgr:true", "blank", "runner_start", "watchdog_start", "stale_guard_start", "sync_keep_alive"),
            events,
        )
    }

    @Test
    fun `startRunner 拒收时不启动看门狗与静帧守卫，并即时回落同步 BGR 开关`() {
        val events = mutableListOf<String>()

        val started = executeStartRun(
            displayMode = DisplayMode.BACKGROUND,
            setBgrConsumerActive = { active -> events += "bgr:$active" },
            blankIfVacant = { events += "blank" },
            startRunner = {
                events += "runner_reject"
                false
            },
            startWatchdog = { events += "watchdog_start" },
            startStaleFrameGuard = { events += "stale_guard_start" },
            syncKeepAlive = { events += "sync_keep_alive" },
            syncBgrConsumerOnReject = { events += "sync_bgr_reject" },
        )

        assertFalse(started)
        assertEquals(listOf("bgr:true", "blank", "runner_reject", "sync_bgr_reject"), events)
    }

    @Test
    fun `migrateAppToPrimaryDisplay 热迁成功时严格先迁回主屏并校验，再切 PRIMARY 并拆空虚拟屏`() {
        val events = mutableListOf<String>()

        val ok = executeMigrateAppToPrimaryDisplay(
            requestedPackage = "com.miHoYo.Planet",
            watchdogTargetPackage = null,
            isAllowedPackage = { true },
            extractPackageName = { it.substringBefore('/') },
            activeVirtualDisplayId = { 2 },
            isAppAliveOnVirtualDisplay = { pkg, vd ->
                events += "alive_check:$pkg@$vd"
                true
            },
            stopWatchdog = { events += "stop_watchdog" },
            moveTaskToPrimaryAndVerify = { pkg ->
                events += "move_verify:$pkg->0"
                true
            },
            isAppOnPrimary = {
                events += "check_primary"
                true
            },
            setModePrimary = { events += "mode_primary" },
            stopBackgroundDisplay = { events += "stop_vd" },
            startAppOnPrimary = { spec, force ->
                events += "cold_start:$spec:$force"
                true
            },
            logInfo = {},
            logWarn = {},
        )

        assertTrue(ok)
        assertEquals(
            listOf(
                "stop_watchdog",
                "alive_check:com.miHoYo.Planet@2",
                "move_verify:com.miHoYo.Planet->0",
                "mode_primary",
                "stop_vd",
            ),
            events,
        )
    }

    @Test
    fun `migrateAppToPrimaryDisplay 热迁失败时先切 PRIMARY 拆虚拟屏，再主屏 forceStop 冷启兜底`() {
        val events = mutableListOf<String>()

        val ok = executeMigrateAppToPrimaryDisplay(
            requestedPackage = "com.miHoYo.Planet/com.miHoYo.Planet.MainActivity",
            watchdogTargetPackage = null,
            isAllowedPackage = { true },
            extractPackageName = { it.substringBefore('/') },
            activeVirtualDisplayId = { 3 },
            isAppAliveOnVirtualDisplay = { _, _ -> true },
            stopWatchdog = { events += "stop_watchdog" },
            moveTaskToPrimaryAndVerify = { pkg ->
                events += "move_verify:$pkg->0"
                false
            },
            isAppOnPrimary = { false },
            setModePrimary = { events += "mode_primary" },
            stopBackgroundDisplay = { events += "stop_vd" },
            startAppOnPrimary = { spec, force ->
                events += "start_primary:$spec:force=$force"
                true
            },
            logInfo = {},
            logWarn = {},
        )

        assertTrue(ok)
        assertEquals(
            listOf(
                "stop_watchdog",
                "move_verify:com.miHoYo.Planet->0",
                "mode_primary",
                "stop_vd",
                "start_primary:com.miHoYo.Planet/com.miHoYo.Planet.MainActivity:force=true",
            ),
            events,
        )
    }

    @Test
    fun `migrateAppToPrimaryDisplay 热迁失败且冷启动兜底也失败时如实返回 false`() {
        val ok = executeMigrateAppToPrimaryDisplay(
            requestedPackage = "com.miHoYo.Planet",
            watchdogTargetPackage = null,
            isAllowedPackage = { true },
            extractPackageName = { it },
            activeVirtualDisplayId = { 2 },
            isAppAliveOnVirtualDisplay = { _, _ -> true },
            stopWatchdog = {},
            moveTaskToPrimaryAndVerify = { false },
            isAppOnPrimary = { false },
            setModePrimary = {},
            stopBackgroundDisplay = {},
            startAppOnPrimary = { _, _ -> false },
            logInfo = {},
            logWarn = {},
        )

        assertFalse(ok)
    }

    @Test
    fun `migrateAppToPrimaryDisplay 包名为空优先回退 watchdogTargetPackage，仍空或黑名单则拒绝`() {
        val emptyResult = executeMigrateAppToPrimaryDisplay(
            requestedPackage = "   ",
            watchdogTargetPackage = null,
            isAllowedPackage = { true },
            extractPackageName = { it },
            activeVirtualDisplayId = { 2 },
            isAppAliveOnVirtualDisplay = { _, _ -> true },
            stopWatchdog = { throw AssertionError("empty package must not touch watchdog") },
            moveTaskToPrimaryAndVerify = { throw AssertionError("empty package must not move task") },
            isAppOnPrimary = { false },
            setModePrimary = { throw AssertionError("empty package must not switch mode") },
            stopBackgroundDisplay = { throw AssertionError("empty package must not stop VD") },
            startAppOnPrimary = { _, _ -> false },
            logInfo = {},
            logWarn = {},
        )
        assertFalse(emptyResult)

        val migrated = mutableListOf<String>()
        val fallbackWatchdog = executeMigrateAppToPrimaryDisplay(
            requestedPackage = "",
            watchdogTargetPackage = "com.miHoYo.Planet",
            isAllowedPackage = { true },
            extractPackageName = { it },
            activeVirtualDisplayId = { 2 },
            isAppAliveOnVirtualDisplay = { _, _ -> true },
            stopWatchdog = {},
            moveTaskToPrimaryAndVerify = { pkg ->
                migrated += pkg
                true
            },
            isAppOnPrimary = { true },
            setModePrimary = {},
            stopBackgroundDisplay = {},
            startAppOnPrimary = { _, _ -> true },
            logInfo = {},
            logWarn = {},
        )
        assertTrue(fallbackWatchdog)
        assertEquals(listOf("com.miHoYo.Planet"), migrated)

        val blocked = executeMigrateAppToPrimaryDisplay(
            requestedPackage = "com.android.systemui",
            watchdogTargetPackage = null,
            isAllowedPackage = { pkg ->
                RemoteServiceImpl.isAllowedControlPackageName(pkg, selfPackage = "com.aliothmoon.maafw")
            },
            extractPackageName = { it },
            activeVirtualDisplayId = { 2 },
            isAppAliveOnVirtualDisplay = { _, _ -> true },
            stopWatchdog = { throw AssertionError("blocked system package must be rejected") },
            moveTaskToPrimaryAndVerify = { false },
            isAppOnPrimary = { false },
            setModePrimary = {},
            stopBackgroundDisplay = {},
            startAppOnPrimary = { _, _ -> false },
            logInfo = {},
            logWarn = {},
        )
        assertFalse(blocked)
    }

    @Test
    fun `migrateAppToPrimaryDisplay 无活跃虚拟屏时直接切 PRIMARY 并按需拉起主屏`() {
        val events = mutableListOf<String>()

        val alreadyOnPrimary = executeMigrateAppToPrimaryDisplay(
            requestedPackage = "com.miHoYo.Planet",
            watchdogTargetPackage = null,
            isAllowedPackage = { true },
            extractPackageName = { it },
            activeVirtualDisplayId = { DefaultDisplayConfig.DISPLAY_NONE },
            isAppAliveOnVirtualDisplay = { _, _ -> false },
            stopWatchdog = { events += "stop_watchdog" },
            moveTaskToPrimaryAndVerify = { false },
            isAppOnPrimary = { true },
            setModePrimary = { events += "mode_primary" },
            stopBackgroundDisplay = { events += "stop_vd" },
            startAppOnPrimary = { spec, force ->
                events += "start:$spec:$force"
                true
            },
            logInfo = {},
            logWarn = {},
        )
        assertTrue(alreadyOnPrimary)
        assertEquals(listOf("mode_primary"), events)

        events.clear()
        val launchPrimary = executeMigrateAppToPrimaryDisplay(
            requestedPackage = "com.miHoYo.Planet",
            watchdogTargetPackage = null,
            isAllowedPackage = { true },
            extractPackageName = { it },
            activeVirtualDisplayId = { DefaultDisplayConfig.DISPLAY_NONE },
            isAppAliveOnVirtualDisplay = { _, _ -> false },
            stopWatchdog = {},
            moveTaskToPrimaryAndVerify = { false },
            isAppOnPrimary = { false },
            setModePrimary = { events += "mode_primary" },
            stopBackgroundDisplay = { events += "stop_vd" },
            startAppOnPrimary = { spec, force ->
                events += "start:$spec:force=$force"
                true
            },
            logInfo = {},
            logWarn = {},
        )
        assertTrue(launchPrimary)
        assertEquals(listOf("mode_primary", "start:com.miHoYo.Planet:force=false"), events)
    }

    @Test
    fun `computeBgrConsumerActive 仅在后台纯预览空闲态返回 false，运行期、StaleGuard、断预览及主屏恒为 true`() {
        assertFalse(
            computeBgrConsumerActive(
                isTaskRunning = false,
                isStaleGuardActive = false,
                isPreviewAttached = true,
                isBackgroundMode = true,
            ),
        )
        assertTrue(
            computeBgrConsumerActive(
                isTaskRunning = true,
                isStaleGuardActive = false,
                isPreviewAttached = true,
                isBackgroundMode = true,
            ),
        )
        assertTrue(
            computeBgrConsumerActive(
                isTaskRunning = false,
                isStaleGuardActive = true,
                isPreviewAttached = true,
                isBackgroundMode = true,
            ),
        )
        assertTrue(
            computeBgrConsumerActive(
                isTaskRunning = false,
                isStaleGuardActive = false,
                isPreviewAttached = false,
                isBackgroundMode = true,
            ),
        )
        assertTrue(
            computeBgrConsumerActive(
                isTaskRunning = false,
                isStaleGuardActive = false,
                isPreviewAttached = true,
                isBackgroundMode = false,
            ),
        )
    }

    @Test
    fun `syncPreviewFpsMonitor 仅在后台虚拟屏有活跃应用时补启 FPS 监控，绝不碰 Display 0`() {
        val actions = mutableListOf<String>()

        syncPreviewFpsMonitor(
            previewAttached = true,
            isTaskRunning = false,
            activeBackgroundDisplayId = 2,
            resolveTargetPackage = { vdId -> "com.miHoYo.Planet" },
            ensureFpsStarted = { pkg -> actions += "start:$pkg" },
            stopFps = { actions += "stop" },
        )
        assertEquals(listOf("start:com.miHoYo.Planet"), actions)

        actions.clear()
        // 主屏模式或 Display #0 绝不触发虚拟屏 FPS 监控
        syncPreviewFpsMonitor(
            previewAttached = true,
            isTaskRunning = false,
            activeBackgroundDisplayId = 0,
            resolveTargetPackage = { throw AssertionError("must not probe Display #0") },
            ensureFpsStarted = { actions += "start:$it" },
            stopFps = { actions += "stop" },
        )
        assertTrue(actions.isEmpty())

        // 退出纯预览且无任务运行 → 停止监控防泄漏
        syncPreviewFpsMonitor(
            previewAttached = false,
            isTaskRunning = false,
            activeBackgroundDisplayId = 2,
            resolveTargetPackage = { null },
            ensureFpsStarted = {},
            stopFps = { actions += "stop" },
        )
        assertEquals(listOf("stop"), actions)

        // 退出预览但自动任务仍在运行 → 保持任务期 FPS 监控不停止
        actions.clear()
        syncPreviewFpsMonitor(
            previewAttached = false,
            isTaskRunning = true,
            activeBackgroundDisplayId = 2,
            resolveTargetPackage = { null },
            ensureFpsStarted = {},
            stopFps = { actions += "stop" },
        )
        assertTrue(actions.isEmpty())
    }

    @Test
    fun `FakePrivilegedService 桩记录 migrateAppToPrimaryDisplay 调用与返回值`() {
        val fake = FakePrivilegedService()
        fake.migrateAppToPrimaryDisplayResult = true

        assertTrue(fake.migrateAppToPrimaryDisplay("com.miHoYo.Planet"))
        assertEquals(listOf("com.miHoYo.Planet"), fake.migrateAppToPrimaryDisplayCalls)

        fake.migrateAppToPrimaryDisplayHandler = { false }
        assertFalse(fake.migrateAppToPrimaryDisplay("com.miHoYo.Planet"))
        assertEquals(2, fake.migrateAppToPrimaryDisplayCalls.size)
    }

    @Test
    fun `CompatManualKeepAliveLease 预览授予、手操按节流续租、超时过期与断预览立刻释放`() {
        val lease = CompatManualKeepAliveLease(leaseDurationMs = 30_000L, touchRenewThrottleMs = 1_000L)
        assertFalse(lease.isActive(1_000L))

        // 挂载预览立即获得 30s 租约
        assertEquals(31_000L, lease.grant(1_000L))
        assertTrue(lease.isActive(1_000L))
        assertTrue(lease.isActive(30_999L))

        // 1s 内高频 touchMove 不重复触发同步，满 1s 后续租 30s
        assertFalse(lease.renewOnTouch(1_500L))
        assertEquals(31_000L, lease.expiresAtMs)
        assertTrue(lease.renewOnTouch(2_000L))
        assertEquals(32_000L, lease.expiresAtMs)

        // 超过 30s 无手操自动到期，不阻断主屏自然息屏
        assertFalse(lease.isActive(32_000L))
        assertTrue("到期后再次触摸应立即重授租约", lease.renewOnTouch(32_500L))
        assertTrue(lease.isActive(62_499L))

        // 预览断开或虚拟屏停机调用 clear() 立刻归零失效
        lease.clear()
        assertFalse(lease.isActive(32_500L))
        assertEquals(0L, lease.expiresAtMs)
    }

    @Test
    fun `executeStopRun 先停 runner 再停 StaleFrameGuard 守卫，即使 runner 抛异常亦完成撤卫`() {
        val order = mutableListOf<String>()
        val result = executeStopRun(
            onBeforeRunnerStop = { order += "abort_touches" },
            stopRunner = {
                order += "runner_stop"
                true
            },
            stopWatchers = { order += "stop_watchers" },
        )
        assertTrue(result)
        assertEquals(listOf("abort_touches", "runner_stop", "stop_watchers"), order)

        val errOrder = mutableListOf<String>()
        val thrown = runCatching {
            executeStopRun(
                onBeforeRunnerStop = { errOrder += "abort_touches" },
                stopRunner = {
                    errOrder += "runner_stop"
                    throw IllegalStateException("stop boom")
                },
                stopWatchers = { errOrder += "stop_watchers" },
            )
        }.exceptionOrNull()
        assertTrue(thrown is IllegalStateException)
        assertEquals(listOf("abort_touches", "runner_stop", "stop_watchers"), errOrder)
    }

    @Test
    fun `executeStaleFrameVerdict 严格同代原地受控恢复，失败时标记下次重建并受控停机而不中途换屏`() {
        val recoverVerdict = FrameHealthVerdict(
            status = FrameHealthStatus.CAPTURE_STALE,
            errorCode = DisplayErrorCodes.CAPTURE_STALE,
            allowBusinessInput = false,
            recoveryAction = RecoveryAction.CONTROLLED_RECOVER,
            recoveryAttempts = 1,
            recoveryBudget = 1,
            producedFrameSeq = 213L,
            frameAgeMs = 29_000L,
            bufferReadCount = 30L,
            detail = "stalled",
        )

        // 1. 同 vdId / 同代次原地 wake + readback + repin 成功 -> 如实记录 executed=true，不触发停机也不标记重建
        val events1 = mutableListOf<String>()
        var recreateMarked1 = false
        val outcome1 = executeStaleFrameVerdict(
            verdict = recoverVerdict,
            releaseAutomationTouches = { events1 += "release_auto_touches" },
            recoveryInProgress = AtomicBoolean(false),
            isDestroyed = { false },
            isBackgroundMode = { true },
            isRunnerRunning = { true },
            activeVirtualDisplayId = { 2 },
            currentDisplayGeneration = { 1L },
            resolveTargetPackage = { "com.miHoYo.Planet" },
            isTargetOnDisplay = { _, _ -> true },
            ensureDisplayAwake = { true },
            refreshDisplayReadback = { true },
            repinAppToDisplay = { pkg, vd ->
                events1 += "repin:$pkg@$vd"
                true
            },
            markVirtualDisplayNeedsRecreate = { recreateMarked1 = true },
            reapplyFocusBoost = { events1 += "focus:$it" },
            syncKeepAlive = { events1 += "keepalive" },
            onStopForFailure = { _, _ -> throw AssertionError("in-place recovery succeeded; must not stop runner") },
            logInfo = {},
            logWarn = {},
        )
        assertNotNull(outcome1)
        assertTrue(outcome1!!.executed)
        assertEquals("inplace_repin_refresh", outcome1.action)
        assertEquals(1L, outcome1.displayGeneration)
        assertFalse(recreateMarked1)
        assertFalse(outcome1.escalatedToStop)
        assertEquals(listOf("release_auto_touches", "repin:com.miHoYo.Planet@2", "focus:2", "keepalive"), events1)

        // 2. 原地 repin 失败 -> 严禁运行中 restart 换新 vdId；诚实记录 executed=false、标记下次启动前重建并受控停机
        val events2 = mutableListOf<String>()
        val stopped2 = mutableListOf<Pair<String, String>>()
        val outcome2 = executeStaleFrameVerdict(
            verdict = recoverVerdict,
            releaseAutomationTouches = { events2 += "release_auto_touches" },
            recoveryInProgress = AtomicBoolean(false),
            isDestroyed = { false },
            isBackgroundMode = { true },
            isRunnerRunning = { true },
            activeVirtualDisplayId = { 2 },
            currentDisplayGeneration = { 1L },
            resolveTargetPackage = { "com.miHoYo.Planet" },
            isTargetOnDisplay = { _, _ -> false },
            ensureDisplayAwake = { true },
            refreshDisplayReadback = { true },
            repinAppToDisplay = { pkg, vd ->
                events2 += "repin:$pkg@$vd"
                false
            },
            markVirtualDisplayNeedsRecreate = { events2 += "mark_recreate_next_start" },
            onStopForFailure = { code, reason ->
                events2 += "stop_for_failure:$code"
                stopped2 += code to reason
            },
            logInfo = {},
            logWarn = {},
        )
        assertNotNull(outcome2)
        assertFalse(outcome2!!.executed)
        assertEquals("inplace_repin_failed", outcome2.action)
        assertTrue(outcome2.scheduledRecreateForNextStart)
        assertTrue(outcome2.escalatedToStop)
        assertEquals(1, stopped2.size)
        assertEquals(DisplayErrorCodes.CAPTURE_STALE, stopped2.single().first)
        assertEquals(
            listOf("release_auto_touches", "repin:com.miHoYo.Planet@2", "mark_recreate_next_start", "stop_for_failure:CAPTURE_STALE"),
            events2,
        )

        // 3. 原虚拟屏已丢失 -> 标记下次重建并安全退化至受控停机，绝不让运行中的 MaaRunner 滞留无效屏
        var recreateMarked3 = false
        val stopped3 = mutableListOf<String>()
        val outcome3 = executeStaleFrameVerdict(
            verdict = recoverVerdict,
            releaseAutomationTouches = {},
            recoveryInProgress = AtomicBoolean(false),
            isDestroyed = { false },
            isBackgroundMode = { true },
            isRunnerRunning = { true },
            activeVirtualDisplayId = { DefaultDisplayConfig.DISPLAY_NONE },
            currentDisplayGeneration = { 0L },
            resolveTargetPackage = { null },
            isTargetOnDisplay = { _, _ -> false },
            ensureDisplayAwake = { false },
            refreshDisplayReadback = { false },
            repinAppToDisplay = { _, _ -> false },
            markVirtualDisplayNeedsRecreate = { recreateMarked3 = true },
            onStopForFailure = { code, _ -> stopped3 += code },
            logInfo = {},
            logWarn = {},
        )
        assertNotNull(outcome3)
        assertFalse(outcome3!!.executed)
        assertEquals("vd_lost_stop", outcome3.action)
        assertTrue(recreateMarked3)
        assertTrue(outcome3.escalatedToStop)
        assertEquals(listOf(DisplayErrorCodes.CAPTURE_STALE), stopped3)

        // 4. STOP_AND_DIAGNOSE 正常触发业务熔断停机
        val stopped4 = mutableListOf<Pair<String, String>>()
        val stopOutcome = executeStaleFrameVerdict(
            verdict = recoverVerdict.copy(recoveryAction = RecoveryAction.STOP_AND_DIAGNOSE),
            releaseAutomationTouches = {},
            recoveryInProgress = AtomicBoolean(false),
            isDestroyed = { false },
            isBackgroundMode = { true },
            isRunnerRunning = { true },
            activeVirtualDisplayId = { 2 },
            currentDisplayGeneration = { 2L },
            resolveTargetPackage = { null },
            isTargetOnDisplay = { _, _ -> false },
            ensureDisplayAwake = { true },
            refreshDisplayReadback = { true },
            repinAppToDisplay = { _, _ -> false },
            onStopForFailure = { code, reason -> stopped4 += code to reason },
            logInfo = {},
            logWarn = {},
        )
        assertNull(stopOutcome)
        assertEquals(listOf(DisplayErrorCodes.CAPTURE_STALE to "stalled"), stopped4)
    }
}
