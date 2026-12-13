package com.aliothmoon.maafw.capability

import android.content.Context
import com.aliothmoon.maafw.RemoteService
import com.aliothmoon.maafw.config.UserConfigurationStore
import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.i18n.LocalizedTextRenderer
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.privileged.RemoteAccessPort
import com.aliothmoon.maafw.project.PiInstaller
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.runner.DisplayResolutionConfigState
import com.aliothmoon.maafw.runner.DisplayResolutionPolicy
import com.aliothmoon.maafw.runner.DisplayResolutionResolver
import com.aliothmoon.maafw.runner.ResolutionPreset
import com.aliothmoon.maafw.runner.ResolutionPresets
import com.aliothmoon.maafw.runner.RunLauncher
import com.aliothmoon.maafw.runner.RunLogRecorder
import com.aliothmoon.maafw.runner.RunSessionLogStore
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.settings.AppSettingsManager
import io.mockk.coEvery
import io.mockk.every
import io.mockk.mockk
import io.mockk.verify
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * 回归验证缺陷 #3：`manageVirtualDisplay(create/recreate, 1080P)` 必须同步持久化
 * `MANUAL_FIXED` + 目标档位，确保随后的 `MaaFrameworkRunnerPort` 仍保持 1080P 不被覆写回 720P。
 */
class VirtualDisplayPresetPersistenceTest {

    private class Harness(
        private val startDisplayReturnId: Int = 7,
    ) {
        val resolutionPresetFlow = MutableStateFlow(ResolutionPresets.default)
        val resolutionPolicyFlow = MutableStateFlow(DisplayResolutionPolicy.FOLLOW_RESOURCE)
        val backendFlow = MutableStateFlow(RemoteBackend.SHIZUKU)
        val runModeFlow = MutableStateFlow(RunMode.BACKGROUND)
        val telemetryFlow = MutableStateFlow(false)

        val setResolutionCalls = mutableListOf<Triple<Int, Int, Int>>()
        var currentDisplayId: Int = -1
        var currentWidth: Int = 1280
        var currentHeight: Int = 720
        var currentDpi: Int = 240

        val remoteService: RemoteService = mockk<RemoteService>(relaxed = true).apply {
            every { setVirtualDisplayMode(any()) } returns true
            every { stopVirtualDisplay() } answers {
                currentDisplayId = -1
            }
            every { setVirtualDisplayResolution(any(), any(), any()) } answers {
                val w = firstArg<Int>()
                val h = secondArg<Int>()
                val dpi = thirdArg<Int>()
                setResolutionCalls += Triple(w, h, dpi)
                currentWidth = w
                currentHeight = h
                currentDpi = dpi
            }
            every { startVirtualDisplay() } answers {
                currentDisplayId = startDisplayReturnId
                startDisplayReturnId
            }
            every { getVirtualDisplayInfo() } answers {
                """{"displayId":$currentDisplayId,"width":$currentWidth,"height":$currentHeight,"dpi":$currentDpi,"flagTier":0,"mode":${DisplayMode.BACKGROUND}}"""
            }
            every { getVisiblePackages(any()) } returns emptyList()
        }

        val servicePort: PrivilegedServicePort = mockk<PrivilegedServicePort>(relaxed = true).apply {
            every { serviceOrNull() } returns remoteService
            coEvery { callOrRestart<Any?>(any(), any(), any(), any()) } answers {
                val svc = firstArg<RemoteService>()
                val block = arg<(RemoteService) -> Any?>(3)
                block(svc)
            }
        }

        val policyWriteOrder = mutableListOf<String>()
        val appSettings: AppSettingsManager = mockk<AppSettingsManager>(relaxed = true).apply {
            every { startupBackend } returns backendFlow
            every { runMode } returns runModeFlow
            every { telemetryEnabled } returns telemetryFlow
            every { resolutionPreset } returns resolutionPresetFlow
            every { resolutionPolicy } returns resolutionPolicyFlow
            coEvery { setResolutionPolicy(any()) } answers {
                val next = firstArg<DisplayResolutionPolicy>()
                policyWriteOrder += "policy:${next.wire}"
                resolutionPolicyFlow.value = next
            }
            coEvery { setResolutionPreset(any()) } answers {
                val next = firstArg<ResolutionPreset>()
                policyWriteOrder += "preset:${next.label}"
                resolutionPresetFlow.value = next
            }
        }

        val scope = CoroutineScope(SupervisorJob() + Dispatchers.Unconfined)
        val context: Context = mockk<Context>(relaxed = true).apply {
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
            servicePort = servicePort,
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

        fun close() = scope.cancel()
    }

    @Test
    fun recreate1080p_persistsManualFixedPresetAndKeeps1080pForSubsequentRunnerStart() = runBlocking {
        val h = Harness(startDisplayReturnId = 7)
        try {
            assertEquals("720P", h.appSettings.resolutionPreset.value.label)
            assertEquals(DisplayResolutionPolicy.FOLLOW_RESOURCE, h.appSettings.resolutionPolicy.value)

            val result = h.platform.manageVirtualDisplay(
                action = "recreate",
                preset = "1080P",
                packageName = "com.example.game",
                forceStop = false,
            ).getOrThrow()

            assertEquals("true", result["succeeded"].toString())
            assertEquals("1920", result["width"].toString())
            assertEquals("1080", result["height"].toString())
            assertEquals("280", result["dpi"].toString())

            // 先锁定 MANUAL_FIXED 再写入 1080P，确保并发观察者不会被 FOLLOW_RESOURCE 覆写
            assertEquals(
                listOf("policy:${DisplayResolutionPolicy.MANUAL_FIXED.wire}", "preset:1080P"),
                h.policyWriteOrder,
            )
            assertEquals(DisplayResolutionPolicy.MANUAL_FIXED, h.appSettings.resolutionPolicy.value)
            assertEquals("1080P", h.appSettings.resolutionPreset.value.label)
            assertEquals(1920, h.appSettings.resolutionPreset.value.resolution.width)
            assertEquals(1080, h.appSettings.resolutionPreset.value.resolution.height)
            assertEquals(280, h.appSettings.resolutionPreset.value.dpi)

            // 模拟资源包仍推荐 720P：因策略已锁定 MANUAL_FIXED，不得将 1080P 覆写回 720P
            val afterResourceSync = DisplayResolutionResolver.onResourceSelected(
                state = DisplayResolutionConfigState(
                    selected = h.appSettings.resolutionPreset.value,
                    policy = h.appSettings.resolutionPolicy.value,
                ),
                resourceName = "default",
                resourcePaths = listOf("base"),
            )
            assertEquals("1080P", afterResourceSync.state.selected.label)

            // 模拟 MaaFrameworkRunnerPort.kt:734-738 随后 start_task 读取 resolutionPreset() 并下发分辨率
            val runnerPreset = h.appSettings.resolutionPreset.value
            h.remoteService.setVirtualDisplayResolution(
                runnerPreset.resolution.width,
                runnerPreset.resolution.height,
                runnerPreset.dpi,
            )
            assertEquals(
                listOf(Triple(1920, 1080, 280), Triple(1920, 1080, 280)),
                h.setResolutionCalls,
            )
        } finally {
            h.close()
        }
    }

    @Test
    fun create1080p_persistsManualFixedPreset() = runBlocking {
        val h = Harness(startDisplayReturnId = 9)
        try {
            val result = h.platform.manageVirtualDisplay(
                action = "create",
                preset = "1080p",
                packageName = "com.example.game",
                forceStop = false,
            ).getOrThrow()

            assertEquals("true", result["succeeded"].toString())
            assertEquals(DisplayResolutionPolicy.MANUAL_FIXED, h.appSettings.resolutionPolicy.value)
            assertEquals("1080P", h.appSettings.resolutionPreset.value.label)
        } finally {
            h.close()
        }
    }

    @Test
    fun failedStartOrNullPreset_doesNotOverwriteAppSettings() = runBlocking {
        val failedHarness = Harness(startDisplayReturnId = -1)
        try {
            val failed = failedHarness.platform.manageVirtualDisplay(
                action = "recreate",
                preset = "1080P",
                packageName = "com.example.game",
                forceStop = false,
            ).getOrThrow()

            assertEquals("false", failed["succeeded"].toString())
            assertTrue(failedHarness.policyWriteOrder.isEmpty())
            assertEquals("720P", failedHarness.appSettings.resolutionPreset.value.label)
            assertEquals(DisplayResolutionPolicy.FOLLOW_RESOURCE, failedHarness.appSettings.resolutionPolicy.value)
        } finally {
            failedHarness.close()
        }

        val nullPresetHarness = Harness(startDisplayReturnId = 8)
        try {
            nullPresetHarness.platform.manageVirtualDisplay(
                action = "recreate",
                preset = null,
                packageName = "com.example.game",
                forceStop = false,
            ).getOrThrow()

            assertTrue(nullPresetHarness.policyWriteOrder.isEmpty())
            verify(exactly = 0) { nullPresetHarness.remoteService.setVirtualDisplayResolution(any(), any(), any()) }
        } finally {
            nullPresetHarness.close()
        }
    }
}
