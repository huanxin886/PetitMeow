package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.domain.AgentDefinition
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.maa.MaaStatus
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.remote.canReuseLoadedAgents
import com.aliothmoon.maafw.settings.AppSettingsGateway
import com.aliothmoon.maafw.settings.AppSettingsManager
import com.aliothmoon.maafw.telemetry.RunDiagnosticReport
import com.aliothmoon.maafw.telemetry.RunDiagnosticsStore
import com.aliothmoon.maafw.telemetry.TelemetryController
import com.aliothmoon.maafw.telemetry.TelemetryRuntime
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportFormatter
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportScope
import io.github.huanxin886.petitmeow.core.logging.DiagnosticsHealth
import io.github.huanxin886.petitmeow.core.logging.EventOutcome
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import io.github.huanxin886.petitmeow.core.logging.ObservabilityRedactor
import io.github.huanxin886.petitmeow.core.logging.PlannedTaskSpec
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.StructuredLogEvent
import io.github.huanxin886.petitmeow.core.logging.TaskLifecycleStatus
import io.mockk.every
import io.mockk.mockk
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

/**
 * M2-KT 推理 EP 透传与 NNAPI/XNNPACK 诊断可见化单测：
 * 1. `InferenceEp` 五档解析（`auto`/`nnapi`/`xnnpack`/`cpu` + 历史兼容 `ncnn`）与本机非便携白名单守卫；
 * 2. `PETIT_INFERENCE_EP` 经 `PetitAgentEnv.build` / `resolveEffectivePiEnv` 稳定透传，且切换时失效复用重拉 Agent；
 * 3. `@@PETIT:METRIC@@` 与 `@@PETIT:TASK_RESULT@@` 上报的 `MODEL_EP_FALLBACK` / `MODEL_EP_CIRCUIT_OPEN` / 实际 EP，
 *    在 `RunDiagnosticsStore` 与 `DiagnosticExportFormatter` 脱敏摘要中清晰呈现且不污染成功任务错误码。
 */
class InferenceEpAndDiagnosticsM2Test {

    @get:Rule
    val temp = TemporaryFolder()

    @Test
    fun `InferenceEp exposes AUTO CPU NNAPI, maps retired values to AUTO, and stays non-portable`() {
        assertEquals(InferenceEp.AUTO, InferenceEp.fromWire(null))
        assertEquals(InferenceEp.AUTO, InferenceEp.fromWire(""))
        assertEquals(InferenceEp.AUTO, InferenceEp.fromWire("  AUTO "))
        assertEquals(InferenceEp.NNAPI, InferenceEp.fromWire("nnapi"))
        assertEquals(InferenceEp.NNAPI, InferenceEp.fromWire(" NNAPI "))
        assertEquals(InferenceEp.AUTO, InferenceEp.fromWire("xnnpack"))
        assertEquals(InferenceEp.CPU, InferenceEp.fromWire("CPU"))
        assertEquals(InferenceEp.AUTO, InferenceEp.fromWire(" ncnn "))
        assertEquals(InferenceEp.AUTO, InferenceEp.fromWire("cuda"))
        assertEquals(
            listOf(InferenceEp.AUTO, InferenceEp.CPU, InferenceEp.NNAPI),
            InferenceEp.SELECTABLE_OPTIONS,
        )
        assertFalse(
            "aiInferenceEp is hardware-bound and must never be exported in PORTABLE_SETTINGS",
            "aiInferenceEp" in AppSettingsManager.portableSettingKeyNames(),
        )
        assertFalse(
            "aiInferenceEpAutoRestoredV043 is local migration state and must never be exported in PORTABLE_SETTINGS",
            "aiInferenceEpAutoRestoredV043" in AppSettingsManager.portableSettingKeyNames(),
        )
        assertTrue(
            "inferenceEp must be allowed in config.redacted.json whitelist",
            "inferenceEp" in ObservabilityRedactor.ALLOWED_CONFIG_KEYS,
        )
    }

    @Test
    fun `PETIT_INFERENCE_EP normalizes retired EPs to auto, propagates through PetitAgentEnv and resolveEffectivePiEnv, and invalidates agent reuse on change`() {
        val piRoot = temp.newFolder("pi_m2_ep")
        val cpuEnv = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
            inferenceEp = InferenceEp.CPU,
        )
        val autoEnv = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
            inferenceEp = InferenceEp.AUTO,
        )
        val nnapiEnv = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
            inferenceEp = InferenceEp.NNAPI,
        )
        assertEquals("cpu", cpuEnv[PetitAgentEnv.KEY_INFERENCE_EP])
        assertEquals("auto", autoEnv[PetitAgentEnv.KEY_INFERENCE_EP])
        assertEquals("nnapi", nnapiEnv[PetitAgentEnv.KEY_INFERENCE_EP])

        val plan = RunPlan(
            projectName = "PetitMeow",
            projectVersion = "0.4.0",
            controller = ControllerDefinition(),
            resource = ResourceDefinition("default", listOf("./resource")),
            runConfigurationId = RunConfigurationId("cfg-ep"),
            tasks = emptyList(),
            agents = listOf(AgentDefinition("libpetit_agent.so", listOf("--mode", "default"))),
        )
        val effectiveEnvFromLegacy = resolveEffectivePiEnv(
            plan = plan,
            backend = RemoteBackend.ACCESSIBILITY,
            runMode = RunMode.FOREGROUND,
            localPiRoot = piRoot,
            effectivePiRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
            inferenceEp = InferenceEp.XNNPACK,
        )
        assertEquals("auto", effectiveEnvFromLegacy[PetitAgentEnv.KEY_INFERENCE_EP])

        val effectiveEnvNnapi = resolveEffectivePiEnv(
            plan = plan,
            backend = RemoteBackend.ACCESSIBILITY,
            runMode = RunMode.FOREGROUND,
            localPiRoot = piRoot,
            effectivePiRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
            inferenceEp = InferenceEp.NNAPI,
        )
        assertEquals("nnapi", effectiveEnvNnapi[PetitAgentEnv.KEY_INFERENCE_EP])

        val agents = listOf(AgentPayload(childExec = "libpetit_agent.so", childArgs = listOf("--mode", "default")))
        val resultDir = File("/data/local/tmp/petit-run-results")
        assertFalse(
            "Changing PETIT_INFERENCE_EP must invalidate MaaRunner agent reuse",
            canReuseLoadedAgents(
                loadedAgents = agents,
                requestedAgents = agents,
                loadedResultDir = resultDir,
                requestedResultDir = resultDir,
                loadedPiEnv = cpuEnv,
                requestedPiEnv = nnapiEnv,
                activeCount = agents.size,
                allAlive = { true },
            ),
        )
    }

    @Test
    fun `metric EP fallback and circuit open events surface in LiveRunMetrics without polluting task errorCode`() {
        val acc = LiveRunMetricsAccumulator(clock = { 100_000L })
        acc.beginRun("exec-ep-metric", startedAtMs = 100_000L)
        acc.onTaskStarted("PetitCoastalFishing", "Fishing")

        assertTrue(
            acc.onAgentStdoutLine(
                """@@PETIT:METRIC@@ {"event":"model_ep_fallback","error_code":"MODEL_EP_FALLBACK","model":"coastal_seg","requested_ep":"nnapi","actual_ep":"xnnpack","fallback_reason":"max_abs_diff=0.14"}""",
            ),
        )
        assertTrue(
            acc.onAgentStdoutLine(
                """@@PETIT:METRIC@@ {"event":"model_ep_circuit_open","error_code":"MODEL_EP_CIRCUIT_OPEN","model":"fish_det","requested_ep":"nnapi","actual_ep":"xnnpack","reason":"3 consecutive failures"}""",
            ),
        )
        assertTrue(
            acc.onAgentStdoutLine(
                """@@PETIT:METRIC@@ {"event":"model_inference_summary","task":"PetitCoastalFishing","action":"PetitCoastalFishing","model":"chop_tile_seg","calls":10,"errors":0,"cold_calls":1,"total_ms":42.0,"avg_ms":4.2,"p50_ms":4.0,"p95_ms":6.1,"min_ms":3.5,"max_ms":6.5,"actual_ep":"nnapi"}""",
            ),
        )

        val snap = acc.snapshot()
        assertNull("Degradable EP fallback metric must not pollute task errorCode", snap.errorCode)
        assertEquals(3, snap.modelEpNotes.size)
        assertTrue(snap.modelEpNotes[0].contains("MODEL_EP_FALLBACK"))
        assertTrue(snap.modelEpNotes[0].contains("requested_ep=nnapi"))
        assertTrue(snap.modelEpNotes[0].contains("actual_ep=xnnpack"))
        assertTrue(snap.modelEpNotes[1].contains("MODEL_EP_CIRCUIT_OPEN"))
        assertTrue(snap.modelEpNotes[2].contains("model=chop_tile_seg"))
        assertTrue(snap.modelEpNotes[2].contains("actual_ep=nnapi"))

        val entry = snap.modelTimings.single()
        assertEquals("nnapi", entry.ep)
        assertTrue(entry.formatCompactLine().endsWith(" ep=nnapi"))
        // 无 ep 字段的旧 summary 格式保持 100% 不变
        assertFalse(entry.copy(ep = null).formatCompactLine().contains(" ep="))
    }

    @Test
    fun `EP fallback and circuit open from TASK_RESULT render redacted summaries in RunDiagnosticsStore and DiagnosticExportFormatter`() {
        val resultDir = temp.newFolder("res_ep_diag")
        val channel = AgentResultChannel(resultDir)
        val coordinator = RunDispatchCoordinator(executionId = "exec-ep-diag", frozenDisplayGeneration = 2L)
        val spec = DispatchTaskSpec(
            index = 0,
            taskName = "PetitAutoWoodcutting",
            entry = "PetitAutoWoodcutting",
            taskInstanceId = "wood-ep-1",
            taskAttempt = 1,
            providesWorldReady = false,
            requiresWorldReady = true,
        )
        val file = channel.prepareForTask("exec-ep-diag", "wood-ep-1", 1, 2L, "PetitAutoWoodcutting", "PetitAutoWoodcutting")
        channel.onDirectAgentOutput(
            """@@PETIT:TASK_RESULT@@ {"action":"PetitAutoWoodcutting","ok":true,"error_code":"MODEL_EP_FALLBACK","requested_ep":"nnapi","actual_ep":"xnnpack","stage":"model_probe","detail":"nnapi diff exceeded uid=12345678"}""",
        )
        val receipt = channel.readReceipt("exec-ep-diag", "wood-ep-1", 1, file, awaitIfMissing = false)
        assertNotNull(receipt)
        val settled = coordinator.settleExecutedTask(spec, MaaStatus.SUCCEEDED, receipt, 2L)
        assertEquals(TaskOutcome.SUCCEEDED.name, settled.outcome.outcome)
        assertEquals(ObservabilityErrorCode.MODEL_EP_FALLBACK, settled.outcome.evidence["degradedErrorCode"])
        assertEquals("nnapi", settled.outcome.evidence["requested_ep"])
        assertEquals("xnnpack", settled.outcome.evidence["actual_ep"])

        val aggregator = RunProgressAggregator(appSessionId = "app-ep-diag", clock = { 50_000L })
        aggregator.beginRun(
            executionId = "exec-ep-diag",
            attemptId = "att-ep-diag",
            plannedTasks = listOf(PlannedTaskSpec("wood-ep-1", "PetitAutoWoodcutting", "Woodcutting")),
        )
        aggregator.onTaskStarted("exec-ep-diag", "wood-ep-1", taskAttempt = 1)
        aggregator.onTaskSettled(
            executionId = "exec-ep-diag",
            taskInstanceId = "wood-ep-1",
            taskAttempt = 1,
            status = TaskLifecycleStatus.SUCCEEDED,
            eventId = "ev-wood-ep-1",
            stage = "model_probe",
            evidence = settled.outcome.evidence,
        )
        val snapshot = aggregator.endRun("exec-ep-diag", SessionOutcome.COMPLETED)

        // 1. RunDiagnosticsStore 脱敏摘要验证（含 inference_ep + [Model Execution Provider] + UID 脱敏）
        val localReport = RunDiagnosticReport(
            runId = "exec-ep-diag",
            startedAtMs = 50_000L,
            backend = "SHIZUKU",
            inferenceEp = InferenceEp.AUTO.wire,
            modelEpNotes = listOf("MODEL_EP_CIRCUIT_OPEN model=fish_det requested_ep=nnapi actual_ep=xnnpack detail=3 timeouts"),
        ).reconciledWithAuthoritativeSnapshot(snapshot)
        val redactedSummary = RunDiagnosticsStore.formatRedactedTextSummary(localReport)
        assertTrue("Summary must show inference_ep: $redactedSummary", redactedSummary.contains("inference_ep: auto"))
        assertTrue("Summary must show [Model Execution Provider]: $redactedSummary", redactedSummary.contains("[Model Execution Provider]"))
        assertTrue(redactedSummary.contains("MODEL_EP_CIRCUIT_OPEN"))
        assertTrue(redactedSummary.contains("MODEL_EP_FALLBACK"))
        assertTrue(redactedSummary.contains("actual_ep=xnnpack"))
        assertFalse("Summary must redact UID: $redactedSummary", redactedSummary.contains("12345678"))

        // 2. core DiagnosticExportFormatter summary.txt 验证（含事件级 MODEL_EP_CIRCUIT_OPEN (x3) 与任务级回退）
        val epEvent = StructuredLogEvent(
            appSessionId = "app-ep-diag",
            executionId = "exec-ep-diag",
            eventId = "ev-ep-circuit",
            source = "agent",
            wallTime = "2026-12-19T12:00:00Z",
            stage = "model",
            event = "ep_circuit_open",
            outcome = EventOutcome.DEGRADED,
            errorCode = ObservabilityErrorCode.MODEL_EP_CIRCUIT_OPEN,
            evidence = mapOf(
                "model" to "fish_det",
                "requested_ep" to "nnapi",
                "actual_ep" to "xnnpack",
                "detail" to "slow frames\nuid=87654321",
            ),
            repeatCount = 3,
        )
        val exportSummary = DiagnosticExportFormatter.renderSummaryText(
            scope = DiagnosticExportScope.CurrentRun,
            snapshot = snapshot,
            events = listOf(epEvent),
            health = DiagnosticsHealth(),
        )
        assertTrue("Export summary must contain [Model Execution Provider]: $exportSummary", exportSummary.contains("[Model Execution Provider]"))
        assertTrue(exportSummary.contains("MODEL_EP_CIRCUIT_OPEN (x3)"))
        assertTrue(exportSummary.contains("model=fish_det requested_ep=nnapi actual_ep=xnnpack"))
        assertTrue(exportSummary.contains("MODEL_EP_FALLBACK"))
        assertFalse("Export summary must redact UID: $exportSummary", exportSummary.contains("87654321"))

        // 3. 无 EP 事件时不渲染空节，保持旧导出格式完全不变
        val plainExport = DiagnosticExportFormatter.renderSummaryText(
            scope = DiagnosticExportScope.CurrentRun,
            snapshot = snapshot.copy(tasks = emptyList()),
            events = emptyList(),
            health = DiagnosticsHealth(),
        )
        assertFalse(plainExport.contains("[Model Execution Provider]"))
    }

    @OptIn(ExperimentalCoroutinesApi::class)
    @Test
    fun `C++ active_ep and model_ep_summary payloads parse cleanly, multiline fields sanitize, and TelemetryController freezes EP and drops stale executionId`() =
        runTest(UnconfinedTestDispatcher()) {
            // 1. 对齐 C++ ep_policy.cpp 真实 JSON（model_ep_summary + active_ep、model_ep_status + actual_ep、
            //    model_inference_summary 兼带 MODEL_EP_FALLBACK + requested_ep、字段内换行单行净化、缺 EP 空事件不推送）
            val acc = LiveRunMetricsAccumulator(clock = { 200_000L })
            acc.beginRun("exec-ep-cpp", startedAtMs = 200_000L)

            assertTrue(
                acc.onAgentStdoutLine(
                    """@@PETIT:METRIC@@ {"event":"model_ep_summary","model":"inland_seg_v7","requested_ep":"auto","active_ep":"xnnpack","intra_threads":4}""",
                ),
            )
            assertTrue(
                acc.onAgentStdoutLine(
                    """@@PETIT:METRIC@@ {"event":"model_ep_status","model":"beach_seg\nline2","requested_ep":"nnapi\r\n","actual_ep":"nnapi"}""",
                ),
            )
            assertTrue(
                acc.onAgentStdoutLine(
                    """@@PETIT:METRIC@@ {"event":"model_inference_summary","task":"PetitCoastalFishing","action":"PetitCoastalFishing","model":"fish_det","calls":8,"errors":0,"cold_calls":1,"total_ms":30.0,"avg_ms":3.75,"p50_ms":3.5,"p95_ms":5.0,"min_ms":2.9,"max_ms":5.2,"error_code":"MODEL_EP_FALLBACK","requested_ep":"nnapi","active_ep":"xnnpack","fallback_reason":"nnapi slower"}""",
                ),
            )
            val beforeEmptyEvent = acc.snapshot()
            // 无有效 EP 信息的空 model_ep_summary 不产生空 note 或冗余状态复制
            assertTrue(acc.onAgentStdoutLine("""@@PETIT:METRIC@@ {"event":"model_ep_summary","model":"noop"}"""))
            assertEquals(beforeEmptyEvent, acc.snapshot())

            val notes = acc.snapshot().modelEpNotes
            assertEquals(3, notes.size)
            assertEquals("MODEL_EP model=inland_seg_v7 requested_ep=auto actual_ep=xnnpack", notes[0])
            assertFalse("Sanitized note must remain single line: ${notes[1]}", '\n' in notes[1] || '\r' in notes[1])
            assertTrue(notes[1].contains("model=beach_seg line2 requested_ep=nnapi actual_ep=nnapi"))
            assertTrue(
                "model_inference_summary carrying MODEL_EP_FALLBACK must preserve error code and requested_ep: ${notes[2]}",
                notes[2].contains("MODEL_EP_FALLBACK model=fish_det requested_ep=nnapi actual_ep=xnnpack detail=nnapi slower"),
            )

            // 2. AgentTaskResultParser 兼容 active_ep / activeEp
            val parsedResult = AgentTaskResultParser.parseJson(
                """{"action":"PetitCoastalFishing","ok":true,"error_code":"MODEL_EP_FALLBACK","requested_ep":"nnapi","active_ep":"xnnpack","detail":"probe failed"}""",
            )
            assertNotNull(parsedResult)
            assertEquals("nnapi", parsedResult!!.requestedEp)
            assertEquals("xnnpack", parsedResult.actualEp)

            // 3. TelemetryController：启动时冻结 inferenceEp，且跨 execution_id 迟到 EP 事件严格丢弃
            val epFlow = MutableStateFlow(InferenceEp.NNAPI)
            val settings = mockk<AppSettingsGateway>(relaxed = true) {
                every { loaded } returns MutableStateFlow(true)
                every { telemetryEnabled } returns MutableStateFlow(false)
                every { telemetryAttachScreenshots } returns MutableStateFlow(false)
                every { runMode } returns MutableStateFlow(RunMode.BACKGROUND)
                every { resolutionPreset } returns MutableStateFlow(ResolutionPresets.builtIn.first())
                every { aiInferenceEp } returns epFlow
            }
            val eventsFlow = MutableSharedFlow<RunnerEventEnvelope>()
            val projectState = MutableStateFlow<ProjectState>(
                ProjectState.Ready(
                    ProjectDefinition(
                        name = "PetitMeow",
                        version = "0.4.0",
                        controllers = listOf(ControllerDefinition()),
                        resources = emptyList(),
                        tasks = emptyList(),
                        groups = emptyList(),
                        options = emptyMap(),
                        templates = emptyList(),
                    ),
                    emptyList(),
                ),
            )
            val store = RunDiagnosticsStore(temp.newFolder("runs_ep_freeze"))
            val controller = TelemetryController(
                projectState = projectState,
                settings = settings,
                runnerEvents = eventsFlow,
                scope = backgroundScope,
                secrets = { emptyList() },
                runtime = mockk<TelemetryRuntime>(relaxed = true),
                logSources = { emptyList() },
                crashDir = { temp.newFolder("crash_ep_freeze") },
                collectRunTags = { emptyMap() },
                metricsAccumulator = LiveRunMetricsAccumulator(clock = { 210_000L }),
                diagnosticsStoreProvider = { store },
                clock = { 210_000L },
                ioDispatcher = UnconfinedTestDispatcher(testScheduler),
            )
            controller.setup()
            advanceUntilIdle()

            eventsFlow.emit(RunnerEventEnvelope("run-curr", "Fishing", RunnerEvent.Progress("PetitCoastalFishing", 0, 1)))
            // 运行中切换设置为 CPU：当前轮诊断报告必须保留启动时冻结的 nnapi
            epFlow.value = InferenceEp.CPU
            // 跨 execution_id 迟到 EP 事件必须丢弃，不得污染 run-curr
            eventsFlow.emit(
                RunnerEventEnvelope(
                    "run-curr",
                    "Fishing",
                    RunnerEvent.AgentOutput(
                        """@@PETIT:METRIC@@ {"event":"model_ep_fallback","execution_id":"run-old","error_code":"MODEL_EP_FALLBACK","model":"stale_model","active_ep":"cpu"}""",
                        false,
                    ),
                ),
            )
            // 本轮有效 EP 事件（含 active_ep）必须写入报告
            eventsFlow.emit(
                RunnerEventEnvelope(
                    "run-curr",
                    "Fishing",
                    RunnerEvent.AgentOutput(
                        """@@PETIT:METRIC@@ {"event":"model_ep_summary","execution_id":"run-curr","model":"coastal_seg","requested_ep":"nnapi","active_ep":"xnnpack"}""",
                        false,
                    ),
                ),
            )
            eventsFlow.emit(RunnerEventEnvelope("run-curr", "Fishing", RunnerEvent.TaskFinished(0, success = true)))
            eventsFlow.emit(
                RunnerEventEnvelope(
                    "run-curr",
                    "Fishing",
                    RunnerEvent.ExecutionFinished(ExecutionResult.Completed(emptyList())),
                ),
            )
            advanceUntilIdle()

            val report = store.loadReport("run-curr")
            assertNotNull(report)
            assertEquals("Frozen startup inferenceEp must survive mid-run setting change", "nnapi", report!!.inferenceEp)
            assertEquals(1, report.modelEpNotes.size)
            assertTrue(report.modelEpNotes.single().contains("model=coastal_seg"))
            assertTrue(report.modelEpNotes.single().contains("actual_ep=xnnpack"))
            assertTrue("Stale execution_id EP event must be dropped", report.modelEpNotes.none { "stale_model" in it })
        }
}
