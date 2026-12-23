package com.aliothmoon.maafw.runner

import android.content.Context
import android.content.pm.ApplicationInfo
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.maa.MaaStatus
import com.aliothmoon.maafw.project.PiInstaller
import io.github.huanxin886.petitmeow.core.pi.PiConfigAck
import io.github.huanxin886.petitmeow.core.pi.PiConfigErrorCode
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import io.github.huanxin886.petitmeow.core.pi.PiRunConfigStamp
import io.mockk.every
import io.mockk.mockk
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.TestScope
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.util.concurrent.atomic.AtomicInteger

/**
 * Regression tests for 03-09:
 * - PiConfigAckBus routes ACK / malformed lines by trusted outer sourceExecutionId so late output from
 *   unregistered run A never triggers WrongInstance or Malformed hard-reject on active run B.
 * - Active run B emitting a foreign sessionId or malformed line still hard-rejects run B only.
 * - Execution-scoped stopForFailure(expectedExecutionId, ...) ignores stale runs across RunnerPort implementations.
 */
@OptIn(ExperimentalCoroutinesApi::class)
class ExecutionScopedFailureStopAndAckTest {

    @get:Rule
    val temp = TemporaryFolder()

    private val registeredSessions = mutableListOf<String>()

    @After
    fun tearDown() {
        registeredSessions.forEach { PiConfigAckBus.unregisterSession(it) }
        registeredSessions.clear()
    }

    private fun stampFor(sessionId: String, instanceId: String = "inst-shared"): PiRunConfigStamp {
        val expected = """{"patrol_only":true}"""
        val expectedObj = Json.parseToJsonElement(expected) as JsonObject
        val semanticHash = PiPipelineDeepMerger.computeSemanticHash(expectedObj)
        return PiRunConfigStamp(
            sessionId = sessionId,
            taskName = "PetitCoastalFishing",
            entryNode = "PetitCoastalFishing",
            taskInstanceId = instanceId,
            action = "PetitCoastalFishing",
            sequence = 1,
            configHash = "cfg-hash-1",
            canonicalOverrideJson = expected,
            semanticHash = semanticHash,
            expectedSemanticJson = expected,
            expectsAck = true,
        )
    }

    private fun ackLine(ack: PiConfigAck): String =
        "${PiPipelineDeepMerger.PETIT_CONFIG_ACK_PREFIX} ${Json.encodeToString(ack)}"

    private fun samplePlan(): RunPlan = RunPlan(
        projectName = "PetitMeow",
        projectVersion = "0.3.5",
        controller = ControllerDefinition(),
        resource = ResourceDefinition("default", listOf("./resource")),
        runConfigurationId = RunConfigurationId("cfg-1"),
        tasks = listOf(
            RuntimeTask(
                taskName = "PetitCoastalFishing",
                entry = "PetitCoastalFishing",
                pipelineOverrides = emptyList(),
                label = "Coastal",
                taskInstanceId = "inst-shared",
                taskAttempt = 1,
            ),
        ),
        agents = emptyList(),
    )

    @Test
    fun `late ACK and malformed line from unregistered run A never kill active run B with same taskInstanceId`() {
        val sessionB = "exec-B-0309"
        registeredSessions += sessionB
        val stampB = stampFor(sessionB, "inst-shared")
        val eventsB = mutableListOf<PiConfigAckEvent>()
        val rejectsB = mutableListOf<PiConfigAckEvent>()

        PiConfigAckBus.registerSessionV2(
            sessionId = sessionB,
            stamps = listOf(stampB),
            onEvent = { eventsB += it },
            onHardReject = { rejectsB += it },
        )

        val lateAckFromA = PiConfigAck(
            schemaVersion = 2,
            sessionId = "exec-A-unregistered",
            taskInstanceId = "inst-shared",
            taskName = "PetitCoastalFishing",
            action = "PetitCoastalFishing",
            sequence = 1,
            appliedConfigHash = stampB.configHash,
            semanticHash = stampB.semanticHash,
            accepted = true,
            actualValues = Json.parseToJsonElement(stampB.expectedSemanticJson) as JsonObject,
        )

        // Via RunLogComposer with outer envelope executionId of old run A:
        val composer = RunLogComposer(onMetric = null)
        assertNull(
            composer.compose(
                event = RunnerEvent.AgentOutput(ackLine(lateAckFromA), fromStderr = false),
                id = 1L,
                atMillis = 100L,
                context = RunLogContext(executionId = "exec-A-unregistered"),
            ),
        )
        // Also via direct malformed line attributed to old run A:
        assertTrue(
            PiConfigAckBus.onAckLine(
                line = "${PiPipelineDeepMerger.PETIT_CONFIG_ACK_PREFIX} {not-valid-json",
                sourceExecutionId = "exec-A-unregistered",
            ),
        )
        // Also via legacy 1-arg onAckLine without sourceExecutionId:
        assertTrue(PiConfigAckBus.onAckLine(ackLine(lateAckFromA)))

        assertTrue("Active run B must receive zero events from late run A, got $eventsB", eventsB.isEmpty())
        assertTrue("Active run B must receive zero hard rejects from late run A, got $rejectsB", rejectsB.isEmpty())
    }

    @Test
    fun `in-run session mismatch and malformed ACK reject only the emitting active session`() {
        val sessionB = "exec-B-emitting"
        val sessionC = "exec-C-unrelated"
        registeredSessions += listOf(sessionB, sessionC)
        val stampB = stampFor(sessionB, "inst-b")
        val stampC = stampFor(sessionC, "inst-c")
        val rejectsB = mutableListOf<PiConfigAckEvent>()
        val rejectsC = mutableListOf<PiConfigAckEvent>()

        PiConfigAckBus.registerSessionV2(sessionB, listOf(stampB), onEvent = {}, onHardReject = { rejectsB += it })
        PiConfigAckBus.registerSessionV2(sessionC, listOf(stampC), onEvent = {}, onHardReject = { rejectsC += it })

        // Active run B emits an ACK claiming a foreign sessionId -> hard-reject B only.
        val foreignSessionAck = PiConfigAck(
            schemaVersion = 2,
            sessionId = "exec-A-foreign",
            taskInstanceId = "inst-b",
            taskName = "PetitCoastalFishing",
            action = "PetitCoastalFishing",
            sequence = 1,
            appliedConfigHash = stampB.configHash,
            semanticHash = stampB.semanticHash,
            accepted = true,
            actualValues = Json.parseToJsonElement(stampB.expectedSemanticJson) as JsonObject,
        )
        assertTrue(PiConfigAckBus.onAckLine(ackLine(foreignSessionAck), sourceExecutionId = sessionB))
        assertEquals(1, rejectsB.size)
        assertTrue(rejectsB.last() is PiConfigAckEvent.WrongInstance)
        assertTrue(rejectsC.isEmpty())

        // Active run B emits malformed ACK -> Malformed hard-reject B only.
        assertTrue(
            PiConfigAckBus.onAckLine(
                "${PiPipelineDeepMerger.PETIT_CONFIG_ACK_PREFIX} {broken",
                sourceExecutionId = sessionB,
            ),
        )
        assertEquals(2, rejectsB.size)
        assertTrue(rejectsB.last() is PiConfigAckEvent.Malformed)
        assertTrue(rejectsC.isEmpty())
    }

    @Test
    fun `execution-scoped stopForFailure ignores stale run A while run B is active across Stub, Accessibility, and Routing ports`() =
        runTest {
            val dispatcher = StandardTestDispatcher(testScheduler)
            val portScope = TestScope(dispatcher)
            val stubA = StubRunnerPort(portScope, StubRunnerScenario(prepareDelayMillis = 10_000, taskDelayMillis = 10_000))
            val stubB = StubRunnerPort(portScope, StubRunnerScenario(prepareDelayMillis = 10_000, taskDelayMillis = 10_000))
            val routing = RoutingRunnerPort(
                privileged = stubA,
                accessibility = stubB,
                backendProvider = { RemoteBackend.SHIZUKU },
                scope = portScope,
            )

            assertEquals(RunnerCommandResult.Accepted, routing.start(samplePlan(), "exec-B"))
            assertEquals(RunnerPhase.Preparing, stubA.state.value.phase)

            // Stale failure stop for exec-A must be ignored and leave exec-B untouched.
            assertEquals(
                RunnerCommandResult.Accepted,
                routing.stopForFailure(
                    expectedExecutionId = "exec-A",
                    errorCode = "CONFIG_ACK_REJECTED",
                    reason = "late callback from run A",
                ),
            )
            assertEquals(RunnerPhase.Preparing, stubA.state.value.phase)

            // Matching failure stop for exec-B transitions exec-B to Stopping.
            assertEquals(
                RunnerCommandResult.Accepted,
                routing.stopForFailure(
                    expectedExecutionId = "exec-B",
                    errorCode = "CONFIG_ACK_REJECTED",
                    reason = "real failure on run B",
                ),
            )
            assertEquals(RunnerPhase.Stopping, stubA.state.value.phase)

            // LocalAccessibilityRunnerPort enforces the same expectedExecutionId boundary.
            val cancelCount = AtomicInteger(0)
            val appInfo = ApplicationInfo().apply {
                sourceDir = "/apk"
                nativeLibraryDir = "/lib"
            }
            val context = mockk<Context>(relaxed = true) {
                every { applicationContext } returns this
                every { applicationInfo } returns appInfo
                every { cacheDir } returns temp.newFolder("cache-0309")
            }
            val installer = mockk<PiInstaller>()
            every { installer.installedDir() } returns temp.newFolder("pi-0309")
            val accPort = LocalAccessibilityRunnerPort(
                context = context,
                installer = installer,
                runMode = { RunMode.FOREGROUND },
                debugMode = { false },
                saveOnError = { true },
            ).apply {
                onCancelGestures = { cancelCount.incrementAndGet() }
                onStopCapture = {}
            }

            val runB = accPort.tryAcquireRun(samplePlan(), "exec-acc-B")!!
            accPort.stopForFailure(
                expectedExecutionId = "exec-acc-A",
                errorCode = "CONFIG_ACK_REJECTED",
                reason = "stale",
            )
            assertEquals(RunnerPhase.Preparing, accPort.state.value.phase)
            assertFalse(runB.failureStopRequested.get())
            assertEquals(0, cancelCount.get())

            accPort.stopForFailure(
                expectedExecutionId = "exec-acc-B",
                errorCode = "CONFIG_ACK_REJECTED",
                reason = "real",
            )
            assertEquals(RunnerPhase.Stopping, accPort.state.value.phase)
            assertTrue(runB.failureStopRequested.get())
            assertEquals(1, cancelCount.get())
        }

    @Test
    fun `CONFIG_ORT_SPINNING_VIOLATION business failure stop preserves primary errorCode over agent TASK_CANCELLED receipt and formats explicit user hint`() {
        val coordinator = RunDispatchCoordinator(executionId = "exec-ort-stop", frozenDisplayGeneration = 2L)
        coordinator.markBusinessFailureStopRequested(
            errorCode = PiConfigErrorCode.CONFIG_ORT_SPINNING_VIOLATION,
            reason = "Agent violated ORT no-double-spin invariant",
            origin = StopOrigin.BUSINESS_FAILURE,
        )
        val spec = DispatchTaskSpec(
            index = 0,
            taskName = "PetitCoastalFishing",
            entry = "PetitCoastalFishing",
            taskInstanceId = "inst-ort-1",
            taskAttempt = 1,
        )
        // Agent 响应 requestStop() 发出 TASK_CANCELLED 回执时，绝不能覆盖已锁定的 CONFIG_ORT_SPINNING_VIOLATION 或改记为 USER_CANCEL
        val agentStopReceipt = AgentTaskResultWire(
            executionId = "exec-ort-stop",
            taskInstanceId = "inst-ort-1",
            taskAttempt = 1,
            displayGeneration = 2L,
            action = "PetitCoastalFishing",
            outcome = TaskOutcome.CANCELLED.name,
            success = false,
            errorCode = RunErrorCode.TASK_CANCELLED,
        )
        val settled = coordinator.settleExecutedTask(spec, MaaStatus.CANCELLED, agentStopReceipt, 2L)
        assertEquals(TaskOutcome.FAILED.name, settled.outcome.outcome)
        assertFalse("Config hard-reject stop must never settle task as cancelled", settled.outcome.cancelled)
        assertEquals(PiConfigErrorCode.CONFIG_ORT_SPINNING_VIOLATION, settled.outcome.errorCode)
        assertEquals(StopOrigin.BUSINESS_FAILURE.name, settled.outcome.stopOrigin)

        val summary = coordinator.buildRunSummary(currentDisplayGeneration = 2L)
        assertEquals(RunOutcome.COMPLETED_WITH_FAILURES, summary.runOutcome)
        assertEquals(PiConfigErrorCode.CONFIG_ORT_SPINNING_VIOLATION, summary.primaryErrorCode)
        assertEquals(StopOrigin.BUSINESS_FAILURE.name, summary.stopOrigin)

        val ortMsg = RunLauncher.formatConfigHardRejectMessage(PiConfigErrorCode.CONFIG_ORT_SPINNING_VIOLATION, "ort spin")
        assertTrue(ortMsg is UiText.Resource && ortMsg.resId == R.string.run_log_config_hard_reject_ort)
        val timeoutMsg = RunLauncher.formatConfigHardRejectMessage(PiConfigErrorCode.CONFIG_ACK_TIMEOUT, "timeout")
        assertTrue(timeoutMsg is UiText.Resource && timeoutMsg.resId == R.string.run_log_config_hard_reject_timeout)
        val hashMsg = RunLauncher.formatConfigHardRejectMessage(PiConfigErrorCode.CONFIG_ACK_HASH_MISMATCH, "hash")
        assertTrue(hashMsg is UiText.Resource && hashMsg.resId == R.string.run_log_config_hard_reject_hash)
    }
}
