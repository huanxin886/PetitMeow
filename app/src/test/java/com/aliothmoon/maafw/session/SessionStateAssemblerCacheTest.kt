package com.aliothmoon.maafw.session

import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.OverlayControlMode
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.TaskDefinition
import com.aliothmoon.maafw.domain.TaskGroupDefinition
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.privileged.RemoteAccessState
import com.aliothmoon.maafw.privileged.ShizukuReadiness
import com.aliothmoon.maafw.privileged.SystemPermissionState
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.ResolutionPresets
import com.aliothmoon.maafw.runner.RunPlanBuilder
import com.aliothmoon.maafw.runner.RunnerPhase
import com.aliothmoon.maafw.runner.RunnerState
import com.aliothmoon.maafw.settings.FakeAppSettingsGateway
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.atomic.AtomicInteger
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.JsonObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import timber.log.Timber

class SessionStateAssemblerCacheTest {

    private fun sampleDefinition(): ProjectDefinition = ProjectDefinition(
        name = "demo",
        version = "1",
        controllers = listOf(ControllerDefinition()),
        resources = listOf(ResourceDefinition("官服", listOf("./base"))),
        tasks = listOf(
            TaskDefinition(
                name = "启动游戏",
                entry = "Start",
                label = "启动游戏",
                description = null,
                groups = emptyList(),
                optionNames = emptyList(),
                pipelineOverride = JsonObject(emptyMap()),
                controllers = emptyList(),
                resources = emptyList(),
                defaultCheck = true,
            ),
        ),
        groups = listOf(TaskGroupDefinition(name = "ungrouped", isUngrouped = true)),
        options = emptyMap(),
        templates = emptyList(),
        translations = emptyMap(),
    )

    private fun sampleConfig(cfgId: String = "cfg-1"): UserConfiguration {
        val id = RunConfigurationId(cfgId)
        return UserConfiguration(
            initialized = true,
            activeConfigurationId = id,
            configurations = listOf(
                RunConfiguration(
                    id = id,
                    name = "默认方案",
                    tasks = listOf(ConfiguredTask(taskName = "启动游戏", enabled = true, instanceId = "inst-1")),
                ),
            ),
        )
    }

    private fun privilegedSnapshot(backend: RemoteBackend = RemoteBackend.SHIZUKU): PrivilegedSnapshot =
        PrivilegedSnapshot(
            access = RemoteAccessState(configuredBackend = backend),
            granting = false,
            readiness = ShizukuReadiness(),
            serviceState = PrivilegedServiceState.Connected,
            systemPermissions = SystemPermissionState(),
        )

    private fun settingsSnapshot(debugMode: Boolean = false): SettingsSnapshot =
        SettingsSnapshot(
            runMode = RunMode.BACKGROUND,
            overlayControlMode = OverlayControlMode.FLOAT_BALL,
            screenSaverEnabled = false,
            resolutionPreset = ResolutionPresets.default,
            debugMode = debugMode,
        )

    @Test
    fun `buildUiState caches RunPlanBuilder result across runner ticks and passes emitDebugLog false`() {
        val buildCalls = AtomicInteger(0)
        val observedEmitFlags = CopyOnWriteArrayList<Boolean>()
        val assembler = SessionStateAssembler(
            buildRunPlan = { def, cfg, emitDebugLog ->
                buildCalls.incrementAndGet()
                observedEmitFlags += emitDebugLog
                RunPlanBuilder.build(def, cfg, emitDebugLog = emitDebugLog)
            },
        )
        val project = ProjectState.Ready(sampleDefinition(), emptyList())
        val config = sampleConfig()
        val priv = privilegedSnapshot(RemoteBackend.SHIZUKU)

        // 模拟高频 runner 状态/设置变化 tick：同 (project, config, backend) 下仅构建一次 RunPlan
        repeat(50) { tick ->
            val runner = RunnerState(
                phase = if (tick % 2 == 0) RunnerPhase.Idle else RunnerPhase.Running,
            )
            assembler.buildUiState(
                project = project,
                config = config,
                runner = runner,
                privileged = priv,
                settings = settingsSnapshot(debugMode = tick % 3 == 0),
            )
        }

        assertEquals(1, buildCalls.get())
        assertEquals(listOf(false), observedEmitFlags.toList())
    }

    @Test
    fun `buildUiState invalidates patrol summary cache when config backend or project changes`() {
        val buildCalls = AtomicInteger(0)
        val assembler = SessionStateAssembler(
            buildRunPlan = { def, cfg, emitDebugLog ->
                buildCalls.incrementAndGet()
                RunPlanBuilder.build(def, cfg, emitDebugLog = emitDebugLog)
            },
        )
        val project1 = ProjectState.Ready(sampleDefinition(), emptyList())
        val config1 = sampleConfig("cfg-1")

        assembler.buildUiState(project1, config1, RunnerState(), privilegedSnapshot(RemoteBackend.SHIZUKU), settingsSnapshot())
        assertEquals(1, buildCalls.get())

        // 切后端命中失配 -> 重算
        assembler.buildUiState(project1, config1, RunnerState(), privilegedSnapshot(RemoteBackend.ACCESSIBILITY), settingsSnapshot())
        assertEquals(2, buildCalls.get())

        // 配置引用变更 -> 重算
        val config2 = config1.copy(themeMode = com.aliothmoon.maafw.domain.ThemeMode.Dark)
        assembler.buildUiState(project1, config2, RunnerState(), privilegedSnapshot(RemoteBackend.ACCESSIBILITY), settingsSnapshot())
        assertEquals(3, buildCalls.get())

        // 项目实例变更 -> 重算
        val project2 = ProjectState.Ready(sampleDefinition(), emptyList())
        assembler.buildUiState(project2, config2, RunnerState(), privilegedSnapshot(RemoteBackend.ACCESSIBILITY), settingsSnapshot())
        assertEquals(4, buildCalls.get())

        // 再次以相同三元组调用 -> 命中缓存不重算
        assembler.buildUiState(project2, config2, RunnerState(phase = RunnerPhase.Running), privilegedSnapshot(RemoteBackend.ACCESSIBILITY), settingsSnapshot())
        assertEquals(4, buildCalls.get())
    }

    @Test
    fun `buildUiState emits zero RunPlan Timber logs while direct RunPlanBuilder default still logs`() {
        val runPlanLogs = CopyOnWriteArrayList<String>()
        val recordingTree = object : Timber.DebugTree() {
            override fun log(priority: Int, tag: String?, message: String, t: Throwable?) {
                if (tag == "RunPlan") {
                    runPlanLogs += message
                }
            }
        }
        Timber.plant(recordingTree)
        try {
            val definition = sampleDefinition()
            val config = sampleConfig()
            val project = ProjectState.Ready(definition, emptyList())
            val assembler = SessionStateAssembler()

            repeat(10) {
                assembler.buildUiState(
                    project = project,
                    config = config,
                    runner = RunnerState(),
                    privileged = privilegedSnapshot(),
                    settings = settingsSnapshot(),
                )
            }
            assertTrue("SessionStateAssembler must suppress RunPlan Timber spam", runPlanLogs.isEmpty())

            // 直接调用默认 RunPlanBuilder.build（发往真实 runner）仍保留诊断日志
            RunPlanBuilder.build(definition, config)
            assertEquals(1, runPlanLogs.size)
        } finally {
            Timber.uproot(recordingTree)
        }
    }

    @Test
    fun `buildSettingsFlow and buildUiState propagate disableLivePreview from AppSettingsGateway`() = runTest {
        val settingsGateway = FakeAppSettingsGateway()
        val assembler = SessionStateAssembler()
        val project = ProjectState.Ready(sampleDefinition(), emptyList())
        val config = sampleConfig()

        val initialSettings = assembler.buildSettingsFlow(settingsGateway).first()
        assertFalse(initialSettings.disableLivePreview)
        assertFalse(
            assembler.buildUiState(project, config, RunnerState(), privilegedSnapshot(), initialSettings)
                .disableLivePreview,
        )

        settingsGateway.setDisableLivePreview(true)
        val updatedSettings = assembler.buildSettingsFlow(settingsGateway).first()
        assertTrue(updatedSettings.disableLivePreview)
        assertTrue(
            assembler.buildUiState(project, config, RunnerState(), privilegedSnapshot(), updatedSettings)
                .disableLivePreview,
        )
    }
}
