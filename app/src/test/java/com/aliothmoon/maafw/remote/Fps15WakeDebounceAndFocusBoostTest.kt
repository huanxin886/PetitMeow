package com.aliothmoon.maafw.remote

import android.os.SystemClock
import android.view.Display
import com.aliothmoon.maafw.constant.AndroidVersions
import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.remote.internal.PowerController
import com.aliothmoon.maafw.remote.internal.VirtualDisplayManager
import com.aliothmoon.maafw.settings.AppSettings
import com.aliothmoon.maafw.settings.AppSettingsManager
import com.aliothmoon.maafw.third.Ln
import com.aliothmoon.maafw.third.wrappers.DisplayManager
import com.aliothmoon.maafw.third.wrappers.PowerManager
import io.mockk.every
import io.mockk.just
import io.mockk.mockk
import io.mockk.mockkStatic
import io.mockk.runs
import io.mockk.unmockkStatic
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

/**
 * 核验 Commit 4 锁 15 帧与退屏保活专项修复：
 * 1. executeStartRun 在后台模式起跑前必先唤醒休眠 DisplayGroup，主屏模式绝不触发；
 * 2. PreviewDetachDebouncer 消除全屏/小窗 SurfaceView 切换抖动，真正退屏后启用独立组有界宽限且严守息屏/Display #0 红线；
 * 3. Top-Focus 实验开关（默认关闭）省略 STEAL_TOP_FOCUS_DISABLED + 高刷刷新率推导 + 退屏/停机必归还主屏 Display #0 焦点；
 * 4. virtualDisplayFocusBoost 默认关闭且严禁进入跨机 PORTABLE_SETTINGS。
 */
class Fps15WakeDebounceAndFocusBoostTest {

    private val defaultDisplayManager = PowerController.displayManager
    private val defaultPowerManager = PowerController.powerManager
    private val defaultSystemAwake = PowerController.systemAwake
    private val defaultElapsed = PowerController.elapsedRealtimeMs
    private val displayManager = mockk<DisplayManager>()
    private val powerManager = mockk<PowerManager>(relaxed = true)
    private var awake = true
    private var nowMs = 10_000L

    @Before
    fun setUp() {
        mockkStatic(Ln::class, SystemClock::class)
        every { Ln.i(any<String>()) } just runs
        every { Ln.w(any<String>()) } just runs
        every { Ln.e(any<String>()) } just runs
        every { SystemClock.sleep(any()) } just runs

        PowerController.displayManager = { displayManager }
        PowerController.powerManager = { powerManager }
        PowerController.systemAwake = { awake }
        PowerController.elapsedRealtimeMs = { nowMs }
        awake = true
        nowMs = 10_000L
        VirtualDisplayManager.setFocusBoostEnabled(false)
    }

    @After
    fun tearDown() {
        PowerController.stopUserActivityKeepAlive()
        PowerController.displayManager = defaultDisplayManager
        PowerController.powerManager = defaultPowerManager
        PowerController.systemAwake = defaultSystemAwake
        PowerController.elapsedRealtimeMs = defaultElapsed
        VirtualDisplayManager.setFocusBoostEnabled(false)
        unmockkStatic(Ln::class, SystemClock::class)
    }

    @Test
    fun `executeStartRun wakes background display before blank and startRunner while isolating PRIMARY`() {
        val bgEvents = mutableListOf<String>()
        val startedBg = executeStartRun(
            displayMode = DisplayMode.BACKGROUND,
            setBgrConsumerActive = { bgEvents += "bgr:$it" },
            ensureDisplayAwake = { bgEvents += "ensure_awake" },
            blankIfVacant = { bgEvents += "blank" },
            startRunner = {
                bgEvents += "runner"
                true
            },
            startWatchdog = { bgEvents += "watchdog" },
            startStaleFrameGuard = { bgEvents += "stale" },
            syncKeepAlive = { bgEvents += "keepalive" },
            syncBgrConsumerOnReject = { bgEvents += "reject" },
        )
        assertTrue(startedBg)
        assertEquals(
            listOf("bgr:false", "ensure_awake", "blank", "runner", "watchdog", "stale", "keepalive"),
            bgEvents,
        )

        val primaryEvents = mutableListOf<String>()
        val startedPrimary = executeStartRun(
            displayMode = DisplayMode.PRIMARY,
            setBgrConsumerActive = { primaryEvents += "bgr:$it" },
            ensureDisplayAwake = { primaryEvents += "ensure_awake" },
            blankIfVacant = { primaryEvents += "blank" },
            startRunner = {
                primaryEvents += "runner"
                true
            },
            startWatchdog = { primaryEvents += "watchdog" },
            startStaleFrameGuard = { primaryEvents += "stale" },
            syncKeepAlive = { primaryEvents += "keepalive" },
            syncBgrConsumerOnReject = { primaryEvents += "reject" },
        )
        assertTrue(startedPrimary)
        assertFalse("PRIMARY mode must never invoke VD wake-up", "ensure_awake" in primaryEvents)

        // 起跑被拒或抛异常时绝不触发 onRunStartedBackground（避免主屏 Display #0 焦点永久泄漏）
        val rejectEvents = mutableListOf<String>()
        val rejected = executeStartRun(
            displayMode = DisplayMode.BACKGROUND,
            setBgrConsumerActive = { rejectEvents += "bgr:$it" },
            ensureDisplayAwake = { rejectEvents += "ensure_awake" },
            onRunStartedBackground = { rejectEvents += "focus_boost" },
            blankIfVacant = { rejectEvents += "blank" },
            startRunner = {
                rejectEvents += "runner_reject"
                false
            },
            startWatchdog = { rejectEvents += "watchdog" },
            startStaleFrameGuard = { rejectEvents += "stale" },
            syncKeepAlive = { rejectEvents += "keepalive" },
            syncBgrConsumerOnReject = { rejectEvents += "sync_reject" },
        )
        assertFalse(rejected)
        assertFalse("Rejected startRun must never apply focus boost", "focus_boost" in rejectEvents)
        assertEquals(listOf("bgr:false", "ensure_awake", "blank", "runner_reject", "sync_reject"), rejectEvents)

        val throwEvents = mutableListOf<String>()
        val thrown = runCatching {
            executeStartRun(
                displayMode = DisplayMode.BACKGROUND,
                setBgrConsumerActive = { throwEvents += "bgr:$it" },
                ensureDisplayAwake = { throwEvents += "ensure_awake" },
                onRunStartedBackground = { throwEvents += "focus_boost" },
                blankIfVacant = { throwEvents += "blank" },
                startRunner = { throw IllegalStateException("boom") },
                startWatchdog = { throwEvents += "watchdog" },
                startStaleFrameGuard = { throwEvents += "stale" },
                syncKeepAlive = { throwEvents += "keepalive" },
                syncBgrConsumerOnReject = { throwEvents += "sync_reject" },
            )
        }.exceptionOrNull()
        assertTrue(thrown is IllegalStateException)
        assertFalse("Throwing startRunner must never apply focus boost", "focus_boost" in throwEvents)
        assertTrue("Throwing startRunner must still restore BGR consumer", "sync_reject" in throwEvents)
    }

    @Test
    fun `PreviewDetachDebouncer cancels transient detach on fast reattach and commits genuine exit`() {
        val debouncer = PreviewDetachDebouncer(debounceMs = 3_000L)
        debouncer.onAttach()

        // 全屏 <-> 小窗切换在 300ms 内触发 detach -> attach，不得提交退屏回收
        val transientToken = debouncer.onDetach(nowMs = 1_000L)
        assertFalse(debouncer.shouldCommit(transientToken, nowMs = 1_200L))
        debouncer.onAttach()
        assertFalse(debouncer.shouldCommit(transientToken, nowMs = 5_000L))

        // 真正退屏满 3s 后才提交
        val exitToken = debouncer.onDetach(nowMs = 6_000L)
        assertFalse(debouncer.shouldCommit(exitToken, nowMs = 8_999L))
        assertTrue(debouncer.shouldCommit(exitToken, nowMs = 9_000L))
        // 幂等：同一 token 不重复提交
        assertFalse(debouncer.shouldCommit(exitToken, nowMs = 10_000L))
    }

    @Test
    fun `own-group detach grace keeps VD awake briefly while main screen is on and stops on sleep or Display 0`() {
        every { displayManager.getDisplayGroupId(7) } returns 2
        val decision = PowerController.resolveKeepAliveDecision(
            displayId = 7,
            taskKeepAlive = false,
            previewKeepAlive = false,
            detachGraceExpiresAtMs = nowMs + 60_000L,
        )
        assertEquals(7, decision?.displayId)
        assertEquals(PowerController.KEEP_ALIVE_MODE_OWN_GROUP_DETACH_GRACE, decision?.mode)

        // 主屏熄屏立即停机（严守电量红线）
        awake = false
        assertNull(
            PowerController.resolveKeepAliveDecision(
                displayId = 7,
                taskKeepAlive = false,
                previewKeepAlive = false,
                detachGraceExpiresAtMs = nowMs + 60_000L,
            ),
        )
        awake = true

        // 宽限过期立即停机
        assertNull(
            PowerController.resolveKeepAliveDecision(
                displayId = 7,
                taskKeepAlive = false,
                previewKeepAlive = false,
                detachGraceExpiresAtMs = nowMs,
            ),
        )

        // 共享主屏电源组（group 0）与主屏 Display #0 绝不启用退屏宽限
        every { displayManager.getDisplayGroupId(7) } returns 0
        assertNull(
            PowerController.resolveKeepAliveDecision(
                displayId = 7,
                taskKeepAlive = false,
                previewKeepAlive = false,
                detachGraceExpiresAtMs = nowMs + 60_000L,
            ),
        )
        assertNull(
            PowerController.resolveKeepAliveDecision(
                displayId = 0,
                taskKeepAlive = false,
                previewKeepAlive = false,
                detachGraceExpiresAtMs = nowMs + 60_000L,
            ),
        )
    }

    @Test
    fun `focus boost omits STEAL_TOP_FOCUS_DISABLED on tier 0, requests high refresh rate, and always restores Display 0`() {
        val stealDisabledBit = 1 shl 16

        // 默认关闭：保留 STEAL_TOP_FOCUS_DISABLED 且请求 60Hz
        val defaultTier0 = VirtualDisplayManager.flagTiers(AndroidVersions.API_34_ANDROID_14, focusBoost = false)
            .first().fold(0, Int::or)
        assertTrue(defaultTier0 and stealDisabledBit != 0)
        assertEquals(60f, DisplayManager.resolveRequestedRefreshRate(120f, false), 0.001f)

        // 开启增强：tier 0 省略 STEAL_TOP_FOCUS_DISABLED，tier 1 保留作为降级回退，中间档逐级剥离 DEVICE_DISPLAY_GROUP/OWN_FOCUS，
        // Android 14+ 另有一档不含 TRUSTED 的 OWN_DISPLAY_GROUP 兼容档，末档兼容
        val boostTiers = VirtualDisplayManager.flagTiers(AndroidVersions.API_34_ANDROID_14, focusBoost = true)
            .map { it.fold(0, Int::or) }
        assertEquals(6, boostTiers.size)
        assertFalse(boostTiers[0] and stealDisabledBit != 0)
        assertTrue(boostTiers[1] and stealDisabledBit != 0)
        assertEquals(120f, DisplayManager.resolveRequestedRefreshRate(120f, true), 0.001f)
        assertEquals(120f, DisplayManager.resolveRequestedRefreshRate(144f, true), 0.001f)
        assertEquals(60f, DisplayManager.resolveRequestedRefreshRate(60f, true), 0.001f)

        // 切焦点到虚拟屏 9 后，退屏/停机必须把焦点归还物理主屏 Display #0（绝不主屏失焦死锁）
        val wmCalls = mutableListOf<Int>()
        val imCalls = mutableListOf<Int>()
        VirtualDisplayManager.setFocusBoostEnabled(true)
        assertTrue(
            VirtualDisplayManager.applyFocusBoostIfEnabled(
                vdId = 9,
                setWindowFocus = { wmCalls += it; true },
                setInputFocus = { imCalls += it; true },
            ),
        )
        assertEquals(listOf(9), wmCalls)
        assertEquals(listOf(9), imCalls)
        assertEquals("focused_vd", VirtualDisplayManager.getFocusBoostState())

        assertTrue(
            VirtualDisplayManager.restoreMainDisplayFocusIfNeeded(
                setWindowFocus = { wmCalls += it; true },
                setInputFocus = { imCalls += it; true },
            ),
        )
        assertEquals(listOf(9, Display.DEFAULT_DISPLAY), wmCalls)
        assertEquals(listOf(9, Display.DEFAULT_DISPLAY), imCalls)
        assertEquals("restored_main", VirtualDisplayManager.getFocusBoostState())
        // 幂等：已还原后再次调用不重复触发
        assertFalse(
            VirtualDisplayManager.restoreMainDisplayFocusIfNeeded(
                setWindowFocus = { wmCalls += it; true },
                setInputFocus = { imCalls += it; true },
            ),
        )
    }

    @Test
    fun `virtualDisplayFocusBoost defaults to false and is excluded from portable export whitelist`() {
        assertEquals("false", AppSettings().virtualDisplayFocusBoost)
        assertFalse(
            "virtualDisplayFocusBoost is device/ROM specific and must not enter PORTABLE_SETTINGS",
            "virtualDisplayFocusBoost" in AppSettingsManager.portableSettingKeyNames(),
        )
        assertEquals(60_000L, CompatManualKeepAliveLease.DEFAULT_LEASE_DURATION_MS)
    }

    @Test
    fun `group 0 compat detach grace grants bounded 30s keepalive on Android 12+ and respects sleep, expiry, API 30 and Display 0`() {
        assertEquals(
            VirtualDisplayManager.OWN_GROUP_DETACH_GRACE_MS,
            VirtualDisplayManager.resolveDetachGraceDurationMs(displayGroupId = 2, sdkInt = AndroidVersions.API_34_ANDROID_14),
        )
        assertEquals(
            VirtualDisplayManager.COMPAT_GROUP0_DETACH_GRACE_MS,
            VirtualDisplayManager.resolveDetachGraceDurationMs(displayGroupId = 0, sdkInt = AndroidVersions.API_34_ANDROID_14),
        )
        assertEquals(
            0L,
            VirtualDisplayManager.resolveDetachGraceDurationMs(displayGroupId = 0, sdkInt = AndroidVersions.API_30_ANDROID_11),
        )
        assertEquals(
            0L,
            VirtualDisplayManager.resolveDetachGraceDurationMs(displayGroupId = -1, sdkInt = AndroidVersions.API_34_ANDROID_14),
        )

        every { displayManager.getDisplayGroupId(7) } returns 0
        val decision = PowerController.resolveKeepAliveDecision(
            displayId = 7,
            taskKeepAlive = false,
            previewKeepAlive = false,
            sdkInt = AndroidVersions.API_35_ANDROID_15,
            compatDetachGraceExpiresAtMs = nowMs + VirtualDisplayManager.COMPAT_GROUP0_DETACH_GRACE_MS,
        )
        assertEquals(7, decision?.displayId)
        assertEquals(PowerController.KEEP_ALIVE_MODE_COMPAT_DETACH_GRACE, decision?.mode)

        // 主屏熄屏立即停机
        awake = false
        assertNull(
            PowerController.resolveKeepAliveDecision(
                displayId = 7,
                taskKeepAlive = false,
                previewKeepAlive = false,
                sdkInt = AndroidVersions.API_35_ANDROID_15,
                compatDetachGraceExpiresAtMs = nowMs + 10_000L,
            ),
        )
        awake = true

        // Android 11 以下、过期或 Display #0 均严格拒绝
        assertNull(
            PowerController.resolveKeepAliveDecision(
                displayId = 7,
                taskKeepAlive = false,
                previewKeepAlive = false,
                sdkInt = AndroidVersions.API_30_ANDROID_11,
                compatDetachGraceExpiresAtMs = nowMs + 10_000L,
            ),
        )
        assertNull(
            PowerController.resolveKeepAliveDecision(
                displayId = 7,
                taskKeepAlive = false,
                previewKeepAlive = false,
                sdkInt = AndroidVersions.API_35_ANDROID_15,
                compatDetachGraceExpiresAtMs = nowMs,
            ),
        )
        assertNull(
            PowerController.resolveKeepAliveDecision(
                displayId = 0,
                taskKeepAlive = false,
                previewKeepAlive = false,
                sdkInt = AndroidVersions.API_35_ANDROID_15,
                compatDetachGraceExpiresAtMs = nowMs + 10_000L,
            ),
        )
    }

    @Test
    fun `MIC-02 focus boost does not mark applied when both wm and im fail, and does not misreport restored_main on restore failure`() {
        VirtualDisplayManager.setFocusBoostEnabled(true)

        // 1. wmOk 与 imOk 均为 false -> 返回 false，状态为 apply_failed，且不得伪置 focusBoostApplied=true
        var restoreCalls = 0
        assertFalse(
            VirtualDisplayManager.applyFocusBoostIfEnabled(
                vdId = 9,
                setWindowFocus = { false },
                setInputFocus = { false },
            ),
        )
        assertEquals("apply_failed", VirtualDisplayManager.getFocusBoostState())
        // 因为从未成功施加，后续 restore 不应重复下发无意义的 Display #0 归还调用
        assertFalse(
            VirtualDisplayManager.restoreMainDisplayFocusIfNeeded(
                setWindowFocus = { restoreCalls++; true },
                setInputFocus = { restoreCalls++; true },
            ),
        )
        assertEquals(0, restoreCalls)

        // 2. 单路成功 -> 记录 focused_vd_partial；归还两路均失败时必须记录 restore_failed 而非 restored_main
        assertTrue(
            VirtualDisplayManager.applyFocusBoostIfEnabled(
                vdId = 9,
                setWindowFocus = { true },
                setInputFocus = { false },
            ),
        )
        assertEquals("focused_vd_partial", VirtualDisplayManager.getFocusBoostState())

        assertFalse(
            VirtualDisplayManager.restoreMainDisplayFocusIfNeeded(
                setWindowFocus = { false },
                setInputFocus = { false },
            ),
        )
        assertEquals("restore_failed", VirtualDisplayManager.getFocusBoostState())
    }
}
