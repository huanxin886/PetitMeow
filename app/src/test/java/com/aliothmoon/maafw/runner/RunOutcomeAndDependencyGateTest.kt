package com.aliothmoon.maafw.runner

import android.content.Context
import android.content.pm.ApplicationInfo
import com.aliothmoon.maafw.IMaaRunnerCallback
import com.aliothmoon.maafw.ITextInputSink
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.TaskDefinition
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.maa.MaaFrameworkLibrary
import com.aliothmoon.maafw.maa.MaaStatus
import com.aliothmoon.maafw.privileged.FakePrivilegedService
import com.aliothmoon.maafw.privileged.FakePrivilegedServicePort
import com.aliothmoon.maafw.project.PiInstaller
import com.aliothmoon.maafw.remote.AgentHost
import com.aliothmoon.maafw.remote.MaaRunner
import com.sun.jna.Pointer
import io.mockk.every
import io.mockk.mockk
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.launch
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.TestScope
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.JsonObject
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong

@OptIn(ExperimentalCoroutinesApi::class)
class RunOutcomeAndDependencyGateTest {

    @get:Rule
    val temp = TemporaryFolder()

    private val dispatcher = StandardTestDispatcher()
    private val textInputSink = mockk<ITextInputSink>()
    private val dummyTasker = Pointer.createConstant(0x1234L)

    @Before
    fun setUp() {
        MaaDispatchers.setForTest(io = dispatcher, default = dispatcher)
        val root = temp.newFolder("external")
        AppPaths.setForTest(root = root, logDir = File(root, "log").apply { mkdirs() })
    }

    @After
    fun tearDown() {
        MaaDispatchers.resetForTest()
        AppPaths.resetForTest()
    }

    private fun port(
        scope: TestScope,
        service: FakePrivilegedService = FakePrivilegedService(),
    ): Pair<MaaFrameworkRunnerPort, MutableList<MaaFrameworkRunnerPort.ExecutionCallback>> {
        val installer = mockk<PiInstaller>()
        every { installer.installedDir() } returns temp.newFolder("pi")
        val runner = MaaFrameworkRunnerPort(
            installer = installer,
            apkPath = "/apk",
            nativeLibraryDir = "/lib",
            runMode = { RunMode.BACKGROUND },
            resolutionPreset = { ResolutionPresets.builtIn.first() },
            debugMode = { false },
            saveOnError = { true },
            scope = scope.backgroundScope,
            servicePort = FakePrivilegedServicePort(service),
            textInputSink = { textInputSink },
        )
        val callbacks = mutableListOf<MaaFrameworkRunnerPort.ExecutionCallback>()
        runner.bindRunnerCallback = { _, cb -> callbacks += cb }
        return runner to callbacks
    }

    private fun localAccessibilityPort(): LocalAccessibilityRunnerPort {
        val appInfo = ApplicationInfo().apply {
            sourceDir = "/apk"
            nativeLibraryDir = "/lib"
        }
        val context = mockk<Context>(relaxed = true) {
            every { applicationContext } returns this
            every { applicationInfo } returns appInfo
            every { cacheDir } returns temp.newFolder("cache")
        }
        val installer = mockk<PiInstaller>()
        every { installer.installedDir() } returns temp.newFolder("pi-acc")
        return LocalAccessibilityRunnerPort(
            context = context,
            installer = installer,
            runMode = { RunMode.FOREGROUND },
            debugMode = { false },
            saveOnError = { true },
        )
    }

    private fun petitStartAndPatrolPlan() = RunPlan(
        projectName = "PetitMeow",
        projectVersion = "0.3.5",
        controller = ControllerDefinition(),
        resource = ResourceDefinition("default", listOf("./resource")),
        runConfigurationId = RunConfigurationId("cfg-1"),
        tasks = listOf(
            RuntimeTask(
                taskName = "PetitStartApp",
                entry = "PetitStartApp",
                pipelineOverrides = emptyList(),
                label = "启动并进入星布谷地",
                taskInstanceId = "start-inst-1",
                taskAttempt = 1,
                providesWorldReady = true,
                requiresWorldReady = false,
                taskCategory = TaskCategory.WORLD_PROVIDER,
            ),
            RuntimeTask(
                taskName = "PetitCoastalFishing",
                entry = "PetitCoastalFishing",
                pipelineOverrides = emptyList(),
                label = "海岸巡海钓鱼",
                taskInstanceId = "patrol-inst-1",
                taskAttempt = 1,
                providesWorldReady = false,
                requiresWorldReady = true,
                taskCategory = TaskCategory.BUSINESS,
            ),
        ),
    )

    private fun writeAtomicReceipt(resultDir: File, receipt: AgentTaskResultWire) {
        val activeFile = File(resultDir, AgentResultChannel.ACTIVE_TASK_FILE)
        val desc = runPlanWireJson.decodeFromString<ActiveTaskDescriptorWire>(activeFile.readText(Charsets.UTF_8))
        val target = File(resultDir, desc.resultFile)
        val tmp = File(resultDir, "${desc.resultFile}.tmp")
        tmp.writeText(runPlanWireJson.encodeToString(receipt), Charsets.UTF_8)
        assertTrue(tmp.renameTo(target))
    }

    private class RecordingCallback : IMaaRunnerCallback {
        val taskOutcomes = mutableListOf<TaskOutcomeWire>()
        val taskFinishedLegacy = mutableListOf<Triple<String, Boolean, Boolean>>()
        val runSummaries = mutableListOf<RunSummaryWire>()
        override fun asBinder() = null
        override fun onEvent(message: String?, detailsJson: String?) = Unit
        override fun onTaskStarted(taskName: String?, index: Int, total: Int) = Unit
        override fun onTaskFinished(taskName: String?, success: Boolean, message: String?, cancelled: Boolean) {
            taskFinishedLegacy += Triple(taskName.orEmpty(), success, cancelled)
        }
        override fun onFinished(outcome: Int, reason: String?) = Unit
        override fun onAgentOutput(line: String?, fromStderr: Boolean) = Unit
        override fun onAgentConnected(index: Int, total: Int, exec: String?) = Unit
        override fun onAgentExited(index: Int, exec: String?, exitCode: Int, crashReport: String?) = Unit
        override fun onTaskOutcomeJson(executionId: String?, outcomeJson: String?) {
            if (!outcomeJson.isNullOrBlank()) {
                taskOutcomes += runPlanWireJson.decodeFromString<TaskOutcomeWire>(outcomeJson)
            }
        }
        override fun onRunSummaryJson(executionId: String?, summaryJson: String?) {
            if (!summaryJson.isNullOrBlank()) {
                runSummaries += runPlanWireJson.decodeFromString<RunSummaryWire>(summaryJson)
            }
        }
    }

    /**
     * RUN-01 特权路径真入口回归（HBN-AL00 复现）：
     * 外层 MaaTaskerWait 返回 SUCCEEDED，但 PetitStartGame 回报 WORLD_HUD_TIMEOUT + agent PostStop。
     * 必须：
     * 1. PetitStartApp 标 FAILED(WORLD_HUD_TIMEOUT)，绝不因 MaaTaskerStopping=1 改记 CANCELLED；
     * 2. 后继 PetitCoastalFishing & PetitClaimMail 零 PostTask、零业务触控，标 BLOCKED 引用首因 causeEventId；
     * 3. 纯系统清理 PetitStopApp 不受一刀切阻断；
     * 4. 触点清理回调必执行，且清理异常作为次要证据不覆盖首因。
     */
    @Test
    fun `privileged MaaRunner blocks dependent tasks with zero touches when outer wait succeeds but HUD times out`() {
        val resultDir = temp.newFolder("priv-res")
        val postedEntries = mutableListOf<String>()
        val touchCleanups = AtomicInteger(0)
        val stoppingPolls = AtomicInteger(0)

        val runner = MaaRunner(
            agentHost = mockk<AgentHost>(relaxed = true),
            onReleaseTouches = { _, _ ->
                touchCleanups.incrementAndGet()
                throw IllegalStateException("simulated cleanup failure")
            },
            currentDisplayGeneration = { 2L },
        )
        val callback = RecordingCallback()
        runner.setCallback(callback)

        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            var nextId = 1L
            every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                val entry = secondArg<String>()
                postedEntries += entry
                if (entry == "PetitStartApp") {
                    writeAtomicReceipt(
                        resultDir,
                        AgentTaskResultWire(
                            executionId = "exec-hbn-priv",
                            taskInstanceId = "start-1",
                            taskAttempt = 1,
                            displayGeneration = 2L,
                            action = "PetitStartGame",
                            success = false,
                            worldReady = false,
                            outcome = "FAILED",
                            errorCode = RunErrorCode.WORLD_HUD_TIMEOUT,
                            lastStage = "waiting_launch",
                            stopRequested = true,
                            elapsedMs = 300_000L,
                            hudConfirmed = false,
                            message = "等待进入主世界 HUD 超时",
                        ),
                    )
                }
                nextId++
            }
            every { MaaTaskerWait(dummyTasker, any()) } returns MaaStatus.SUCCEEDED
            // 模拟 agent 内部 ctx.post_stop() 引起的瞬时 Stopping=1（随后恢复为 0）
            every { MaaTaskerStopping(dummyTasker) } answers {
                if (stoppingPolls.incrementAndGet() == 1) 1.toByte() else 0.toByte()
            }
        }

        val payload = RunPlanPayload(
            resourcePaths = listOf("./resource"),
            screenWidth = 1280,
            screenHeight = 720,
            displayMode = DisplayMode.BACKGROUND,
            executionId = "exec-hbn-priv",
            displayGeneration = 2L,
            tasks = listOf(
                RuntimeTaskPayload("PetitStartApp", "PetitStartApp", emptyList(), "start-1", 1, providesWorldReady = true, requiresWorldReady = false, taskCategory = "world_provider"),
                RuntimeTaskPayload("PetitCoastalFishing", "PetitCoastalFishing", emptyList(), "patrol-1", 1, providesWorldReady = false, requiresWorldReady = true, taskCategory = "business"),
                RuntimeTaskPayload("PetitClaimMail", "PetitClaimMail", emptyList(), "mail-1", 1, providesWorldReady = false, requiresWorldReady = true, taskCategory = "business"),
                RuntimeTaskPayload("PetitStopApp", "PetitStopApp", emptyList(), "stop-1", 1, providesWorldReady = false, requiresWorldReady = false, taskCategory = "system_cleanup"),
            ),
        )
        val coordinator = RunDispatchCoordinator("exec-hbn-priv", frozenDisplayGeneration = 2L, strictDisplayGeneration = true)
        val channel = AgentResultChannel(resultDir)

        val summary = runner.executeTaskQueue(
            lib = lib,
            currentTasker = dummyTasker,
            payload = payload,
            coordinator = coordinator,
            resultChannel = channel,
            hasAgents = true,
            receiptWaitMs = 20L,
        )

        // 业务任务 PetitCoastalFishing / PetitClaimMail 严禁被 PostTask（零业务触控）
        assertEquals(listOf("PetitStartApp", "PetitStopApp"), postedEntries)
        assertTrue("Touch cleanup must run after start failure", touchCleanups.get() >= 1)
        assertEquals(RunOutcome.COMPLETED_WITH_FAILURES, summary.runOutcome)
        assertEquals(StopOrigin.BUSINESS_FAILURE.name, summary.stopOrigin)
        assertEquals(RunErrorCode.WORLD_HUD_TIMEOUT, summary.primaryErrorCode)
        assertEquals(4, summary.taskOutcomes.size)

        val startOut = summary.taskOutcomes[0]
        val patrolOut = summary.taskOutcomes[1]
        val mailOut = summary.taskOutcomes[2]
        val stopOut = summary.taskOutcomes[3]

        assertEquals(TaskOutcome.FAILED.name, startOut.outcome)
        assertEquals("SUCCEEDED", startOut.frameworkStatus)
        assertEquals(false, startOut.businessConfirmed)
        assertFalse(startOut.cancelled)

        assertEquals(TaskOutcome.BLOCKED.name, patrolOut.outcome)
        assertEquals(0, patrolOut.taskAttempt)
        assertEquals(RunErrorCode.DEPENDENCY_NOT_READY, patrolOut.errorCode)
        assertEquals(startOut.eventId, patrolOut.causeEventId)

        assertEquals(TaskOutcome.BLOCKED.name, mailOut.outcome)
        assertEquals(0, mailOut.taskAttempt)
        assertEquals(startOut.eventId, mailOut.causeEventId)

        assertEquals(TaskOutcome.SUCCEEDED.name, stopOut.outcome)
        assertEquals(4, callback.taskOutcomes.size)
    }

    /** RUN-01 无障碍路径真入口回归：外层 SUCCEEDED + HUD 超时必须零后继业务 PostTask、触发手势释放、标 BLOCKED。 */
    @Test
    fun `accessibility runner blocks dependent tasks with zero touches when outer wait succeeds but HUD times out`() {
        val resultDir = temp.newFolder("acc-res")
        val postedEntries = mutableListOf<String>()
        val gestureCancels = AtomicInteger(0)
        val localPort = localAccessibilityPort()

        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            var nextId = 1L
            every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                val entry = secondArg<String>()
                postedEntries += entry
                if (entry == "PetitStartApp") {
                    writeAtomicReceipt(
                        resultDir,
                        AgentTaskResultWire(
                            executionId = "exec-acc-1",
                            taskInstanceId = "start-inst-1",
                            taskAttempt = 1,
                            displayGeneration = 0L,
                            action = "PetitStartGame",
                            success = false,
                            worldReady = false,
                            outcome = "FAILED",
                            errorCode = RunErrorCode.WORLD_HUD_TIMEOUT,
                            lastStage = "waiting_launch",
                            stopRequested = true,
                            hudConfirmed = false,
                        ),
                    )
                }
                nextId++
            }
            every { MaaTaskerWait(dummyTasker, any()) } returns MaaStatus.SUCCEEDED
            every { MaaTaskerStopping(dummyTasker) } returns 0.toByte()
        }

        val coordinator = RunDispatchCoordinator("exec-acc-1", frozenDisplayGeneration = 0L, strictDisplayGeneration = false)
        val channel = AgentResultChannel(resultDir)
        val result = localPort.executeTaskLoop(
            lib = lib,
            tasker = dummyTasker,
            plan = petitStartAndPatrolPlan(),
            coordinator = coordinator,
            resultChannel = channel,
            hasAgents = true,
            releaseTouches = { gestureCancels.incrementAndGet() },
            receiptWaitMs = 20L,
        )

        assertEquals(listOf("PetitStartApp"), postedEntries)
        assertTrue(gestureCancels.get() >= 1)
        val failed = result as? ExecutionResult.CompletedWithFailures
        assertNotNull("Expected CompletedWithFailures, got $result", failed)
        assertEquals(RunErrorCode.WORLD_HUD_TIMEOUT, failed!!.errorCode)
        assertEquals(StopOrigin.BUSINESS_FAILURE, failed.stopOrigin)
        assertEquals(2, failed.taskResults.size)
        assertEquals(TaskOutcome.FAILED, failed.taskResults[0].outcome)
        assertEquals(TaskOutcome.BLOCKED, failed.taskResults[1].outcome)
        assertEquals(failed.taskResults[0].eventId, failed.taskResults[1].causeEventId)
    }

    /** 外层框架 SUCCEEDED 但旧 Agent 缺少业务回执 -> 受限等待后标 RESULT_MISSING 并阻断后继任务。 */
    @Test
    fun `missing business receipt after outer framework succeeded marks RESULT_MISSING and blocks dependents`() {
        val resultDir = temp.newFolder("missing-receipt")
        val postedEntries = mutableListOf<String>()
        val runner = MaaRunner(agentHost = mockk(relaxed = true))
        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                postedEntries += secondArg<String>()
                1L
            }
            every { MaaTaskerWait(dummyTasker, any()) } returns MaaStatus.SUCCEEDED
            every { MaaTaskerStopping(dummyTasker) } returns 0.toByte()
        }
        val payload = RunPlanPayload(
            resourcePaths = listOf("./resource"),
            screenWidth = 1280,
            screenHeight = 720,
            executionId = "exec-missing",
            tasks = listOf(
                RuntimeTaskPayload("PetitStartApp", "PetitStartApp", emptyList(), "s1", 1, providesWorldReady = true),
                RuntimeTaskPayload("PetitCoastalFishing", "PetitCoastalFishing", emptyList(), "p1", 1, requiresWorldReady = true),
            ),
        )
        val summary = runner.executeTaskQueue(
            lib = lib,
            currentTasker = dummyTasker,
            payload = payload,
            coordinator = RunDispatchCoordinator("exec-missing"),
            resultChannel = AgentResultChannel(resultDir),
            hasAgents = true,
            receiptWaitMs = 25L,
        )

        assertEquals(listOf("PetitStartApp"), postedEntries)
        assertEquals(RunOutcome.COMPLETED_WITH_FAILURES, summary.runOutcome)
        assertEquals(TaskOutcome.RESULT_MISSING.name, summary.taskOutcomes[0].outcome)
        assertEquals(RunErrorCode.RESULT_MISSING, summary.taskOutcomes[0].errorCode)
        assertEquals(TaskOutcome.BLOCKED.name, summary.taskOutcomes[1].outcome)
        assertEquals(summary.taskOutcomes[0].eventId, summary.taskOutcomes[1].causeEventId)
    }

    /** 框架失败 vs 业务成功/缺回执 + 业务失败优先于迟到用户取消 + 真实用户取消区分。 */
    @Test
    fun `framework failure and stop origin precedence rules match H2_1`() {
        // 1. 框架 FAILED + 无回执 -> 标 FAILED(FRAMEWORK_TASK_FAILED)，绝不误归类为 RESULT_MISSING
        run {
            val c = RunDispatchCoordinator("exec-fw-fail")
            val start = DispatchTaskSpec(0, "PetitStartApp", "PetitStartApp", "s1", 1, providesWorldReady = true)
            val s = c.settleExecutedTask(start, MaaStatus.FAILED, receipt = null)
            assertEquals(TaskOutcome.FAILED.name, s.outcome.outcome)
            assertEquals(RunErrorCode.FRAMEWORK_TASK_FAILED, s.outcome.errorCode)
            assertFalse(c.worldReadyConfirmed)
        }

        // 1b. 框架 FAILED + 无回执但底层已上报 APP_START_PACKAGE_NOT_FOUND -> 透传细分错误码而非退化为 FRAMEWORK_TASK_FAILED
        run {
            val c = RunDispatchCoordinator("exec-fw-pkg-missing")
            val start = DispatchTaskSpec(0, "PetitStartApp", "PetitStartApp", "s1", 1, providesWorldReady = true)
            val s = c.settleExecutedTask(
                task = start,
                frameworkStatus = MaaStatus.FAILED,
                receipt = null,
                extraEvidence = mapOf("lastAppStartOutcome" to "package_not_found"),
                fallbackErrorCode = RunErrorCode.APP_START_PACKAGE_NOT_FOUND,
            )
            assertEquals(TaskOutcome.FAILED.name, s.outcome.outcome)
            assertEquals(RunErrorCode.APP_START_PACKAGE_NOT_FOUND, s.outcome.errorCode)
            assertEquals("package_not_found", s.outcome.evidence["lastAppStartOutcome"])
            assertFalse(c.worldReadyConfirmed)
        }

        // 2. 框架 FAILED + 业务回报成功 -> 仍记录框架失败且不放行依赖任务
        run {
            val c = RunDispatchCoordinator("exec-fw-fail-biz-ok")
            val start = DispatchTaskSpec(0, "PetitStartApp", "PetitStartApp", "s1", 1, providesWorldReady = true)
            val receipt = AgentTaskResultWire(
                executionId = "exec-fw-fail-biz-ok",
                taskInstanceId = "s1",
                taskAttempt = 1,
                success = true,
                worldReady = true,
                hudConfirmed = true,
            )
            val s = c.settleExecutedTask(start, MaaStatus.FAILED, receipt = receipt)
            assertEquals(TaskOutcome.FAILED.name, s.outcome.outcome)
            assertEquals(RunErrorCode.FRAMEWORK_TASK_FAILED, s.outcome.errorCode)
            assertEquals(true, s.outcome.businessConfirmed)
            assertFalse(c.worldReadyConfirmed)
        }

        // 3. 业务失败先锁定后，迟到的用户停止绝不覆盖 BUSINESS_FAILURE 为 USER_CANCEL
        run {
            val c = RunDispatchCoordinator("exec-race")
            val start = DispatchTaskSpec(0, "PetitStartApp", "PetitStartApp", "s1", 1, providesWorldReady = true)
            val timeoutReceipt = AgentTaskResultWire(
                executionId = "exec-race",
                taskInstanceId = "s1",
                taskAttempt = 1,
                success = false,
                worldReady = false,
                outcome = "FAILED",
                errorCode = RunErrorCode.WORLD_HUD_TIMEOUT,
                stopRequested = true,
            )
            c.settleExecutedTask(start, MaaStatus.SUCCEEDED, timeoutReceipt)
            c.markUserStopRequested()
            val summary = c.buildRunSummary()
            assertEquals(StopOrigin.BUSINESS_FAILURE.name, summary.stopOrigin)
            assertEquals(RunOutcome.COMPLETED_WITH_FAILURES, summary.runOutcome)
            assertEquals(RunErrorCode.WORLD_HUD_TIMEOUT, summary.primaryErrorCode)
        }

        // 4. 真正的用户主动取消 -> CANCELLED + USER_CANCEL
        run {
            val c = RunDispatchCoordinator("exec-user-cancel")
            val start = DispatchTaskSpec(0, "PetitStartApp", "PetitStartApp", "s1", 1, providesWorldReady = true)
            c.markUserStopRequested()
            val cancelReceipt = AgentTaskResultWire(
                executionId = "exec-user-cancel",
                taskInstanceId = "s1",
                taskAttempt = 1,
                success = false,
                worldReady = false,
                outcome = "CANCELLED",
                errorCode = RunErrorCode.TASK_CANCELLED,
            )
            val s = c.settleExecutedTask(start, MaaStatus.FAILED, cancelReceipt)
            assertEquals(TaskOutcome.CANCELLED.name, s.outcome.outcome)
            assertTrue(s.outcome.cancelled)
            assertTrue(s.haltRemainingTasks)
            assertEquals(RunOutcome.CANCELLED, c.buildRunSummary().runOutcome)
        }
    }

    /** 无启动任务计划：必须先实景探测主世界 HUD（不沿用历史成功），未就绪阻断、就绪放行；显示代次漂移即阻断。 */
    @Test
    fun `plan without start task runs live world probe and display generation drift blocks execution`() {
        val resultDir = temp.newFolder("probe-res")
        val currentGen = AtomicLong(3L)
        val runner = MaaRunner(
            agentHost = mockk(relaxed = true),
            currentDisplayGeneration = { currentGen.get() },
        )

        // 1. 实景探针失败（未处于主世界）-> PetitCoastalFishing 零 PostTask 并标 BLOCKED
        run {
            val posted = mutableListOf<String>()
            val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
                every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                    val entry = secondArg<String>()
                    posted += entry
                    if (entry == "PetitStartGame") {
                        writeAtomicReceipt(
                            resultDir,
                            AgentTaskResultWire(
                                executionId = "exec-probe-fail",
                                taskInstanceId = "exec-probe-fail:world_probe:0",
                                taskAttempt = 1,
                                displayGeneration = 3L,
                                success = false,
                                worldReady = false,
                                outcome = "FAILED",
                                errorCode = RunErrorCode.WORLD_NOT_READY,
                            ),
                        )
                    }
                    1L
                }
                every { MaaTaskerWait(dummyTasker, any()) } returns MaaStatus.FAILED
                every { MaaTaskerStopping(dummyTasker) } returns 0.toByte()
            }
            val payload = RunPlanPayload(
                resourcePaths = listOf("./resource"),
                screenWidth = 1280,
                screenHeight = 720,
                displayMode = DisplayMode.BACKGROUND,
                executionId = "exec-probe-fail",
                displayGeneration = 3L,
                tasks = listOf(
                    RuntimeTaskPayload("PetitCoastalFishing", "PetitCoastalFishing", emptyList(), "p1", 1, requiresWorldReady = true),
                ),
            )
            val summary = runner.executeTaskQueue(
                lib = lib,
                currentTasker = dummyTasker,
                payload = payload,
                coordinator = RunDispatchCoordinator("exec-probe-fail", frozenDisplayGeneration = 3L, strictDisplayGeneration = true),
                resultChannel = AgentResultChannel(resultDir),
                hasAgents = true,
                receiptWaitMs = 20L,
            )
            assertEquals(listOf("PetitStartGame"), posted)
            assertEquals(TaskOutcome.BLOCKED.name, summary.taskOutcomes.single().outcome)
            assertEquals(RunErrorCode.WORLD_NOT_READY, summary.primaryErrorCode)
        }

        // 2. 启动成功后中途虚拟屏重建（displayGeneration 3 -> 4）-> 旧就绪态作废，后继任务标 BLOCKED(DISPLAY_GENERATION_STALE)
        run {
            val posted = mutableListOf<String>()
            val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
                every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                    val entry = secondArg<String>()
                    posted += entry
                    if (entry == "PetitStartApp") {
                        writeAtomicReceipt(
                            resultDir,
                            AgentTaskResultWire(
                                executionId = "exec-gen-drift",
                                taskInstanceId = "s1",
                                taskAttempt = 1,
                                displayGeneration = 3L,
                                success = true,
                                worldReady = true,
                                hudConfirmed = true,
                                outcome = "SUCCEEDED",
                            ),
                        )
                    }
                    1L
                }
                every { MaaTaskerWait(dummyTasker, any()) } answers {
                    // 进游完成后模拟虚拟屏重建，代次由 3 递增到 4
                    currentGen.set(4L)
                    MaaStatus.SUCCEEDED
                }
                every { MaaTaskerStopping(dummyTasker) } returns 0.toByte()
            }
            currentGen.set(3L)
            val payload = RunPlanPayload(
                resourcePaths = listOf("./resource"),
                screenWidth = 1280,
                screenHeight = 720,
                displayMode = DisplayMode.BACKGROUND,
                executionId = "exec-gen-drift",
                displayGeneration = 3L,
                tasks = listOf(
                    RuntimeTaskPayload("PetitStartApp", "PetitStartApp", emptyList(), "s1", 1, providesWorldReady = true),
                    RuntimeTaskPayload("PetitCoastalFishing", "PetitCoastalFishing", emptyList(), "p1", 1, requiresWorldReady = true),
                ),
            )
            val summary = runner.executeTaskQueue(
                lib = lib,
                currentTasker = dummyTasker,
                payload = payload,
                coordinator = RunDispatchCoordinator("exec-gen-drift", frozenDisplayGeneration = 3L, strictDisplayGeneration = true),
                resultChannel = AgentResultChannel(resultDir),
                hasAgents = true,
                receiptWaitMs = 20L,
            )
            assertEquals(listOf("PetitStartApp"), posted)
            assertEquals(TaskOutcome.BLOCKED.name, summary.taskOutcomes[1].outcome)
            assertEquals(RunErrorCode.DISPLAY_GENERATION_STALE, summary.taskOutcomes[1].errorCode)
        }
    }

    /** AgentResultChannel：兜底 stdout 直接拦截与路径穿越拒绝。 */
    @Test
    fun `AgentResultChannel captures direct stdout fallback and rejects path traversal`() {
        val dir = temp.newFolder("channel-res")
        val channel = AgentResultChannel(dir)
        assertNull(channel.resolveSafeChild("../escape.json"))
        assertNull(channel.resolveSafeChild("sub/file.json"))

        val file = channel.prepareForTask("e1", "inst-1", 1, 2L, "PetitStartApp", "PetitStartApp")
        assertNotNull(file)
        val wire = AgentTaskResultWire(
            executionId = "e1",
            taskInstanceId = "inst-1",
            taskAttempt = 1,
            displayGeneration = 2L,
            success = false,
            worldReady = false,
            errorCode = RunErrorCode.WORLD_HUD_TIMEOUT,
        )
        // 不写文件，模拟只读磁盘场景，仅通过直接输出泵回调送入 @@PETIT:TASK_RESULT@@
        channel.onDirectAgentOutput("noise line\n${AgentResultChannel.TASK_RESULT_PREFIX} ${runPlanWireJson.encodeToString(wire)}")
        val read = channel.readReceipt("e1", "inst-1", 1, file, awaitIfMissing = true, maxWaitMs = 20L)
        assertNotNull(read)
        assertEquals(RunErrorCode.WORLD_HUD_TIMEOUT, read!!.errorCode)
    }

    /** App 侧回调必须接收权威 onTaskOutcomeJson / onRunSummaryJson 并阻止迟到回调覆盖已提交终态。 */
    @Test
    fun `runner port applies authoritative structured outcomes and blocks late callback overwrite`() = runTest(dispatcher) {
        val service = FakePrivilegedService()
        val (runner, callbacks) = port(this, service)
        val events = mutableListOf<RunnerEventEnvelope>()
        backgroundScope.launch(UnconfinedTestDispatcher(testScheduler)) {
            runner.events.collect { events += it }
        }

        assertEquals(RunnerCommandResult.Accepted, runner.start(petitStartAndPatrolPlan(), "exec-run-01"))
        advanceUntilIdle()

        val cb = callbacks.single()
        val startOutcome = TaskOutcomeWire(
            executionId = "exec-run-01",
            taskInstanceId = "start-inst-1",
            taskAttempt = 1,
            index = 0,
            taskName = "PetitStartApp",
            outcome = TaskOutcome.FAILED.name,
            success = false,
            cancelled = false,
            errorCode = RunErrorCode.WORLD_HUD_TIMEOUT,
            causeEventId = "exec-run-01:runner:1",
            eventId = "exec-run-01:runner:1",
            sourceSeq = 1L,
            frameworkStatus = "SUCCEEDED",
            businessConfirmed = false,
            displayGeneration = 2L,
            lastStage = "waiting_launch",
            stopOrigin = StopOrigin.BUSINESS_FAILURE.name,
            message = "WORLD_HUD_TIMEOUT",
        )
        val patrolBlocked = TaskOutcomeWire(
            executionId = "exec-run-01",
            taskInstanceId = "patrol-inst-1",
            taskAttempt = 0,
            index = 1,
            taskName = "PetitCoastalFishing",
            outcome = TaskOutcome.BLOCKED.name,
            success = false,
            cancelled = false,
            errorCode = RunErrorCode.DEPENDENCY_NOT_READY,
            causeEventId = "exec-run-01:runner:1",
            eventId = "exec-run-01:runner:2",
            sourceSeq = 2L,
            businessConfirmed = false,
            displayGeneration = 2L,
            stopOrigin = StopOrigin.BUSINESS_FAILURE.name,
            message = "blocked",
        )
        val summary = RunSummaryWire(
            executionId = "exec-run-01",
            runOutcome = RunOutcome.COMPLETED_WITH_FAILURES,
            reason = RunErrorCode.WORLD_HUD_TIMEOUT,
            stopOrigin = StopOrigin.BUSINESS_FAILURE.name,
            primaryErrorCode = RunErrorCode.WORLD_HUD_TIMEOUT,
            primaryCauseEventId = "exec-run-01:runner:1",
            displayGeneration = 2L,
            taskOutcomes = listOf(startOutcome, patrolBlocked),
        )

        cb.onTaskStarted("PetitStartApp", 0, 2)
        cb.onTaskOutcomeJson("exec-run-01", runPlanWireJson.encodeToString(startOutcome))
        // 同索引兼容回调不得重复追加 taskResults
        cb.onTaskFinished("PetitStartApp", false, "WORLD_HUD_TIMEOUT", false)
        cb.onTaskOutcomeJson("exec-run-01", runPlanWireJson.encodeToString(patrolBlocked))
        cb.onRunSummaryJson("exec-run-01", runPlanWireJson.encodeToString(summary))

        // 迟到的旧版回调尝试把结局写成 COMPLETED：绝不允许覆盖已提交终态
        cb.onFinished(RunOutcome.COMPLETED, "")

        assertEquals(RunnerPhase.Idle, runner.state.value.phase)
        val latest = runner.state.value.latestResult as? ExecutionResult.CompletedWithFailures
        assertNotNull("latestResult must stay CompletedWithFailures, got ${runner.state.value.latestResult}", latest)
        assertEquals(RunErrorCode.WORLD_HUD_TIMEOUT, latest!!.errorCode)
        assertEquals("exec-run-01:runner:1", latest.causeEventId)
        assertEquals(StopOrigin.BUSINESS_FAILURE, latest.stopOrigin)
        assertEquals(2, latest.taskResults.size)
        assertEquals(TaskOutcome.FAILED, latest.taskResults[0].outcome)
        assertEquals(TaskOutcome.BLOCKED, latest.taskResults[1].outcome)
        assertEquals("exec-run-01:runner:1", latest.taskResults[1].causeEventId)
        assertEquals(1, events.count { it.event is RunnerEvent.ExecutionFinished })
    }

    /** oneway 回调丢失时，reconcileWhileRunning 必须通过 getLastRunResultJson(107) 拉回权威业务结局而非编造未知中止。 */
    @Test
    fun `reconciliation recovers authoritative run summary via getLastRunResultJson when callback is lost`() = runTest(dispatcher) {
        val service = FakePrivilegedService()
        val (runner, _) = port(this, service)

        assertEquals(RunnerCommandResult.Accepted, runner.start(petitStartAndPatrolPlan(), "exec-lost-cb"))
        advanceUntilIdle()

        val summary = RunSummaryWire(
            executionId = "exec-lost-cb",
            runOutcome = RunOutcome.COMPLETED_WITH_FAILURES,
            reason = RunErrorCode.RESULT_MISSING,
            stopOrigin = StopOrigin.BUSINESS_FAILURE.name,
            primaryErrorCode = RunErrorCode.RESULT_MISSING,
            primaryCauseEventId = "exec-lost-cb:runner:1",
            displayGeneration = 1L,
            taskOutcomes = listOf(
                TaskOutcomeWire(
                    executionId = "exec-lost-cb",
                    taskInstanceId = "start-inst-1",
                    taskAttempt = 1,
                    index = 0,
                    taskName = "PetitStartApp",
                    outcome = TaskOutcome.RESULT_MISSING.name,
                    success = false,
                    errorCode = RunErrorCode.RESULT_MISSING,
                    causeEventId = "exec-lost-cb:runner:1",
                    eventId = "exec-lost-cb:runner:1",
                    sourceSeq = 1L,
                ),
            ),
        )
        service.lastRunResultJsonByExecution["exec-lost-cb"] = runPlanWireJson.encodeToString(summary)
        service.running = false

        advanceTimeBy(8_000L)
        advanceUntilIdle()

        assertEquals(RunnerPhase.Idle, runner.state.value.phase)
        val latest = runner.state.value.latestResult as? ExecutionResult.CompletedWithFailures
        assertNotNull("Expected authoritative CompletedWithFailures recovered via AIDL 107, got ${runner.state.value.latestResult}", latest)
        assertEquals(RunErrorCode.RESULT_MISSING, latest!!.errorCode)
        assertEquals(TaskOutcome.RESULT_MISSING, latest.taskResults.single().outcome)
    }

    /** RunPlanBuilder 必须将稳定 taskInstanceId 与 28 项任务依赖声明写入 RuntimeTask，且非 PetitMeow 任务默认兼容不误阻断。 */
    @Test
    fun `RunPlanBuilder populates taskInstanceId and world-ready dependencies for duplicate task names`() {
        fun taskDef(name: String, label: String) = TaskDefinition(
            name = name,
            entry = name,
            label = label,
            description = null,
            groups = emptyList(),
            optionNames = emptyList(),
            pipelineOverride = JsonObject(emptyMap()),
            controllers = emptyList(),
            resources = emptyList(),
            defaultCheck = false,
        )
        val definition = ProjectDefinition(
            name = "PetitMeow",
            version = "0.3.5",
            controllers = listOf(ControllerDefinition(name = "petit_android")),
            resources = listOf(ResourceDefinition(name = "default", paths = listOf("./resource"))),
            tasks = listOf(
                taskDef("PetitStartApp", "启动进游"),
                taskDef("PetitCoastalFishing", "海岸巡海"),
                taskDef("PetitStopApp", "关闭游戏"),
                taskDef("PetitInspectUI", "界面诊断"),
            ),
            groups = emptyList(),
            options = emptyMap(),
            templates = emptyList(),
        )
        val cfgId = RunConfigurationId("c1")
        val config = UserConfiguration(
            activeControllerName = "petit_android",
            activeResourceName = "default",
            activeConfigurationId = cfgId,
            configurations = listOf(
                RunConfiguration(
                    id = cfgId,
                    name = "default",
                    tasks = listOf(
                        ConfiguredTask(taskName = "PetitStartApp", instanceId = "id-start"),
                        ConfiguredTask(taskName = "PetitCoastalFishing", customLabel = "巡海一", instanceId = "id-fish-1"),
                        ConfiguredTask(taskName = "PetitCoastalFishing", customLabel = "巡海二", instanceId = "id-fish-2"),
                        ConfiguredTask(taskName = "PetitInspectUI", instanceId = "id-inspect"),
                        ConfiguredTask(taskName = "PetitStopApp", instanceId = "id-stop"),
                    ),
                ),
            ),
        )

        val result = RunPlanBuilder.build(definition, config) as RunPlanResult.Success
        val tasks = result.plan.tasks
        assertEquals(5, tasks.size)
        assertEquals("id-start", tasks[0].taskInstanceId)
        assertTrue(tasks[0].providesWorldReady)
        assertFalse(tasks[0].requiresWorldReady)
        assertEquals(TaskCategory.WORLD_PROVIDER, tasks[0].taskCategory)

        assertEquals("id-fish-1", tasks[1].taskInstanceId)
        assertEquals("巡海一", tasks[1].label)
        assertTrue(tasks[1].requiresWorldReady)
        assertEquals("id-fish-2", tasks[2].taskInstanceId)
        assertEquals("巡海二", tasks[2].label)
        assertTrue(tasks[2].requiresWorldReady)

        assertFalse(tasks[3].requiresWorldReady)
        assertEquals(TaskCategory.DIAGNOSTIC, tasks[3].taskCategory)

        assertFalse(tasks[4].requiresWorldReady)
        assertEquals(TaskCategory.SYSTEM_CLEANUP, tasks[4].taskCategory)

        val instanceLabels = result.plan.taskInstanceLabelMap()
        assertEquals("巡海一", instanceLabels["id-fish-1"])
        assertEquals("巡海二", instanceLabels["id-fish-2"])
    }

    @Test
    fun `AR-067 recordLiveWorldProbeResult rechecks user and business stop flags after probe returns success`() {
        val spec = DispatchTaskSpec(
            index = 0,
            taskName = "PetitCoastalFishing",
            entry = "PetitCoastalFishing",
            taskInstanceId = "fish-1",
            taskAttempt = 1,
            providesWorldReady = false,
            requiresWorldReady = true,
            taskCategory = TaskCategory.BUSINESS,
        )

        // 1. 探针挂起期间用户取消，即使探针恰好返回成功也不得放行 ExecuteTask。
        val userStopCoord = RunDispatchCoordinator("exec-ar067-user", frozenDisplayGeneration = 3L, strictDisplayGeneration = true)
        assertEquals(DispatchDecision.RequireLiveWorldProbe, userStopCoord.evaluateBeforeDispatch(spec, 3L))
        userStopCoord.markUserStopRequested()
        val okReceiptUser = AgentTaskResultWire(
            executionId = "exec-ar067-user",
            taskInstanceId = "exec-ar067-user:world_probe:0",
            taskAttempt = 1,
            displayGeneration = 3L,
            action = "PetitStartGame",
            success = true,
            worldReady = true,
            outcome = "SUCCEEDED",
            hudConfirmed = true,
        )
        val userDecision = userStopCoord.recordLiveWorldProbeResult(
            task = spec,
            probeTaskInstanceId = "exec-ar067-user:world_probe:0",
            frameworkStatus = MaaStatus.SUCCEEDED,
            receipt = okReceiptUser,
            currentDisplayGeneration = 3L,
        )
        assertEquals(DispatchDecision.CancelRun, userDecision)

        // 2. 探针挂起期间触发业务失败熔断，即使探针返回成功也必须阻断并沿用首因错误码。
        val failureStopCoord = RunDispatchCoordinator("exec-ar067-fail", frozenDisplayGeneration = 3L, strictDisplayGeneration = true)
        assertEquals(DispatchDecision.RequireLiveWorldProbe, failureStopCoord.evaluateBeforeDispatch(spec, 3L))
        failureStopCoord.markBusinessFailureStopRequested(
            errorCode = "CAPTURE_STALE",
            reason = "capture stalled during probe",
            origin = StopOrigin.BUSINESS_FAILURE,
        )
        val okReceiptFail = AgentTaskResultWire(
            executionId = "exec-ar067-fail",
            taskInstanceId = "exec-ar067-fail:world_probe:0",
            taskAttempt = 1,
            displayGeneration = 3L,
            action = "PetitStartGame",
            success = true,
            worldReady = true,
            outcome = "SUCCEEDED",
            hudConfirmed = true,
        )
        val failDecision = failureStopCoord.recordLiveWorldProbeResult(
            task = spec,
            probeTaskInstanceId = "exec-ar067-fail:world_probe:0",
            frameworkStatus = MaaStatus.SUCCEEDED,
            receipt = okReceiptFail,
            currentDisplayGeneration = 3L,
        )
        assertTrue("Expected BlockTask on failureStopRequested, got $failDecision", failDecision is DispatchDecision.BlockTask)
        val blocked = failDecision as DispatchDecision.BlockTask
        assertTrue(blocked.needTouchCleanup)
        assertEquals(TaskOutcome.BLOCKED.name, blocked.outcome.outcome)
        assertEquals("CAPTURE_STALE", blocked.outcome.errorCode)
    }

    @Test
    fun `AR-067 accessibility executeTaskLoop halts before business task when user stops during world probe`() {
        val resultDir = temp.newFolder("ar067-acc-probe")
        val postedEntries = mutableListOf<String>()
        val postStopCount = AtomicInteger(0)
        val localPort = localAccessibilityPort()
        val plan = RunPlan(
            projectName = "PetitMeow",
            projectVersion = "0.3.7",
            controller = ControllerDefinition(),
            resource = ResourceDefinition("default", listOf("./resource")),
            runConfigurationId = RunConfigurationId("cfg-probe"),
            tasks = listOf(
                RuntimeTask(
                    taskName = "PetitCoastalFishing",
                    entry = "PetitCoastalFishing",
                    pipelineOverrides = emptyList(),
                    label = "海岸巡海钓鱼",
                    taskInstanceId = "fish-inst-1",
                    taskAttempt = 1,
                    providesWorldReady = false,
                    requiresWorldReady = true,
                    taskCategory = TaskCategory.BUSINESS,
                ),
            ),
        )
        val runState = localPort.tryAcquireRun(plan, "exec-ar067-acc")!!
        val coordinator = RunDispatchCoordinator("exec-ar067-acc", frozenDisplayGeneration = 0L, strictDisplayGeneration = false)
        val channel = AgentResultChannel(resultDir)

        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            var nextId = 1L
            every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                val entry = secondArg<String>()
                postedEntries += entry
                if (entry == "PetitStartGame") {
                    writeAtomicReceipt(
                        resultDir,
                        AgentTaskResultWire(
                            executionId = "exec-ar067-acc",
                            taskInstanceId = "exec-ar067-acc:world_probe:0",
                            taskAttempt = 1,
                            displayGeneration = 0L,
                            action = "PetitStartGame",
                            success = true,
                            worldReady = true,
                            outcome = "SUCCEEDED",
                            hudConfirmed = true,
                        ),
                    )
                }
                nextId++
            }
            every { MaaTaskerWait(dummyTasker, any()) } answers {
                // 模拟在世界探针阻塞期间用户点击停止
                runState.stopRequested.set(true)
                MaaStatus.SUCCEEDED
            }
            every { MaaTaskerPostStop(dummyTasker) } answers {
                postStopCount.incrementAndGet()
                1L
            }
        }

        val result = localPort.executeTaskLoop(
            lib = lib,
            tasker = dummyTasker,
            plan = plan,
            coordinator = coordinator,
            resultChannel = channel,
            hasAgents = true,
            receiptWaitMs = 20L,
            runState = runState,
        )

        assertEquals(listOf("PetitStartGame"), postedEntries)
        assertTrue(result is ExecutionResult.Cancelled)
        assertTrue(postStopCount.get() >= 1)
    }

    @Test
    fun `PetitAutoCooking bypasses live world probe so cooking UI launch does not deadlock`() {
        val dep = PetitTaskDependencyRegistry.resolve("PetitAutoCooking")
        assertFalse(dep.requiresWorldReady)

        val coord = RunDispatchCoordinator(
            executionId = "exec-cook-direct",
            frozenDisplayGeneration = 0L,
            strictDisplayGeneration = false,
        )
        val spec = DispatchTaskSpec(
            index = 0,
            taskInstanceId = "t-cook",
            taskName = "PetitAutoCooking",
            entry = "PetitAutoCooking",
            providesWorldReady = dep.providesWorldReady,
            requiresWorldReady = dep.requiresWorldReady,
        )
        assertEquals(DispatchDecision.ExecuteTask, coord.evaluateBeforeDispatch(spec, 0L))
    }

    @Test
    fun `PetitAutoRecovery bypasses live world probe standalone but blocks when prior world provider failed`() {
        val dep = PetitTaskDependencyRegistry.resolve("PetitAutoRecovery")
        assertFalse(dep.requiresWorldReady)
        assertTrue(PetitTaskDependencyRegistry.blocksOnWorldProviderFailure("PetitAutoRecovery"))

        val standaloneCoord = RunDispatchCoordinator(
            executionId = "exec-recovery-standalone",
            frozenDisplayGeneration = 1L,
            strictDisplayGeneration = false,
        )
        val recoverySpec = DispatchTaskSpec(
            index = 0,
            taskInstanceId = "t-rec",
            taskName = "PetitAutoRecovery",
            entry = "PetitAutoRecovery",
            providesWorldReady = dep.providesWorldReady,
            requiresWorldReady = dep.requiresWorldReady,
            taskCategory = dep.category,
        )
        assertEquals(DispatchDecision.ExecuteTask, standaloneCoord.evaluateBeforeDispatch(recoverySpec, 1L))

        val failedWorldCoord = RunDispatchCoordinator(
            executionId = "exec-recovery-after-failed-probe",
            frozenDisplayGeneration = 1L,
            strictDisplayGeneration = false,
        )
        val mailDep = PetitTaskDependencyRegistry.resolve("PetitClaimMail")
        val mailSpec = DispatchTaskSpec(
            index = 0,
            taskInstanceId = "t-mail",
            taskName = "PetitClaimMail",
            entry = "PetitClaimMail",
            providesWorldReady = mailDep.providesWorldReady,
            requiresWorldReady = mailDep.requiresWorldReady,
            taskCategory = mailDep.category,
        )
        failedWorldCoord.recordLiveWorldProbeResult(
            task = mailSpec,
            probeTaskInstanceId = "probe-0",
            frameworkStatus = MaaStatus.FAILED,
            receipt = null,
            currentDisplayGeneration = 1L,
        )
        val blockedDecision = failedWorldCoord.evaluateBeforeDispatch(recoverySpec.copy(index = 1), 1L)
        assertTrue("Expected BlockTask when worldProviderFailed=true, got $blockedDecision", blockedDecision is DispatchDecision.BlockTask)
        assertEquals(
            RunErrorCode.DEPENDENCY_NOT_READY,
            (blockedDecision as DispatchDecision.BlockTask).outcome.errorCode,
        )
    }
}
