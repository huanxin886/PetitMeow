package com.aliothmoon.maafw.remote

import android.content.Context
import com.aliothmoon.maafw.capability.AgentProbeBridge
import com.aliothmoon.maafw.capability.AnchorOverrideStore
import com.aliothmoon.maafw.capability.AndroidCapabilityPlatform
import com.aliothmoon.maafw.capability.CapabilityPlatform
import com.aliothmoon.maafw.capability.CapabilityResult
import com.aliothmoon.maafw.capability.ConfigBackupManager
import com.aliothmoon.maafw.capability.DefaultCapabilityContext
import com.aliothmoon.maafw.capability.OfflineOcrEngine
import com.aliothmoon.maafw.capability.PageLoopStore
import com.aliothmoon.maafw.capability.RedeemCodeStore
import com.aliothmoon.maafw.capability.SessionOverrideStore
import com.aliothmoon.maafw.capability.buildVirtualDisplayTools
import com.aliothmoon.maafw.config.UserConfigurationStore
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.i18n.LocalizedTextRenderer
import com.aliothmoon.maafw.privileged.FakePrivilegedService
import com.aliothmoon.maafw.privileged.FakePrivilegedServicePort
import com.aliothmoon.maafw.privileged.RemoteAccessPort
import com.aliothmoon.maafw.project.PiInstaller
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.runner.RunLauncher
import com.aliothmoon.maafw.runner.RunLogRecorder
import com.aliothmoon.maafw.runner.RunSessionLogStore
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.settings.AppSettingsManager
import io.mockk.coEvery
import io.mockk.every
import io.mockk.mockk
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.runBlocking
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

/**
 * 回归验证 `RemoteServiceImpl` 与 `game_hold_and_capture` 的拖拽前静止时长（`holdBeforeDragMs`）保护：
 * - 修复原 `DOWN` 后仅停 `15ms` 即拖动的过早拖动陷阱（易被 Unity 误判为滑屏转镜而非抛竿蓄力）；
 * - 校验默认 `260ms`（>= 250ms 门槛）、参数化覆盖、无位移不额外等待、截帧失败仍保证 `touchUp`；
 * - 校验 `AndroidCapabilityPlatform` 优先调用 AIDL #113 `holdAndSaveDisplayFrameWithPreDrag`，
 *   面对旧版远端抛出 `AbstractMethodError` 时优雅回退 AIDL #103 `holdAndSaveDisplayFrame`。
 */
class RemoteServiceHoldPreDragTest {

    @get:Rule
    val temp = TemporaryFolder()

    @Test
    fun `executeHoldAndSaveDisplayFrame 在拖拽前严格静止默认260ms再开始平滑移动`() {
        val timeline = mutableListOf<String>()

        val ok = executeHoldAndSaveDisplayFrame(
            startX = 1132,
            startY = 526,
            moveToX = 1040,
            moveToY = 480,
            holdBeforeDragMs = RemoteServiceImpl.DEFAULT_HOLD_BEFORE_DRAG_MS,
            holdMs = 300,
            releaseAfter = true,
            clampCoord = { x, y -> x to y },
            touchDown = { x, y ->
                timeline += "down:$x,$y"
                true
            },
            touchMove = { x, y -> timeline += "move:$x,$y" },
            touchUp = { x, y -> timeline += "up:$x,$y" },
            sleepMs = { ms -> timeline += "sleep:$ms" },
            captureFrame = {
                timeline += "capture"
                true
            },
        )

        assertTrue(ok)
        assertEquals("down:1132,526", timeline[0])
        assertEquals("sleep:260", timeline[1])
        assertEquals("sleep:15", timeline[2])
        assertTrue(timeline[3].startsWith("move:"))
        // 首次 move 之前累计静止时间 >= 260ms（260 + 15 = 275ms），彻底避开 250ms 门槛
        val firstMoveIdx = timeline.indexOfFirst { it.startsWith("move:") }
        val dwellBeforeFirstMoveMs = timeline.subList(0, firstMoveIdx)
            .filter { it.startsWith("sleep:") }
            .sumOf { it.removePrefix("sleep:").toLong() }
        assertTrue("expected >= 260ms before first move, got $dwellBeforeFirstMoveMs", dwellBeforeFirstMoveMs >= 260L)
        assertEquals(4, timeline.count { it.startsWith("move:") })
        assertEquals("move:1040,480", timeline.last { it.startsWith("move:") })
        assertEquals("sleep:300", timeline[timeline.indexOf("capture") - 1])
        assertEquals("up:1040,480", timeline.last())
    }

    @Test
    fun `executeHoldAndSaveDisplayFrame 无位移不额外等待且截帧失败时兜底抬手`() {
        val timeline = mutableListOf<String>()

        val ok = executeHoldAndSaveDisplayFrame(
            startX = 1132,
            startY = 526,
            moveToX = -1,
            moveToY = -1,
            holdBeforeDragMs = RemoteServiceImpl.DEFAULT_HOLD_BEFORE_DRAG_MS,
            holdMs = 120,
            releaseAfter = false,
            clampCoord = { x, y -> x to y },
            touchDown = { x, y ->
                timeline += "down:$x,$y"
                true
            },
            touchMove = { x, y -> timeline += "move:$x,$y" },
            touchUp = { x, y -> timeline += "up:$x,$y" },
            sleepMs = { ms -> timeline += "sleep:$ms" },
            captureFrame = {
                timeline += "capture_fail"
                false
            },
        )

        assertFalse(ok)
        assertEquals(
            listOf("down:1132,526", "sleep:120", "capture_fail", "up:1132,526"),
            timeline,
        )
    }

    @Test
    fun `executeHoldAndSaveDisplayFrame 参数化holdBeforeDragMs支持0与上限钳位`() {
        val zeroTimeline = mutableListOf<String>()
        assertTrue(
            executeHoldAndSaveDisplayFrame(
                startX = 100,
                startY = 100,
                moveToX = 200,
                moveToY = 100,
                holdBeforeDragMs = 0,
                holdMs = 50,
                releaseAfter = true,
                clampCoord = { x, y -> x to y },
                touchDown = { _, _ -> zeroTimeline += "down"; true },
                touchMove = { _, _ -> zeroTimeline += "move" },
                touchUp = { _, _ -> zeroTimeline += "up" },
                sleepMs = { ms -> zeroTimeline += "sleep:$ms" },
                captureFrame = { zeroTimeline += "capture"; true },
            ),
        )
        assertEquals("down", zeroTimeline[0])
        assertEquals("sleep:15", zeroTimeline[1])

        val clampedTimeline = mutableListOf<String>()
        assertTrue(
            executeHoldAndSaveDisplayFrame(
                startX = 100,
                startY = 100,
                moveToX = 200,
                moveToY = 100,
                holdBeforeDragMs = 9_999,
                holdMs = 50,
                releaseAfter = true,
                clampCoord = { x, y -> x to y },
                touchDown = { _, _ -> clampedTimeline += "down"; true },
                touchMove = { _, _ -> clampedTimeline += "move" },
                touchUp = { _, _ -> clampedTimeline += "up" },
                sleepMs = { ms -> clampedTimeline += "sleep:$ms" },
                captureFrame = { clampedTimeline += "capture"; true },
            ),
        )
        assertEquals("sleep:${RemoteServiceImpl.MAX_HOLD_BEFORE_DRAG_MS}", clampedTimeline[1])
    }

    @Test
    fun `AndroidCapabilityPlatform优先调用AIDL113并在旧远端AbstractMethodError时回退AIDL103`() = runBlocking {
        val service = FakePrivilegedService().apply {
            fakeVirtualDisplayId = 5
            virtualDisplayInfoJson = """{"displayId":5,"width":1920,"height":1080,"dpi":280}"""
            holdAndSaveResult = true
        }
        val appSettings = mockk<AppSettingsManager>(relaxed = true).apply {
            every { startupBackend } returns MutableStateFlow(RemoteBackend.SHIZUKU)
            every { runMode } returns MutableStateFlow(RunMode.BACKGROUND)
        }
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.Unconfined)
        val context = mockk<Context>(relaxed = true).apply {
            every { applicationContext } returns this
        }
        val platform = AndroidCapabilityPlatform(
            context = context,
            projectRepository = mockk<ProjectRepository>(relaxed = true),
            configurationStore = mockk<UserConfigurationStore>(relaxed = true),
            runnerPort = mockk<RunnerPort>(relaxed = true),
            runLauncher = mockk<RunLauncher>(relaxed = true),
            runLogRecorder = mockk<RunLogRecorder>(relaxed = true),
            sessionLogStore = mockk<RunSessionLogStore>(relaxed = true),
            servicePort = FakePrivilegedServicePort(service),
            remoteAccessPort = mockk<RemoteAccessPort>(relaxed = true),
            appSettings = appSettings,
            piInstaller = mockk<PiInstaller>(relaxed = true),
            textRenderer = mockk<LocalizedTextRenderer>(relaxed = true),
            backgroundScope = scope,
            backupManager = mockk<ConfigBackupManager>(relaxed = true),
            anchorStore = mockk<AnchorOverrideStore>(relaxed = true),
            redeemCodeStore = mockk<RedeemCodeStore>(relaxed = true),
            pageLoopStore = mockk<PageLoopStore>(relaxed = true),
            sessionOverrideStore = mockk<SessionOverrideStore>(relaxed = true),
            probeBridge = mockk<AgentProbeBridge>(relaxed = true),
            ocrEngine = mockk<OfflineOcrEngine>(relaxed = true),
        )
        try {
            // 1. 新远端优先走 AIDL #113 并传入默认 260ms
            val resDefault = platform.holdAndCapture(
                x = 1132,
                y = 526,
                moveToX = 1050,
                moveToY = 480,
                holdMs = 300,
                framePath = "/tmp/frame.png",
                releaseAfter = true,
                contact = 0,
            ).getOrThrow()
            assertTrue(resDefault)
            val call1 = service.holdAndSaveCalls.last()
            assertTrue(call1.usedPreDragApi)
            assertEquals(CapabilityPlatform.DEFAULT_HOLD_BEFORE_DRAG_MS, call1.holdBeforeDragMs)
            assertEquals(1698, call1.x)
            assertEquals(789, call1.y)

            // 2. 旧远端缺少 AIDL #113 时平滑降级 AIDL #103
            service.throwOnPreDragApi = AbstractMethodError("legacy remote without #113")
            val resFallback = platform.holdAndCapture(
                x = 1132,
                y = 526,
                moveToX = 1050,
                moveToY = 480,
                holdMs = 300,
                framePath = "/tmp/frame2.png",
                releaseAfter = true,
                contact = 0,
                holdBeforeDragMs = 320,
            ).getOrThrow()
            assertTrue(resFallback)
            val call2 = service.holdAndSaveCalls.last()
            assertFalse(call2.usedPreDragApi)
            assertEquals(300, call2.holdMs)
        } finally {
            scope.cancel()
        }
    }

    @Test
    fun `game_hold_and_capture工具默认透传260ms并支持自定义hold_before_drag_ms`() = runBlocking {
        val rootDir = temp.newFolder("cap_root")
        val recordedPreDrag = mutableListOf<Int>()
        val platform = mockk<CapabilityPlatform>(relaxed = true) {
            every { appFilesRoot() } returns rootDir
            coEvery {
                holdAndCapture(any(), any(), any(), any(), any(), any(), any(), any(), any())
            } answers {
                val framePath = arg<String>(5)
                val preDrag = arg<Int>(8)
                recordedPreDrag += preDrag
                File(framePath).apply {
                    parentFile?.mkdirs()
                    writeBytes(byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47))
                }
                Result.success(true)
            }
        }
        val tool = buildVirtualDisplayTools(platform).first { it.name == "game_hold_and_capture" }
        val ctx = DefaultCapabilityContext(platform, permissionChecker = { true })

        // 1. 不传 hold_before_drag_ms -> 默认 260ms
        val defaultRes = tool.execute(
            ctx,
            buildJsonObject {
                put("x", 1132)
                put("y", 526)
                put("move_to_x", 1060)
                put("move_to_y", 490)
                put("hold_seconds", 0.3)
                put("mask_uid", false)
            },
        )
        assertTrue("Expected Success, got $defaultRes", defaultRes is CapabilityResult.Success)
        assertEquals(260, (defaultRes as CapabilityResult.Success).data["hold_before_drag_ms"]!!.jsonPrimitive.int)

        // 2. 传自定义 hold_before_drag_ms = 340
        val customRes = tool.execute(
            ctx,
            buildJsonObject {
                put("x", 1132)
                put("y", 526)
                put("move_to_x", 1060)
                put("move_to_y", 490)
                put("hold_before_drag_ms", 340)
                put("hold_seconds", 0.3)
                put("mask_uid", false)
            },
        )
        assertTrue("Expected Success, got $customRes", customRes is CapabilityResult.Success)
        assertEquals(340, (customRes as CapabilityResult.Success).data["hold_before_drag_ms"]!!.jsonPrimitive.int)
        assertEquals(listOf(260, 340), recordedPreDrag)
    }
}
