package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.maa.MaaFrameworkLibrary
import com.aliothmoon.maafw.maa.MaaStatus
import com.aliothmoon.maafw.remote.MaaRunner
import com.aliothmoon.maafw.remote.internal.AppWatchdog
import com.sun.jna.Pointer
import io.mockk.every
import io.mockk.mockk
import io.mockk.verify
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong

/**
 * 队列级主世界极速短路（阶段一 MVP）与统一 L4 `RELAUNCH_AND_RESUME` 状态机（阶段一 + 阶段二）回归单测：
 * 1. `PetitStartApp` 主世界 2s 探针极速短路（命中 / 未命中 / 不在屏 / 开关关闭）；
 * 2. L4 默认关闭红线（即使 `STATE_APP_DIED` / `pond_game_restarted` 亦 0 次重启）；
 * 3. L4 开启后覆盖 `STATE_APP_DIED`、`pond_game_restarted`、`network_relaunch_needed`、L1–L3 熔断含重建 VD 与新显示代次接管；
 * 4. 不可重入任务（`PetitAutoCooking`/`PetitGlenSell`）、`SECURITY_EXCEPTION`、用户取消、`ManualLoginGuard`、主屏 `displayId=0`、冷启动窗、预算与 90s 冷却拦截；
 * 5. 重启或 `PetitStartGame(180s)` 失败 / 遇敏感页立即止损停队列（绝不二次连杀）；
 * 6. `RunPlanPayload` JSON 往返与老 JSON 缺字段向后兼容。
 */
class SharedTaskQueueRecoveryTest {

    @get:Rule
    val temp = TemporaryFolder()

    private val dummyTasker = Pointer.createConstant(0x5101L)
    private val refreshedTasker = Pointer.createConstant(0x5202L)
    private val targetPkg = "com.miHoYo.Planet"

    private fun writeReceipt(resultDir: File, receipt: AgentTaskResultWire) {
        val file = File(
            resultDir,
            AgentResultChannel.safeResultFileName(
                executionId = receipt.executionId,
                taskInstanceId = receipt.taskInstanceId,
                taskAttempt = receipt.taskAttempt,
            ),
        )
        file.writeText(runPlanWireJson.encodeToString(receipt), Charsets.UTF_8)
    }

    private fun readyCoordinator(executionId: String, displayGeneration: Long = 1L): RunDispatchCoordinator =
        RunDispatchCoordinator(
            executionId = executionId,
            frozenDisplayGeneration = displayGeneration,
            strictDisplayGeneration = true,
        ).apply {
            confirmWorldReadyAfterL4Recovery(displayGeneration)
        }

    private fun startAppItem(instanceId: String = "inst-start") = SharedTaskQueueItem(
        taskName = "PetitStartApp",
        entry = "PetitStartApp",
        pipelineOverrides = listOf(
            JsonObject(
                mapOf(
                    "PetitStartApp" to JsonObject(
                        mapOf("package" to JsonPrimitive(targetPkg)),
                    ),
                ),
            ),
        ),
        taskInstanceId = instanceId,
        taskAttempt = 1,
        providesWorldReady = true,
        requiresWorldReady = false,
        taskCategory = TaskCategory.WORLD_PROVIDER,
    )

    private fun businessItem(
        name: String,
        instanceId: String = "inst-$name",
        requiresWorldReady: Boolean = false,
    ) = SharedTaskQueueItem(
        taskName = name,
        entry = name,
        pipelineOverrides = emptyList(),
        taskInstanceId = instanceId,
        taskAttempt = 1,
        providesWorldReady = false,
        requiresWorldReady = requiresWorldReady,
        taskCategory = TaskCategory.BUSINESS,
    )

    // ── 1. 主世界极速短路（阶段一 MVP） ──

    @Test
    fun `fast skip short-circuits PetitStartApp when strictly on virtual display and 2s probe hits worldReady`() {
        val resultDir = temp.newFolder("fast-skip-hit")
        val channel = AgentResultChannel(resultDir).apply { ensureReadyAndPrune() }
        val posted = mutableListOf<Pair<String, String>>()
        val infoLogs = mutableListOf<String>()
        val executionId = "exec-fast-hit"
        val taskIdGen = AtomicLong(10L)

        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                val entry = secondArg<String>()
                val overrides = thirdArg<String>()
                posted += entry to overrides
                if (entry == SharedTaskQueueExecutor.WORLD_PROBE_ENTRY) {
                    writeReceipt(
                        resultDir,
                        AgentTaskResultWire(
                            executionId = executionId,
                            taskInstanceId = "$executionId:start_app_fast_probe:0",
                            taskAttempt = 1,
                            displayGeneration = 1L,
                            action = entry,
                            success = true,
                            worldReady = true,
                            hudConfirmed = true,
                        ),
                    )
                } else {
                    writeReceipt(
                        resultDir,
                        AgentTaskResultWire(
                            executionId = executionId,
                            taskInstanceId = "inst-mail",
                            taskAttempt = 1,
                            displayGeneration = 1L,
                            action = entry,
                            success = true,
                        ),
                    )
                }
                taskIdGen.incrementAndGet()
            }
            every { MaaTaskerWait(dummyTasker, any()) } returns MaaStatus.SUCCEEDED
            every { MaaTaskerStopping(dummyTasker) } returns 0
        }

        val coordinator = RunDispatchCoordinator(
            executionId = executionId,
            frozenDisplayGeneration = 1L,
            strictDisplayGeneration = true,
        )
        val summary = SharedTaskQueueExecutor.execute(
            lib = lib,
            initialTasker = dummyTasker,
            tasks = listOf(
                startAppItem("inst-start"),
                businessItem("PetitClaimMail", "inst-mail", requiresWorldReady = true),
            ),
            resilienceConfig = QueueResilienceConfig(),
            coordinator = coordinator,
            resultChannel = channel,
            hasAgents = true,
            receiptWaitMs = 50L,
            recoveryPolicy = AppRecoveryPolicyConfig(skipStartAppWhenInWorld = true),
            hooks = object : SharedTaskQueueHooks {
                override fun resolveDisplayGeneration(): Long = 1L
                override fun resolveTargetPackage(item: SharedTaskQueueItem): String = targetPkg
                override fun isAppStrictlyOnVirtualDisplay(packageName: String): Boolean = packageName == targetPkg
                override fun logInfo(message: String) {
                    infoLogs += message
                }
            },
        )

        assertEquals(RunOutcome.COMPLETED, summary.runOutcome)
        assertEquals(2, summary.taskOutcomes.size)
        assertEquals(TaskOutcome.SUCCEEDED.name, summary.taskOutcomes[0].outcome)
        assertEquals("true", summary.taskOutcomes[0].evidence["fastPathSkippedStartApp"])
        assertEquals(TaskOutcome.SUCCEEDED.name, summary.taskOutcomes[1].outcome)
        // 0 次 PetitStartApp，1 次 2s 只读探针 + 1 次 PetitClaimMail（无需二次主世界探针）
        assertEquals(listOf("PetitStartGame", "PetitClaimMail"), posted.map { it.first })
        assertEquals(SharedTaskQueueExecutor.FAST_WORLD_PROBE_OVERRIDE_JSON, posted[0].second)
        assertTrue(infoLogs.any { it.contains("fast_world_probe_hit") && it.contains("PetitStartApp") })
    }

    @Test
    fun `fast skip falls back smoothly to full PetitStartApp on probe miss, off-VD, or switch disabled`() {
        // 1) 探针未命中主世界 -> 平滑回退完整 PetitStartApp
        run {
            val resultDir = temp.newFolder("fast-skip-miss")
            val channel = AgentResultChannel(resultDir).apply { ensureReadyAndPrune() }
            val posted = mutableListOf<String>()
            val executionId = "exec-fast-miss"
            val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
                var nextId = 1L
                every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                    val entry = secondArg<String>()
                    posted += entry
                    if (entry == SharedTaskQueueExecutor.WORLD_PROBE_ENTRY) {
                        writeReceipt(
                            resultDir,
                            AgentTaskResultWire(
                                executionId = executionId,
                                taskInstanceId = "$executionId:start_app_fast_probe:0",
                                taskAttempt = 1,
                                displayGeneration = 1L,
                                success = false,
                                worldReady = false,
                            ),
                        )
                    } else if (entry == "PetitStartApp") {
                        writeReceipt(
                            resultDir,
                            AgentTaskResultWire(
                                executionId = executionId,
                                taskInstanceId = "inst-start",
                                taskAttempt = 1,
                                displayGeneration = 1L,
                                success = true,
                                worldReady = true,
                                hudConfirmed = true,
                            ),
                        )
                    }
                    nextId++
                }
                every { MaaTaskerWait(dummyTasker, any()) } returns MaaStatus.SUCCEEDED
                every { MaaTaskerStopping(dummyTasker) } returns 0
            }
            val summary = SharedTaskQueueExecutor.execute(
                lib = lib,
                initialTasker = dummyTasker,
                tasks = listOf(startAppItem()),
                resilienceConfig = QueueResilienceConfig(),
                coordinator = RunDispatchCoordinator(executionId, frozenDisplayGeneration = 1L, strictDisplayGeneration = true),
                resultChannel = channel,
                hasAgents = true,
                receiptWaitMs = 50L,
                recoveryPolicy = AppRecoveryPolicyConfig(skipStartAppWhenInWorld = true),
                hooks = object : SharedTaskQueueHooks {
                    override fun resolveDisplayGeneration(): Long = 1L
                    override fun resolveTargetPackage(item: SharedTaskQueueItem): String = targetPkg
                    override fun isAppStrictlyOnVirtualDisplay(packageName: String): Boolean = true
                },
            )
            assertEquals(listOf("PetitStartGame", "PetitStartApp"), posted)
            assertEquals(RunOutcome.COMPLETED, summary.runOutcome)
            assertEquals(TaskOutcome.SUCCEEDED.name, summary.taskOutcomes.single().outcome)
        }

        // 2) 不严格在虚拟屏 & 3) skipStartAppWhenInWorld=false -> 均不发快速探针，直接执行完整 PetitStartApp
        for ((label, strictlyOnVd, skipEnabled) in listOf(
            Triple("not-on-vd", false, true),
            Triple("switch-off", true, false),
        )) {
            val resultDir = temp.newFolder("fast-skip-$label")
            val channel = AgentResultChannel(resultDir).apply { ensureReadyAndPrune() }
            val posted = mutableListOf<String>()
            val executionId = "exec-$label"
            val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
                var nextId = 1L
                every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                    val entry = secondArg<String>()
                    posted += entry
                    writeReceipt(
                        resultDir,
                        AgentTaskResultWire(
                            executionId = executionId,
                            taskInstanceId = "inst-start",
                            taskAttempt = 1,
                            displayGeneration = 1L,
                            success = true,
                            worldReady = true,
                            hudConfirmed = true,
                        ),
                    )
                    nextId++
                }
                every { MaaTaskerWait(dummyTasker, any()) } returns MaaStatus.SUCCEEDED
                every { MaaTaskerStopping(dummyTasker) } returns 0
            }
            val summary = SharedTaskQueueExecutor.execute(
                lib = lib,
                initialTasker = dummyTasker,
                tasks = listOf(startAppItem()),
                resilienceConfig = QueueResilienceConfig(),
                coordinator = RunDispatchCoordinator(executionId, frozenDisplayGeneration = 1L, strictDisplayGeneration = true),
                resultChannel = channel,
                hasAgents = true,
                receiptWaitMs = 50L,
                recoveryPolicy = AppRecoveryPolicyConfig(skipStartAppWhenInWorld = skipEnabled),
                hooks = object : SharedTaskQueueHooks {
                    override fun resolveDisplayGeneration(): Long = 1L
                    override fun resolveTargetPackage(item: SharedTaskQueueItem): String = targetPkg
                    override fun isAppStrictlyOnVirtualDisplay(packageName: String): Boolean = strictlyOnVd
                },
            )
            assertEquals("$label should post only PetitStartApp", listOf("PetitStartApp"), posted)
            assertEquals(RunOutcome.COMPLETED, summary.runOutcome)
        }
    }

    // ── 2. L4 开关默认关闭 -> 0 次重启 ──

    @Test
    fun `l4 disabled by default performs zero relaunches even on STATE_APP_DIED or pond_game_restarted`() {
        val resultDir = temp.newFolder("l4-disabled-default")
        val channel = AgentResultChannel(resultDir).apply { ensureReadyAndPrune() }
        val executionId = "exec-l4-off"
        var relaunchCalls = 0

        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            var id = 1L
            every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                writeReceipt(
                    resultDir,
                    AgentTaskResultWire(
                        executionId = executionId,
                        taskInstanceId = "inst-pond",
                        taskAttempt = 1,
                        displayGeneration = 1L,
                        success = false,
                        errorCode = "pond_game_restarted",
                        detail = "pond_game_restarted",
                    ),
                )
                id++
            }
            every { MaaTaskerWait(dummyTasker, any()) } returns MaaStatus.FAILED
            every { MaaTaskerStopping(dummyTasker) } returns 0
        }

        val summary = SharedTaskQueueExecutor.execute(
            lib = lib,
            initialTasker = dummyTasker,
            tasks = listOf(businessItem("PetitSixPondFishing", "inst-pond")),
            resilienceConfig = QueueResilienceConfig(),
            coordinator = readyCoordinator(executionId),
            resultChannel = channel,
            hasAgents = true,
            receiptWaitMs = 50L,
            // 默认策略：autoRelaunchEnabled = false
            recoveryPolicy = AppRecoveryPolicyConfig(),
            hooks = object : SharedTaskQueueHooks {
                override fun resolveDisplayGeneration(): Long = 1L
                override fun resolveTargetPackage(item: SharedTaskQueueItem): String = targetPkg
                override fun captureRecoveryRuntimeSnapshot(item: SharedTaskQueueItem) = RecoveryRuntimeSnapshot(
                    displayId = 66,
                    watchdogAppDied = true,
                )

                override fun relaunchTargetAppForRecovery(
                    packageName: String,
                    recreateVd: Boolean,
                    reason: String,
                ): L4RelaunchResult {
                    relaunchCalls++
                    return L4RelaunchResult(ok = true, displayId = 66, newDisplayGeneration = 1L)
                }
            },
        )

        assertEquals(0, relaunchCalls)
        assertEquals(RunOutcome.COMPLETED_WITH_FAILURES, summary.runOutcome)
        assertEquals(TaskOutcome.FAILED.name, summary.taskOutcomes.single().outcome)
    }

    // ── 3. L4 开关开启 -> APP_DIED / pond_game_restarted / network_relaunch_needed / L1-L3 熔断(含重建 VD) ──

    @Test
    fun `l4 enabled recovers STATE_APP_DIED, pond_game_restarted, and network_relaunch_needed with single in-place retry`() {
        for (scenario in listOf("app_died", "pond_game_restarted", "network_relaunch_needed")) {
            val resultDir = temp.newFolder("l4-recover-$scenario")
            val channel = AgentResultChannel(resultDir).apply { ensureReadyAndPrune() }
            val executionId = "exec-l4-$scenario"
            val posted = mutableListOf<Pair<String, String>>()
            val relaunchCalls = mutableListOf<Triple<String, Boolean, String>>()
            val taskName = if (scenario == "network_relaunch_needed") "PetitCoastalFishing" else "PetitSixPondFishing"
            var businessRuns = 0

            val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
                var nextId = 1L
                every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                    val entry = secondArg<String>()
                    val overrides = thirdArg<String>()
                    posted += entry to overrides
                    when (entry) {
                        SharedTaskQueueExecutor.WORLD_PROBE_ENTRY -> {
                            writeReceipt(
                                resultDir,
                                AgentTaskResultWire(
                                    executionId = executionId,
                                    taskInstanceId = "$executionId:l4_start_game:0:r1",
                                    taskAttempt = 1,
                                    displayGeneration = 1L,
                                    action = entry,
                                    success = true,
                                    worldReady = true,
                                    hudConfirmed = true,
                                ),
                            )
                        }

                        taskName -> {
                            businessRuns++
                            if (businessRuns == 1) {
                                writeReceipt(
                                    resultDir,
                                    AgentTaskResultWire(
                                        executionId = executionId,
                                        taskInstanceId = "inst-task",
                                        taskAttempt = 1,
                                        displayGeneration = 1L,
                                        action = entry,
                                        success = false,
                                        errorCode = if (scenario == "app_died") "FRAMEWORK_TASK_FAILED" else scenario,
                                        detail = scenario,
                                    ),
                                )
                            } else {
                                writeReceipt(
                                    resultDir,
                                    AgentTaskResultWire(
                                        executionId = executionId,
                                        taskInstanceId = "inst-task",
                                        taskAttempt = 2,
                                        displayGeneration = 1L,
                                        action = entry,
                                        success = true,
                                    ),
                                )
                            }
                        }
                    }
                    nextId++
                }
                every { MaaTaskerWait(dummyTasker, any()) } answers {
                    if (posted.last().first == taskName && businessRuns == 1) MaaStatus.FAILED else MaaStatus.SUCCEEDED
                }
                every { MaaTaskerStopping(dummyTasker) } returns 0
            }

            val summary = SharedTaskQueueExecutor.execute(
                lib = lib,
                initialTasker = dummyTasker,
                tasks = listOf(businessItem(taskName, "inst-task")),
                resilienceConfig = QueueResilienceConfig(continueOnFailure = true, maxConsecutiveFailures = 1),
                coordinator = readyCoordinator(executionId),
                resultChannel = channel,
                hasAgents = true,
                receiptWaitMs = 50L,
                recoveryPolicy = AppRecoveryPolicyConfig(autoRelaunchEnabled = true, autoRelaunchMaxAttempts = 1),
                hooks = object : SharedTaskQueueHooks {
                    override fun resolveDisplayGeneration(): Long = 1L
                    override fun resolveTargetPackage(item: SharedTaskQueueItem): String = targetPkg
                    override fun nowElapsedMs(): Long = 200_000L
                    override fun captureRecoveryRuntimeSnapshot(item: SharedTaskQueueItem) = RecoveryRuntimeSnapshot(
                        displayId = 66,
                        watchdogAppDied = scenario == "app_died",
                    )

                    override fun relaunchTargetAppForRecovery(
                        packageName: String,
                        recreateVd: Boolean,
                        reason: String,
                    ): L4RelaunchResult {
                        relaunchCalls += Triple(packageName, recreateVd, reason)
                        return L4RelaunchResult(
                            ok = true,
                            recreatedVd = false,
                            displayId = 66,
                            prevDisplayGeneration = 1L,
                            newDisplayGeneration = 1L,
                            firstFrameMs = 420L,
                        )
                    }
                },
            )

            assertEquals("$scenario should relaunch exactly once", 1, relaunchCalls.size)
            assertEquals(targetPkg, relaunchCalls.single().first)
            assertFalse("$scenario same-VD relaunch should pass recreateVd=false", relaunchCalls.single().second)
            assertEquals(listOf(taskName, "PetitStartGame", taskName), posted.map { it.first })
            assertEquals(SharedTaskQueueExecutor.RELAUNCH_START_GAME_OVERRIDE_JSON, posted[1].second)
            assertEquals(RunOutcome.COMPLETED, summary.runOutcome)
            assertEquals(1, summary.taskOutcomes.size)
            assertEquals(TaskOutcome.SUCCEEDED.name, summary.taskOutcomes.single().outcome)
            assertEquals(2, summary.taskOutcomes.single().taskAttempt)
            assertEquals("true", summary.taskOutcomes.single().evidence["l4Recovered"])
        }
    }

    @Test
    fun `l4 enabled with L1-L3 circuit break and needsVirtualDisplayRecreate recreates VD and adopts new generation via MaaRunner`() {
        val resultDir = temp.newFolder("l4-recreate-vd")
        val channel = AgentResultChannel(resultDir).apply { ensureReadyAndPrune() }
        val executionId = "exec-l4-vd-recreate"
        val currentGen = AtomicLong(1L)
        val currentVdId = AtomicInteger(66)
        val relaunchRequests = mutableListOf<Triple<String, Boolean, String>>()
        var coastalAttempts = 0

        val runner = MaaRunner(
            agentHost = mockk(relaxed = true),
            currentDisplayGeneration = { currentGen.get() },
            isAppStrictlyOnVirtualDisplay = { false },
            getInputRecoveryDiagnosticsJson = {
                """{"l1ToL3CircuitBroken":true,"needsVirtualDisplayRecreate":true,"consecutiveDirectFailures":6,"inColdStartWindow":false}"""
            },
            relaunchTargetAppForRecovery = { pkg, recreateVd, reason ->
                relaunchRequests += Triple(pkg, recreateVd, reason)
                currentGen.set(2L)
                currentVdId.set(77)
                """{"ok":true,"recreatedVd":true,"displayId":77,"prevDisplayGeneration":1,"newDisplayGeneration":2,"firstFrameMs":510,"errorCode":"","detail":""}"""
            },
            watchdogStateProvider = { AppWatchdog.STATE_WATCHING },
            activeBackgroundDisplayId = { currentVdId.get() },
            nowElapsedMs = { 500_000L },
        )

        val payload = RunPlanPayload(
            resourcePaths = listOf("./resource"),
            screenWidth = 1280,
            screenHeight = 720,
            displayMode = DisplayMode.BACKGROUND,
            executionId = executionId,
            displayGeneration = 1L,
            strictDisplayVerification = true,
            autoRelaunchEnabled = true,
            autoRelaunchMaxAttempts = 1,
            skipStartAppWhenInWorld = true,
            piEnv = mapOf(PetitAgentEnv.KEY_GAME_PACKAGE to targetPkg),
            tasks = listOf(
                RuntimeTaskPayload("PetitCoastalFishing", "PetitCoastalFishing", emptyList(), "inst-coastal", 1, requiresWorldReady = false),
                RuntimeTaskPayload("PetitClaimMail", "PetitClaimMail", emptyList(), "inst-mail", 1, requiresWorldReady = true),
            ),
        )

        val posted = mutableListOf<String>()
        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            var nextId = 1L
            every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                val entry = secondArg<String>()
                posted += entry
                when (entry) {
                    "PetitCoastalFishing" -> {
                        coastalAttempts++
                        if (coastalAttempts == 1) {
                            writeReceipt(
                                resultDir,
                                AgentTaskResultWire(
                                    executionId = executionId,
                                    taskInstanceId = "inst-coastal",
                                    taskAttempt = 1,
                                    displayGeneration = 1L,
                                    success = false,
                                    errorCode = RunErrorCode.FRAMEWORK_TASK_FAILED,
                                ),
                            )
                        } else {
                            writeReceipt(
                                resultDir,
                                AgentTaskResultWire(
                                    executionId = executionId,
                                    taskInstanceId = "inst-coastal",
                                    taskAttempt = 2,
                                    displayGeneration = 2L,
                                    success = true,
                                ),
                            )
                        }
                    }

                    "PetitStartGame" -> {
                        writeReceipt(
                            resultDir,
                            AgentTaskResultWire(
                                executionId = executionId,
                                taskInstanceId = "$executionId:l4_start_game:0:r1",
                                taskAttempt = 1,
                                displayGeneration = 2L,
                                success = true,
                                worldReady = true,
                                hudConfirmed = true,
                            ),
                        )
                    }

                    "PetitClaimMail" -> {
                        writeReceipt(
                            resultDir,
                            AgentTaskResultWire(
                                executionId = executionId,
                                taskInstanceId = "inst-mail",
                                taskAttempt = 1,
                                displayGeneration = 2L,
                                success = true,
                            ),
                        )
                    }
                }
                nextId++
            }
            every { MaaTaskerWait(dummyTasker, any()) } answers {
                if (posted.last() == "PetitCoastalFishing" && coastalAttempts == 1) {
                    MaaStatus.FAILED
                } else {
                    MaaStatus.SUCCEEDED
                }
            }
            every { MaaTaskerStopping(dummyTasker) } returns 0
        }

        val coordinator = readyCoordinator(executionId)
        val summary = runner.executeTaskQueue(
            lib = lib,
            currentTasker = dummyTasker,
            payload = payload,
            coordinator = coordinator,
            resultChannel = channel,
            hasAgents = true,
            receiptWaitMs = 50L,
        )

        assertEquals(1, relaunchRequests.size)
        assertTrue("recreateVd must be true when needsVirtualDisplayRecreate=true", relaunchRequests.single().second)
        assertEquals(2L, coordinator.currentFrozenDisplayGeneration)
        assertEquals(
            listOf("PetitCoastalFishing", "PetitStartGame", "PetitCoastalFishing", "PetitClaimMail"),
            posted,
        )
        assertEquals(RunOutcome.COMPLETED, summary.runOutcome)
        assertEquals(2, summary.taskOutcomes.size)
        assertEquals(TaskOutcome.SUCCEEDED.name, summary.taskOutcomes[0].outcome)
        assertEquals("true", summary.taskOutcomes[0].evidence["l4RecreatedVd"])
        assertEquals("2", summary.taskOutcomes[0].evidence["l4NewDisplayGeneration"])
        assertEquals(TaskOutcome.SUCCEEDED.name, summary.taskOutcomes[1].outcome)
    }

    // ── 4. 严禁重启护栏：不可重入、SECURITY_EXCEPTION、用户取消、敏感页、主屏、冷启动窗、预算与冷却 ──

    @Test
    fun `l4 hard guardrails block non-reentrant tasks, security exception, user cancel, sensitive screen, primary display, and cold start`() {
        data class GuardCase(
            val label: String,
            val taskName: String,
            val receipt: AgentTaskResultWire?,
            val snapshot: RecoveryRuntimeSnapshot,
            val userCancelled: Boolean = false,
        )

        val cases = listOf(
            GuardCase(
                label = "non-reentrant-cooking",
                taskName = "PetitAutoCooking",
                receipt = null,
                snapshot = RecoveryRuntimeSnapshot(displayId = 66, watchdogAppDied = true),
            ),
            GuardCase(
                label = "non-reentrant-glen-sell",
                taskName = "PetitGlenSell",
                receipt = null,
                snapshot = RecoveryRuntimeSnapshot(displayId = 66, watchdogAppDied = true),
            ),
            GuardCase(
                label = "security-exception-diag",
                taskName = "PetitSixPondFishing",
                receipt = null,
                snapshot = RecoveryRuntimeSnapshot(
                    displayId = 66,
                    watchdogAppDied = true,
                    diagnostics = InputRecoveryDiagnosticsSnapshot(
                        l1ToL3CircuitBroken = true,
                        lastDirectFailureSecurityException = true,
                    ),
                ),
            ),
            GuardCase(
                label = "user-cancelled",
                taskName = "PetitSixPondFishing",
                receipt = null,
                snapshot = RecoveryRuntimeSnapshot(displayId = 66, watchdogAppDied = true, userCancelled = true),
                userCancelled = true,
            ),
            GuardCase(
                label = "sensitive-manual-login-guard",
                taskName = "PetitSixPondFishing",
                receipt = AgentTaskResultWire(
                    executionId = "exec-sensitive-manual-login-guard",
                    taskInstanceId = "inst-0",
                    taskAttempt = 1,
                    displayGeneration = 1L,
                    success = false,
                    lastStage = "ManualLoginGuard",
                    detail = "ManualLoginGuard",
                ),
                snapshot = RecoveryRuntimeSnapshot(displayId = 66, watchdogAppDied = true),
            ),
            GuardCase(
                label = "primary-display-zero",
                taskName = "PetitSixPondFishing",
                receipt = null,
                snapshot = RecoveryRuntimeSnapshot(displayId = 0, watchdogAppDied = true),
            ),
            GuardCase(
                label = "cold-start-window",
                taskName = "PetitSixPondFishing",
                receipt = null,
                snapshot = RecoveryRuntimeSnapshot(
                    displayId = 66,
                    watchdogAppDied = true,
                    inColdStartWindow = true,
                ),
            ),
        )

        for (c in cases) {
            val resultDir = temp.newFolder("guard-${c.label}")
            val channel = AgentResultChannel(resultDir).apply { ensureReadyAndPrune() }
            val executionId = "exec-${c.label}"
            var relaunchCalls = 0
            val coordinator = readyCoordinator(executionId)
            val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
                var id = 1L
                every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                    c.receipt?.let { writeReceipt(resultDir, it) }
                    id++
                }
                every { MaaTaskerWait(dummyTasker, any()) } answers {
                    if (c.userCancelled) {
                        coordinator.markUserStopRequested()
                        MaaStatus.CANCELLED
                    } else {
                        MaaStatus.FAILED
                    }
                }
                every { MaaTaskerStopping(dummyTasker) } returns 0
            }

            SharedTaskQueueExecutor.execute(
                lib = lib,
                initialTasker = dummyTasker,
                tasks = listOf(businessItem(c.taskName, "inst-0")),
                resilienceConfig = QueueResilienceConfig(),
                coordinator = coordinator,
                resultChannel = channel,
                hasAgents = c.receipt != null,
                receiptWaitMs = 50L,
                recoveryPolicy = AppRecoveryPolicyConfig(autoRelaunchEnabled = true, autoRelaunchMaxAttempts = 2),
                hooks = object : SharedTaskQueueHooks {
                    override fun resolveDisplayGeneration(): Long = 1L
                    override fun resolveTargetPackage(item: SharedTaskQueueItem): String = targetPkg
                    override fun nowElapsedMs(): Long = 300_000L
                    override fun captureRecoveryRuntimeSnapshot(item: SharedTaskQueueItem) = c.snapshot
                    override fun relaunchTargetAppForRecovery(
                        packageName: String,
                        recreateVd: Boolean,
                        reason: String,
                    ): L4RelaunchResult {
                        relaunchCalls++
                        return L4RelaunchResult(ok = true, displayId = 66, newDisplayGeneration = 1L)
                    }
                },
            )
            assertEquals("Guard case '${c.label}' must NEVER relaunch", 0, relaunchCalls)
        }
    }

    @Test
    fun `l4 enforces budget limit and 90s cooldown across tasks in one run`() {
        val resultDir = temp.newFolder("l4-budget-cooldown")
        val channel = AgentResultChannel(resultDir).apply { ensureReadyAndPrune() }
        val executionId = "exec-l4-budget"
        val clock = AtomicLong(100_000L)
        var relaunchCalls = 0
        val attemptCounts = mutableMapOf<String, Int>()
        var lastPostedEntry = ""

        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            var nextId = 1L
            every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                val entry = secondArg<String>()
                lastPostedEntry = entry
                if (entry == SharedTaskQueueExecutor.WORLD_PROBE_ENTRY) {
                    val idx = when (relaunchCalls) {
                        1 -> 0
                        else -> 2
                    }
                    writeReceipt(
                        resultDir,
                        AgentTaskResultWire(
                            executionId = executionId,
                            taskInstanceId = "$executionId:l4_start_game:$idx:r$relaunchCalls",
                            taskAttempt = 1,
                            displayGeneration = 1L,
                            success = true,
                            worldReady = true,
                            hudConfirmed = true,
                        ),
                    )
                } else {
                    val count = (attemptCounts[entry] ?: 0) + 1
                    attemptCounts[entry] = count
                    val instId = "inst-$entry"
                    val ok = count >= 2
                    writeReceipt(
                        resultDir,
                        AgentTaskResultWire(
                            executionId = executionId,
                            taskInstanceId = instId,
                            taskAttempt = count,
                            displayGeneration = 1L,
                            success = ok,
                            errorCode = if (ok) null else "pond_game_restarted",
                            detail = if (ok) null else "pond_game_restarted",
                        ),
                    )
                }
                nextId++
            }
            every { MaaTaskerWait(dummyTasker, any()) } answers {
                when {
                    lastPostedEntry == SharedTaskQueueExecutor.WORLD_PROBE_ENTRY -> MaaStatus.SUCCEEDED
                    (attemptCounts[lastPostedEntry] ?: 0) >= 2 -> MaaStatus.SUCCEEDED
                    else -> MaaStatus.FAILED
                }
            }
            every { MaaTaskerStopping(dummyTasker) } returns 0
        }

        // 任务 0 在 t=100s 触发第 1 次重启并成功；
        // 任务 1 在 t=130s（冷却期内，仅隔 30s < 90s）失败 -> 被冷却拦截，不重启（因 continueOnFailure 跳过）；
        // 任务 2 在 t=200s（已满 100s > 90s）失败 -> 触发第 2 次重启并成功（用尽 2/2 预算）；
        // 任务 3 在 t=400s 失败 -> 预算耗尽，不再重启。
        val tasks = listOf(
            businessItem("PetitSixPondFishing", "inst-PetitSixPondFishing"),
            businessItem("PetitCoastalFishing", "inst-PetitCoastalFishing"),
            businessItem("PetitRiverFishing", "inst-PetitRiverFishing"),
            businessItem("PetitFixedFishing", "inst-PetitFixedFishing"),
        )
        val taskTimes = mapOf(
            "PetitSixPondFishing" to 100_000L,
            "PetitCoastalFishing" to 130_000L,
            "PetitRiverFishing" to 200_000L,
            "PetitFixedFishing" to 400_000L,
        )

        val summary = SharedTaskQueueExecutor.execute(
            lib = lib,
            initialTasker = dummyTasker,
            tasks = tasks,
            resilienceConfig = QueueResilienceConfig(continueOnFailure = true, maxConsecutiveFailures = 5),
            coordinator = readyCoordinator(executionId),
            resultChannel = channel,
            hasAgents = true,
            receiptWaitMs = 50L,
            recoveryPolicy = AppRecoveryPolicyConfig(autoRelaunchEnabled = true, autoRelaunchMaxAttempts = 2),
            hooks = object : SharedTaskQueueHooks {
                override fun resolveDisplayGeneration(): Long = 1L
                override fun resolveTargetPackage(item: SharedTaskQueueItem): String = targetPkg
                override fun onTaskStarting(spec: DispatchTaskSpec, item: SharedTaskQueueItem, totalTasks: Int) {
                    clock.set(taskTimes[spec.taskName] ?: clock.get())
                }

                override fun nowElapsedMs(): Long = clock.get()
                override fun captureRecoveryRuntimeSnapshot(item: SharedTaskQueueItem) = RecoveryRuntimeSnapshot(
                    displayId = 66,
                    watchdogAppDied = false,
                )

                override fun relaunchTargetAppForRecovery(
                    packageName: String,
                    recreateVd: Boolean,
                    reason: String,
                ): L4RelaunchResult {
                    relaunchCalls++
                    return L4RelaunchResult(ok = true, displayId = 66, newDisplayGeneration = 1L)
                }
            },
        )

        assertEquals("Budget=2 with 90s cooldown must allow exactly 2 relaunches", 2, relaunchCalls)
        assertEquals(4, summary.taskOutcomes.size)
        assertEquals(TaskOutcome.SUCCEEDED.name, summary.taskOutcomes[0].outcome)
        assertEquals(TaskOutcome.FAILED.name, summary.taskOutcomes[1].outcome)
        assertEquals(TaskOutcome.SUCCEEDED.name, summary.taskOutcomes[2].outcome)
        assertEquals(TaskOutcome.FAILED.name, summary.taskOutcomes[3].outcome)
    }

    // ── 5. 重启后进服失败或遇敏感页 -> 立即止损停队列，绝不二次连杀 ──

    @Test
    fun `l4 stops queue immediately when PetitStartGame fails or hits sensitive screen without second relaunch`() {
        for (hitSensitive in listOf(false, true)) {
            val label = if (hitSensitive) "sensitive" else "timeout"
            val resultDir = temp.newFolder("l4-stoploss-$label")
            val channel = AgentResultChannel(resultDir).apply { ensureReadyAndPrune() }
            val executionId = "exec-stoploss-$label"
            var relaunchCalls = 0
            val posted = mutableListOf<String>()

            val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
                var id = 1L
                every { MaaTaskerPostTask(any(), any(), any()) } answers {
                    val entry = secondArg<String>()
                    posted += entry
                    if (entry == SharedTaskQueueExecutor.WORLD_PROBE_ENTRY) {
                        writeReceipt(
                            resultDir,
                            AgentTaskResultWire(
                                executionId = executionId,
                                taskInstanceId = "$executionId:l4_start_game:0:r1",
                                taskAttempt = 1,
                                displayGeneration = 1L,
                                success = false,
                                worldReady = false,
                                errorCode = if (hitSensitive) "MANUAL_LOGIN_GUARD" else RunErrorCode.WORLD_HUD_TIMEOUT,
                                lastStage = if (hitSensitive) "ManualLoginGuard" else "wait_hud",
                                detail = if (hitSensitive) "ManualLoginGuard" else "hud_timeout_180s",
                            ),
                        )
                    }
                    id++
                }
                every { MaaTaskerWait(any(), any()) } returns MaaStatus.FAILED
                every { MaaTaskerStopping(any()) } returns 0
            }

            val summary = SharedTaskQueueExecutor.execute(
                lib = lib,
                initialTasker = dummyTasker,
                tasks = listOf(
                    businessItem("PetitSixPondFishing", "inst-pond"),
                    businessItem("PetitClaimMail", "inst-mail", requiresWorldReady = true),
                ),
                resilienceConfig = QueueResilienceConfig(continueOnFailure = true, maxConsecutiveFailures = 5),
                coordinator = readyCoordinator(executionId),
                resultChannel = channel,
                hasAgents = true,
                receiptWaitMs = 50L,
                recoveryPolicy = AppRecoveryPolicyConfig(autoRelaunchEnabled = true, autoRelaunchMaxAttempts = 2),
                hooks = object : SharedTaskQueueHooks {
                    override fun resolveDisplayGeneration(): Long = 1L
                    override fun resolveTargetPackage(item: SharedTaskQueueItem): String = targetPkg
                    override fun nowElapsedMs(): Long = 200_000L
                    override fun captureRecoveryRuntimeSnapshot(item: SharedTaskQueueItem) = RecoveryRuntimeSnapshot(
                        displayId = 66,
                        watchdogAppDied = true,
                    )

                    override fun relaunchTargetAppForRecovery(
                        packageName: String,
                        recreateVd: Boolean,
                        reason: String,
                    ): L4RelaunchResult {
                        relaunchCalls++
                        return L4RelaunchResult(ok = true, displayId = 66, newDisplayGeneration = 1L)
                    }

                    override fun prepareTaskerAfterL4Relaunch(
                        currentTasker: Pointer,
                        relaunchResult: L4RelaunchResult,
                    ): Pointer = refreshedTasker
                },
            )

            assertEquals("$label must NOT trigger a second relaunch", 1, relaunchCalls)
            assertEquals(listOf("PetitSixPondFishing", "PetitStartGame"), posted)
            assertEquals(RunOutcome.COMPLETED_WITH_FAILURES, summary.runOutcome)
            assertEquals(1, summary.taskOutcomes.size)
            assertEquals(TaskOutcome.FAILED.name, summary.taskOutcomes.single().outcome)
            assertEquals("false", summary.taskOutcomes.single().evidence["l4StartGameOk"])
            assertEquals(hitSensitive.toString(), summary.taskOutcomes.single().evidence["l4StartGameSensitive"])
        }
    }

    // ── 6. P2-2: VD 重建强制重建原生 Controller/Tasker（含复用同 displayId 与重建失败收口） ──

    @Test
    fun `l4 recreatedVd with identical displayId forces MaaRunner controller and tasker rebuild and switches active tasker`() {
        val resultDir = temp.newFolder("l4-recreate-same-display-id")
        val channel = AgentResultChannel(resultDir).apply { ensureReadyAndPrune() }
        val executionId = "exec-l4-same-vd-id"
        val currentGen = AtomicLong(1L)
        val dummyRes = Pointer.createConstant(0x5301L)
        val oldCtrl = Pointer.createConstant(0x5302L)
        val newCtrl = Pointer.createConstant(0x5303L)
        val oldTasker = Pointer.createConstant(0x5304L)
        val newTasker = Pointer.createConstant(0x5305L)
        var coastalAttempts = 0

        val runner = MaaRunner(
            agentHost = mockk(relaxed = true),
            currentDisplayGeneration = { currentGen.get() },
            isAppStrictlyOnVirtualDisplay = { false },
            getInputRecoveryDiagnosticsJson = {
                """{"l1ToL3CircuitBroken":true,"needsVirtualDisplayRecreate":true,"consecutiveDirectFailures":6,"inColdStartWindow":false}"""
            },
            relaunchTargetAppForRecovery = { _, recreateVd, _ ->
                assertTrue("must request VD recreate", recreateVd)
                currentGen.set(2L)
                // 刻意让重建后的 displayId 与旧值 66 完全相同，验证 forceRebuild=true 仍强制重建句柄
                """{"ok":true,"recreatedVd":true,"displayId":66,"prevDisplayGeneration":1,"newDisplayGeneration":2,"firstFrameMs":430,"errorCode":"","detail":""}"""
            },
            watchdogStateProvider = { AppWatchdog.STATE_WATCHING },
            activeBackgroundDisplayId = { 66 },
            nowElapsedMs = { 500_000L },
        )
        runner.attachNativeHandlesForTest(
            res = dummyRes,
            ctrl = oldCtrl,
            tsk = oldTasker,
            displayId = 66,
        )

        val payload = RunPlanPayload(
            resourcePaths = listOf("./resource"),
            screenWidth = 1280,
            screenHeight = 720,
            displayMode = DisplayMode.BACKGROUND,
            executionId = executionId,
            displayGeneration = 1L,
            strictDisplayVerification = true,
            autoRelaunchEnabled = true,
            autoRelaunchMaxAttempts = 1,
            skipStartAppWhenInWorld = true,
            piEnv = mapOf(PetitAgentEnv.KEY_GAME_PACKAGE to targetPkg),
            tasks = listOf(
                RuntimeTaskPayload("PetitCoastalFishing", "PetitCoastalFishing", emptyList(), "inst-coastal", 1, requiresWorldReady = false),
            ),
        )

        val posted = mutableListOf<Pair<Pointer, String>>()
        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            var nextId = 1L
            every { MaaControllerConnected(oldCtrl) } returns 1.toByte()
            every { MaaAndroidNativeControllerCreate(any()) } returns newCtrl
            every { MaaControllerPostConnection(newCtrl) } returns 101L
            every { MaaControllerWait(newCtrl, 101L) } returns MaaStatus.SUCCEEDED
            every { MaaTaskerCreate() } returns newTasker
            every { MaaTaskerBindResource(newTasker, dummyRes) } returns 1.toByte()
            every { MaaTaskerBindController(newTasker, newCtrl) } returns 1.toByte()
            every { MaaTaskerInited(newTasker) } returns 1.toByte()
            every { MaaTaskerRunning(any()) } returns 0.toByte()
            every { MaaTaskerStopping(any()) } returns 0.toByte()

            every { MaaTaskerPostTask(any(), any(), any()) } answers {
                val handle = firstArg<Pointer>()
                val entry = secondArg<String>()
                posted += handle to entry
                when (entry) {
                    "PetitCoastalFishing" -> {
                        coastalAttempts++
                        writeReceipt(
                            resultDir,
                            AgentTaskResultWire(
                                executionId = executionId,
                                taskInstanceId = "inst-coastal",
                                taskAttempt = coastalAttempts,
                                displayGeneration = if (coastalAttempts == 1) 1L else 2L,
                                success = coastalAttempts > 1,
                                errorCode = if (coastalAttempts == 1) RunErrorCode.FRAMEWORK_TASK_FAILED else "",
                            ),
                        )
                    }

                    "PetitStartGame" -> {
                        writeReceipt(
                            resultDir,
                            AgentTaskResultWire(
                                executionId = executionId,
                                taskInstanceId = "$executionId:l4_start_game:0:r1",
                                taskAttempt = 1,
                                displayGeneration = 2L,
                                success = true,
                                worldReady = true,
                                hudConfirmed = true,
                            ),
                        )
                    }
                }
                nextId++
            }
            every { MaaTaskerWait(any(), any()) } answers {
                if (posted.last().second == "PetitCoastalFishing" && coastalAttempts == 1) {
                    MaaStatus.FAILED
                } else {
                    MaaStatus.SUCCEEDED
                }
            }
        }

        val summary = runner.executeTaskQueue(
            lib = lib,
            currentTasker = oldTasker,
            payload = payload,
            coordinator = readyCoordinator(executionId),
            resultChannel = channel,
            hasAgents = true,
            receiptWaitMs = 50L,
        )

        verify(exactly = 1) { lib.MaaAndroidNativeControllerCreate(any()) }
        verify(exactly = 1) { lib.MaaTaskerCreate() }
        verify(exactly = 1) { lib.MaaTaskerDestroy(oldTasker) }
        verify(exactly = 1) { lib.MaaControllerDestroy(oldCtrl) }
        assertEquals(
            listOf(
                oldTasker to "PetitCoastalFishing",
                newTasker to "PetitStartGame",
                newTasker to "PetitCoastalFishing",
            ),
            posted,
        )
        assertEquals(RunOutcome.COMPLETED, summary.runOutcome)
        assertEquals(TaskOutcome.SUCCEEDED.name, summary.taskOutcomes.single().outcome)
    }

    @Test
    fun `l4 recreatedVd when controller rebuild fails settles RELAUNCH_RECOVERY_FAILED and stops remaining queue`() {
        val resultDir = temp.newFolder("l4-recreate-rebuild-fail")
        val channel = AgentResultChannel(resultDir).apply { ensureReadyAndPrune() }
        val executionId = "exec-l4-rebuild-fail"
        val currentGen = AtomicLong(1L)
        val dummyRes = Pointer.createConstant(0x5401L)
        val oldCtrl = Pointer.createConstant(0x5402L)
        val oldTasker = Pointer.createConstant(0x5403L)

        val runner = MaaRunner(
            agentHost = mockk(relaxed = true),
            currentDisplayGeneration = { currentGen.get() },
            isAppStrictlyOnVirtualDisplay = { false },
            getInputRecoveryDiagnosticsJson = {
                """{"l1ToL3CircuitBroken":true,"needsVirtualDisplayRecreate":true,"consecutiveDirectFailures":6,"inColdStartWindow":false}"""
            },
            relaunchTargetAppForRecovery = { _, _, _ ->
                currentGen.set(2L)
                """{"ok":true,"recreatedVd":true,"displayId":66,"prevDisplayGeneration":1,"newDisplayGeneration":2,"firstFrameMs":410,"errorCode":"","detail":""}"""
            },
            watchdogStateProvider = { AppWatchdog.STATE_WATCHING },
            activeBackgroundDisplayId = { 66 },
            nowElapsedMs = { 500_000L },
        )
        runner.attachNativeHandlesForTest(
            res = dummyRes,
            ctrl = oldCtrl,
            tsk = oldTasker,
            displayId = 66,
        )

        val payload = RunPlanPayload(
            resourcePaths = listOf("./resource"),
            screenWidth = 1280,
            screenHeight = 720,
            displayMode = DisplayMode.BACKGROUND,
            executionId = executionId,
            displayGeneration = 1L,
            strictDisplayVerification = true,
            continueOnFailure = true,
            maxConsecutiveFailures = 5,
            autoRelaunchEnabled = true,
            autoRelaunchMaxAttempts = 2,
            skipStartAppWhenInWorld = true,
            piEnv = mapOf(PetitAgentEnv.KEY_GAME_PACKAGE to targetPkg),
            tasks = listOf(
                RuntimeTaskPayload("PetitCoastalFishing", "PetitCoastalFishing", emptyList(), "inst-coastal", 1, requiresWorldReady = false),
                RuntimeTaskPayload("PetitClaimMail", "PetitClaimMail", emptyList(), "inst-mail", 1, requiresWorldReady = true),
            ),
        )

        val posted = mutableListOf<String>()
        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            every { MaaControllerConnected(oldCtrl) } returns 1.toByte()
            every { MaaAndroidNativeControllerCreate(any()) } returns null
            every { MaaTaskerStopping(any()) } returns 0.toByte()
            every { MaaTaskerPostTask(any(), any(), any()) } answers {
                val entry = secondArg<String>()
                posted += entry
                writeReceipt(
                    resultDir,
                    AgentTaskResultWire(
                        executionId = executionId,
                        taskInstanceId = "inst-coastal",
                        taskAttempt = 1,
                        displayGeneration = 1L,
                        success = false,
                        errorCode = RunErrorCode.FRAMEWORK_TASK_FAILED,
                    ),
                )
                1L
            }
            every { MaaTaskerWait(any(), any()) } returns MaaStatus.FAILED
        }

        val summary = runner.executeTaskQueue(
            lib = lib,
            currentTasker = oldTasker,
            payload = payload,
            coordinator = readyCoordinator(executionId),
            resultChannel = channel,
            hasAgents = true,
            receiptWaitMs = 50L,
        )

        verify(exactly = 1) { lib.MaaAndroidNativeControllerCreate(any()) }
        assertEquals(listOf("PetitCoastalFishing"), posted)
        assertEquals(RunOutcome.COMPLETED_WITH_FAILURES, summary.runOutcome)
        assertEquals(1, summary.taskOutcomes.size)
        assertEquals(TaskOutcome.FAILED.name, summary.taskOutcomes.single().outcome)
        assertEquals(RunErrorCode.RELAUNCH_RECOVERY_FAILED, summary.taskOutcomes.single().errorCode)
    }

    // ── 7. V2 新需求：任务意外失败开关、60s 稳定运行/完成重置、1..5 次多轮重启 ──

    @Test
    fun `unexpected task failure switch alone recovers reentrant task on normal failure but blocks manual cancel`() {
        // 7a. 仅开启 autoRelaunchOnUnexpectedTaskFailure（关闭 autoRelaunchEnabled）：非手动普通失败应重启并续跑成功
        run {
            val resultDir = temp.newFolder("v2-unexpected-failure-recover")
            val channel = AgentResultChannel(resultDir).apply { ensureReadyAndPrune() }
            val executionId = "exec-v2-unexpected-ok"
            val relaunchReasons = mutableListOf<String>()
            val posted = mutableListOf<String>()
            var fishAttempts = 0

            val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
                var id = 1L
                every { MaaTaskerPostTask(any(), any(), any()) } answers {
                    val entry = secondArg<String>()
                    posted += entry
                    when (entry) {
                        "PetitFixedFishing" -> {
                            fishAttempts++
                            writeReceipt(
                                resultDir,
                                AgentTaskResultWire(
                                    executionId = executionId,
                                    taskInstanceId = "inst-fixed",
                                    taskAttempt = fishAttempts,
                                    displayGeneration = 1L,
                                    success = fishAttempts > 1,
                                    errorCode = if (fishAttempts == 1) RunErrorCode.FRAMEWORK_TASK_FAILED else "",
                                ),
                            )
                        }

                        "PetitStartGame" -> {
                            writeReceipt(
                                resultDir,
                                AgentTaskResultWire(
                                    executionId = executionId,
                                    taskInstanceId = "$executionId:l4_start_game:0:r1",
                                    taskAttempt = 1,
                                    displayGeneration = 1L,
                                    success = true,
                                    worldReady = true,
                                    hudConfirmed = true,
                                ),
                            )
                        }
                    }
                    id++
                }
                every { MaaTaskerWait(any(), any()) } answers {
                    if (posted.last() == "PetitFixedFishing" && fishAttempts == 1) MaaStatus.FAILED else MaaStatus.SUCCEEDED
                }
                every { MaaTaskerStopping(any()) } returns 0
            }

            val summary = SharedTaskQueueExecutor.execute(
                lib = lib,
                initialTasker = dummyTasker,
                tasks = listOf(businessItem("PetitFixedFishing", "inst-fixed")),
                resilienceConfig = QueueResilienceConfig(),
                coordinator = readyCoordinator(executionId),
                resultChannel = channel,
                hasAgents = true,
                receiptWaitMs = 50L,
                recoveryPolicy = AppRecoveryPolicyConfig(
                    autoRelaunchEnabled = false,
                    autoRelaunchMaxAttempts = 1,
                    autoRelaunchOnUnexpectedTaskFailure = true,
                ),
                hooks = object : SharedTaskQueueHooks {
                    override fun resolveDisplayGeneration(): Long = 1L
                    override fun resolveTargetPackage(item: SharedTaskQueueItem): String = targetPkg
                    override fun nowElapsedMs(): Long = 200_000L
                    override fun captureRecoveryRuntimeSnapshot(item: SharedTaskQueueItem) = RecoveryRuntimeSnapshot(
                        displayId = 66,
                    )

                    override fun relaunchTargetAppForRecovery(
                        packageName: String,
                        recreateVd: Boolean,
                        reason: String,
                    ): L4RelaunchResult {
                        relaunchReasons += reason
                        return L4RelaunchResult(ok = true, displayId = 66, newDisplayGeneration = 1L)
                    }
                },
            )

            assertEquals(1, relaunchReasons.size)
            assertTrue("reason should mention unexpected_task_failure", relaunchReasons.single().contains("unexpected_task_failure"))
            assertEquals(listOf("PetitFixedFishing", "PetitStartGame", "PetitFixedFishing"), posted)
            assertEquals(RunOutcome.COMPLETED, summary.runOutcome)
            assertEquals(TaskOutcome.SUCCEEDED.name, summary.taskOutcomes.single().outcome)
        }

        // 7b. 同配置下用户手动取消仍绝对禁止重启
        run {
            val resultDir = temp.newFolder("v2-unexpected-failure-cancel")
            val channel = AgentResultChannel(resultDir).apply { ensureReadyAndPrune() }
            val executionId = "exec-v2-unexpected-cancel"
            var relaunchCalls = 0
            val coordinator = readyCoordinator(executionId)

            val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
                every { MaaTaskerPostTask(any(), any(), any()) } returns 1L
                every { MaaTaskerWait(any(), any()) } answers {
                    coordinator.markUserStopRequested()
                    MaaStatus.CANCELLED
                }
                every { MaaTaskerStopping(any()) } returns 0
            }

            val summary = SharedTaskQueueExecutor.execute(
                lib = lib,
                initialTasker = dummyTasker,
                tasks = listOf(businessItem("PetitFixedFishing", "inst-fixed")),
                resilienceConfig = QueueResilienceConfig(),
                coordinator = coordinator,
                resultChannel = channel,
                hasAgents = false,
                receiptWaitMs = 50L,
                recoveryPolicy = AppRecoveryPolicyConfig(
                    autoRelaunchEnabled = false,
                    autoRelaunchMaxAttempts = 3,
                    autoRelaunchOnUnexpectedTaskFailure = true,
                ),
                hooks = object : SharedTaskQueueHooks {
                    override fun resolveDisplayGeneration(): Long = 1L
                    override fun resolveTargetPackage(item: SharedTaskQueueItem): String = targetPkg
                    override fun nowElapsedMs(): Long = 200_000L
                    override fun captureRecoveryRuntimeSnapshot(item: SharedTaskQueueItem) = RecoveryRuntimeSnapshot(
                        displayId = 66,
                        userCancelled = true,
                    )

                    override fun relaunchTargetAppForRecovery(
                        packageName: String,
                        recreateVd: Boolean,
                        reason: String,
                    ): L4RelaunchResult {
                        relaunchCalls++
                        return L4RelaunchResult(ok = true, displayId = 66, newDisplayGeneration = 1L)
                    }
                },
            )

            assertEquals("manual cancel must never relaunch", 0, relaunchCalls)
            assertEquals(RunOutcome.CANCELLED, summary.runOutcome)
            assertEquals(TaskOutcome.CANCELLED.name, summary.taskOutcomes.single().outcome)
        }
    }

    @Test
    fun `resetAttemptsOnRecovery resets budget after 60s healthy run or task completion but never on immediate 10s failure`() {
        // 7c-1. 长时间运行任务：第 1 次重启后稳定运行 100s（>=60s 且超过 90s 冷却）再失败 -> 预算自动归零，第 2 次恢复并成功
        run {
            val resultDir = temp.newFolder("v2-reset-healthy-60s")
            val channel = AgentResultChannel(resultDir).apply { ensureReadyAndPrune() }
            val executionId = "exec-v2-reset-60s"
            val clockMs = AtomicLong(100_000L)
            var relaunchCalls = 0
            var startGameSeq = 0
            var pondAttempts = 0
            val posted = mutableListOf<String>()

            val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
                var id = 1L
                every { MaaTaskerPostTask(any(), any(), any()) } answers {
                    val entry = secondArg<String>()
                    posted += entry
                    when (entry) {
                        "PetitSixPondFishing" -> {
                            pondAttempts++
                            writeReceipt(
                                resultDir,
                                AgentTaskResultWire(
                                    executionId = executionId,
                                    taskInstanceId = "inst-pond",
                                    taskAttempt = pondAttempts,
                                    displayGeneration = 1L,
                                    success = pondAttempts >= 3,
                                    errorCode = if (pondAttempts < 3) RunErrorCode.FRAMEWORK_TASK_FAILED else "",
                                ),
                            )
                        }

                        "PetitStartGame" -> {
                            startGameSeq++
                            // 模拟进服耗时 10s，随后 recordRecoveryResumed 记录在 relaunch + 10s
                            clockMs.addAndGet(10_000L)
                            writeReceipt(
                                resultDir,
                                AgentTaskResultWire(
                                    executionId = executionId,
                                    taskInstanceId = "$executionId:l4_start_game:0:r$startGameSeq",
                                    taskAttempt = 1,
                                    displayGeneration = 1L,
                                    success = true,
                                    worldReady = true,
                                    hudConfirmed = true,
                                ),
                            )
                        }
                    }
                    id++
                }
                every { MaaTaskerWait(any(), any()) } answers {
                    val entry = posted.last()
                    if (entry == "PetitSixPondFishing" && pondAttempts == 2) {
                        // 第 1 次恢复后稳定运行 100s（>= 60s 健康阈值且距上次重启 110s >= 90s 冷却）再遇故障
                        clockMs.addAndGet(100_000L)
                    }
                    if (entry == "PetitSixPondFishing" && pondAttempts < 3) MaaStatus.FAILED else MaaStatus.SUCCEEDED
                }
                every { MaaTaskerStopping(any()) } returns 0
            }

            val summary = SharedTaskQueueExecutor.execute(
                lib = lib,
                initialTasker = dummyTasker,
                tasks = listOf(businessItem("PetitSixPondFishing", "inst-pond")),
                resilienceConfig = QueueResilienceConfig(),
                coordinator = readyCoordinator(executionId),
                resultChannel = channel,
                hasAgents = true,
                receiptWaitMs = 50L,
                recoveryPolicy = AppRecoveryPolicyConfig(
                    autoRelaunchEnabled = true,
                    autoRelaunchMaxAttempts = 1,
                    autoRelaunchResetAttemptsOnRecovery = true,
                ),
                hooks = object : SharedTaskQueueHooks {
                    override fun resolveDisplayGeneration(): Long = 1L
                    override fun resolveTargetPackage(item: SharedTaskQueueItem): String = targetPkg
                    override fun nowElapsedMs(): Long = clockMs.get()
                    override fun captureRecoveryRuntimeSnapshot(item: SharedTaskQueueItem) = RecoveryRuntimeSnapshot(
                        displayId = 66,
                        watchdogAppDied = true,
                    )

                    override fun relaunchTargetAppForRecovery(
                        packageName: String,
                        recreateVd: Boolean,
                        reason: String,
                    ): L4RelaunchResult {
                        relaunchCalls++
                        return L4RelaunchResult(ok = true, displayId = 66, newDisplayGeneration = 1L)
                    }
                },
            )

            assertEquals("healthy 60s run must reset attempts and allow second relaunch", 2, relaunchCalls)
            assertEquals(
                listOf("PetitSixPondFishing", "PetitStartGame", "PetitSixPondFishing", "PetitStartGame", "PetitSixPondFishing"),
                posted,
            )
            assertEquals(RunOutcome.COMPLETED, summary.runOutcome)
            assertEquals(TaskOutcome.SUCCEEDED.name, summary.taskOutcomes.single().outcome)
            assertEquals(3, summary.taskOutcomes.single().taskAttempt)
        }

        // 7c-2. 重启后 10s 内立马秒失败 -> 绝不重置次数，命中预算上限安全停机
        run {
            val resultDir = temp.newFolder("v2-no-reset-quick-fail")
            val channel = AgentResultChannel(resultDir).apply { ensureReadyAndPrune() }
            val executionId = "exec-v2-quick-fail"
            val clockMs = AtomicLong(100_000L)
            var relaunchCalls = 0
            var pondAttempts = 0
            val posted = mutableListOf<String>()

            val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
                var id = 1L
                every { MaaTaskerPostTask(any(), any(), any()) } answers {
                    val entry = secondArg<String>()
                    posted += entry
                    when (entry) {
                        "PetitSixPondFishing" -> {
                            pondAttempts++
                            writeReceipt(
                                resultDir,
                                AgentTaskResultWire(
                                    executionId = executionId,
                                    taskInstanceId = "inst-pond",
                                    taskAttempt = pondAttempts,
                                    displayGeneration = 1L,
                                    success = false,
                                    errorCode = RunErrorCode.FRAMEWORK_TASK_FAILED,
                                ),
                            )
                        }

                        "PetitStartGame" -> {
                            clockMs.addAndGet(10_000L)
                            writeReceipt(
                                resultDir,
                                AgentTaskResultWire(
                                    executionId = executionId,
                                    taskInstanceId = "$executionId:l4_start_game:0:r1",
                                    taskAttempt = 1,
                                    displayGeneration = 1L,
                                    success = true,
                                    worldReady = true,
                                    hudConfirmed = true,
                                ),
                            )
                        }
                    }
                    id++
                }
                every { MaaTaskerWait(any(), any()) } answers {
                    val entry = posted.last()
                    if (entry == "PetitSixPondFishing" && pondAttempts == 2) {
                        // 仅运行 10s 即秒失败（< 60s 健康阈值），绝不可重置次数
                        clockMs.addAndGet(10_000L)
                    }
                    if (entry == "PetitStartGame") MaaStatus.SUCCEEDED else MaaStatus.FAILED
                }
                every { MaaTaskerStopping(any()) } returns 0
            }

            val summary = SharedTaskQueueExecutor.execute(
                lib = lib,
                initialTasker = dummyTasker,
                tasks = listOf(businessItem("PetitSixPondFishing", "inst-pond")),
                resilienceConfig = QueueResilienceConfig(),
                coordinator = readyCoordinator(executionId),
                resultChannel = channel,
                hasAgents = true,
                receiptWaitMs = 50L,
                recoveryPolicy = AppRecoveryPolicyConfig(
                    autoRelaunchEnabled = true,
                    autoRelaunchMaxAttempts = 1,
                    autoRelaunchResetAttemptsOnRecovery = true,
                ),
                hooks = object : SharedTaskQueueHooks {
                    override fun resolveDisplayGeneration(): Long = 1L
                    override fun resolveTargetPackage(item: SharedTaskQueueItem): String = targetPkg
                    override fun nowElapsedMs(): Long = clockMs.get()
                    override fun captureRecoveryRuntimeSnapshot(item: SharedTaskQueueItem) = RecoveryRuntimeSnapshot(
                        displayId = 66,
                        watchdogAppDied = true,
                    )

                    override fun relaunchTargetAppForRecovery(
                        packageName: String,
                        recreateVd: Boolean,
                        reason: String,
                    ): L4RelaunchResult {
                        relaunchCalls++
                        return L4RelaunchResult(ok = true, displayId = 66, newDisplayGeneration = 1L)
                    }
                },
            )

            assertEquals("immediate failure within 10s must NOT reset attempts", 1, relaunchCalls)
            assertEquals(listOf("PetitSixPondFishing", "PetitStartGame", "PetitSixPondFishing"), posted)
            assertEquals(RunOutcome.COMPLETED_WITH_FAILURES, summary.runOutcome)
            assertEquals(TaskOutcome.FAILED.name, summary.taskOutcomes.single().outcome)
        }

        // 7c-3. 短任务恢复后顺利完成 SUCCEEDED 归零次数；下一任务在 90s 冷却后可再次获得预算恢复
        run {
            val resultDir = temp.newFolder("v2-reset-on-task-succeeded")
            val channel = AgentResultChannel(resultDir).apply { ensureReadyAndPrune() }
            val executionId = "exec-v2-reset-succeeded"
            val clockMs = AtomicLong(100_000L)
            var relaunchCalls = 0
            var pondAttempts = 0
            var mailAttempts = 0
            val posted = mutableListOf<String>()

            val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
                var id = 1L
                every { MaaTaskerPostTask(any(), any(), any()) } answers {
                    val entry = secondArg<String>()
                    posted += entry
                    when (entry) {
                        "PetitSixPondFishing" -> {
                            pondAttempts++
                            writeReceipt(
                                resultDir,
                                AgentTaskResultWire(
                                    executionId = executionId,
                                    taskInstanceId = "inst-pond",
                                    taskAttempt = pondAttempts,
                                    displayGeneration = 1L,
                                    success = pondAttempts > 1,
                                    errorCode = if (pondAttempts == 1) RunErrorCode.FRAMEWORK_TASK_FAILED else "",
                                ),
                            )
                        }

                        "PetitClaimMail" -> {
                            mailAttempts++
                            if (mailAttempts == 1) {
                                // 下一任务超过 90s 冷却后再遇故障
                                clockMs.addAndGet(100_000L)
                            }
                            writeReceipt(
                                resultDir,
                                AgentTaskResultWire(
                                    executionId = executionId,
                                    taskInstanceId = "inst-mail",
                                    taskAttempt = mailAttempts,
                                    displayGeneration = 1L,
                                    success = mailAttempts > 1,
                                    errorCode = if (mailAttempts == 1) RunErrorCode.FRAMEWORK_TASK_FAILED else "",
                                ),
                            )
                        }

                        "PetitStartGame" -> {
                            val seq = relaunchCalls
                            val specIdx = if (seq == 1) 0 else 1
                            writeReceipt(
                                resultDir,
                                AgentTaskResultWire(
                                    executionId = executionId,
                                    taskInstanceId = "$executionId:l4_start_game:$specIdx:r$seq",
                                    taskAttempt = 1,
                                    displayGeneration = 1L,
                                    success = true,
                                    worldReady = true,
                                    hudConfirmed = true,
                                ),
                            )
                        }
                    }
                    id++
                }
                every { MaaTaskerWait(any(), any()) } answers {
                    val entry = posted.last()
                    val failed = (entry == "PetitSixPondFishing" && pondAttempts == 1) ||
                        (entry == "PetitClaimMail" && mailAttempts == 1)
                    if (failed) MaaStatus.FAILED else MaaStatus.SUCCEEDED
                }
                every { MaaTaskerStopping(any()) } returns 0
            }

            val summary = SharedTaskQueueExecutor.execute(
                lib = lib,
                initialTasker = dummyTasker,
                tasks = listOf(
                    businessItem("PetitSixPondFishing", "inst-pond"),
                    businessItem("PetitClaimMail", "inst-mail"),
                ),
                resilienceConfig = QueueResilienceConfig(),
                coordinator = readyCoordinator(executionId),
                resultChannel = channel,
                hasAgents = true,
                receiptWaitMs = 50L,
                recoveryPolicy = AppRecoveryPolicyConfig(
                    autoRelaunchEnabled = true,
                    autoRelaunchMaxAttempts = 1,
                    autoRelaunchResetAttemptsOnRecovery = true,
                ),
                hooks = object : SharedTaskQueueHooks {
                    override fun resolveDisplayGeneration(): Long = 1L
                    override fun resolveTargetPackage(item: SharedTaskQueueItem): String = targetPkg
                    override fun nowElapsedMs(): Long = clockMs.get()
                    override fun captureRecoveryRuntimeSnapshot(item: SharedTaskQueueItem) = RecoveryRuntimeSnapshot(
                        displayId = 66,
                        watchdogAppDied = true,
                    )

                    override fun relaunchTargetAppForRecovery(
                        packageName: String,
                        recreateVd: Boolean,
                        reason: String,
                    ): L4RelaunchResult {
                        relaunchCalls++
                        return L4RelaunchResult(ok = true, displayId = 66, newDisplayGeneration = 1L)
                    }
                },
            )

            assertEquals("task completion must reset budget for subsequent tasks after cooldown", 2, relaunchCalls)
            assertEquals(RunOutcome.COMPLETED, summary.runOutcome)
            assertEquals(2, summary.taskOutcomes.size)
            assertTrue(summary.taskOutcomes.all { it.outcome == TaskOutcome.SUCCEEDED.name })
        }
    }

    @Test
    fun `maxAttempts 3 allows three spaced relaunches and blocks fourth by budget`() {
        val resultDir = temp.newFolder("v2-max-attempts-3")
        val channel = AgentResultChannel(resultDir).apply { ensureReadyAndPrune() }
        val executionId = "exec-v2-max3"
        val clockMs = AtomicLong(100_000L)
        var relaunchCalls = 0
        var startGameSeq = 0
        var fishAttempts = 0
        val posted = mutableListOf<String>()

        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            var id = 1L
            every { MaaTaskerPostTask(any(), any(), any()) } answers {
                val entry = secondArg<String>()
                posted += entry
                when (entry) {
                    "PetitCoastalFishing" -> {
                        fishAttempts++
                        writeReceipt(
                            resultDir,
                            AgentTaskResultWire(
                                executionId = executionId,
                                taskInstanceId = "inst-coastal",
                                taskAttempt = fishAttempts,
                                displayGeneration = 1L,
                                success = false,
                                errorCode = RunErrorCode.FRAMEWORK_TASK_FAILED,
                            ),
                        )
                    }

                    "PetitStartGame" -> {
                        startGameSeq++
                        writeReceipt(
                            resultDir,
                            AgentTaskResultWire(
                                executionId = executionId,
                                taskInstanceId = "$executionId:l4_start_game:0:r$startGameSeq",
                                taskAttempt = 1,
                                displayGeneration = 1L,
                                success = true,
                                worldReady = true,
                                hudConfirmed = true,
                            ),
                        )
                    }
                }
                id++
            }
            every { MaaTaskerWait(any(), any()) } answers {
                val entry = posted.last()
                if (entry == "PetitCoastalFishing" && fishAttempts > 1) {
                    // 每次间隔 100s（超过 90s 冷却）以测试纯次数上限 3
                    clockMs.addAndGet(100_000L)
                }
                if (entry == "PetitStartGame") MaaStatus.SUCCEEDED else MaaStatus.FAILED
            }
            every { MaaTaskerStopping(any()) } returns 0
        }

        val summary = SharedTaskQueueExecutor.execute(
            lib = lib,
            initialTasker = dummyTasker,
            tasks = listOf(businessItem("PetitCoastalFishing", "inst-coastal")),
            resilienceConfig = QueueResilienceConfig(),
            coordinator = readyCoordinator(executionId),
            resultChannel = channel,
            hasAgents = true,
            receiptWaitMs = 50L,
            recoveryPolicy = AppRecoveryPolicyConfig(
                autoRelaunchEnabled = true,
                autoRelaunchMaxAttempts = 3,
                autoRelaunchResetAttemptsOnRecovery = false,
            ),
            hooks = object : SharedTaskQueueHooks {
                override fun resolveDisplayGeneration(): Long = 1L
                override fun resolveTargetPackage(item: SharedTaskQueueItem): String = targetPkg
                override fun nowElapsedMs(): Long = clockMs.get()
                override fun captureRecoveryRuntimeSnapshot(item: SharedTaskQueueItem) = RecoveryRuntimeSnapshot(
                    displayId = 66,
                    watchdogAppDied = true,
                )

                override fun relaunchTargetAppForRecovery(
                    packageName: String,
                    recreateVd: Boolean,
                    reason: String,
                ): L4RelaunchResult {
                    relaunchCalls++
                    return L4RelaunchResult(ok = true, displayId = 66, newDisplayGeneration = 1L)
                }
            },
        )

        assertEquals("maxAttempts=3 must allow exactly 3 relaunches", 3, relaunchCalls)
        assertEquals(4, fishAttempts)
        assertEquals(RunOutcome.COMPLETED_WITH_FAILURES, summary.runOutcome)
        assertEquals(TaskOutcome.FAILED.name, summary.taskOutcomes.single().outcome)
        assertEquals(4, summary.taskOutcomes.single().taskAttempt)
    }

    @Test
    fun `world provider L4 recovery does not reset budget before subsequent business task runs 60s`() {
        val resultDir = temp.newFolder("v2-world-provider-no-early-reset")
        val channel = AgentResultChannel(resultDir).apply { ensureReadyAndPrune() }
        val executionId = "exec-v2-world-no-early-reset"
        val clockMs = AtomicLong(100_000L)
        var relaunchCalls = 0
        val posted = mutableListOf<String>()

        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            var id = 1L
            every { MaaTaskerPostTask(any(), any(), any()) } answers {
                val entry = secondArg<String>()
                posted += entry
                when (entry) {
                    "PetitStartApp" -> {
                        writeReceipt(
                            resultDir,
                            AgentTaskResultWire(
                                executionId = executionId,
                                taskInstanceId = "inst-start",
                                taskAttempt = 1,
                                displayGeneration = 1L,
                                success = false,
                                worldReady = false,
                                errorCode = RunErrorCode.WORLD_HUD_TIMEOUT,
                            ),
                        )
                    }

                    "PetitStartGame" -> {
                        // 模拟慢进服耗时 100s（已跨过 90s 冷却窗），主世界就绪时 recordRecoveryResumed 记录在 200_000L
                        clockMs.addAndGet(100_000L)
                        writeReceipt(
                            resultDir,
                            AgentTaskResultWire(
                                executionId = executionId,
                                taskInstanceId = "$executionId:l4_start_game:0:r1",
                                taskAttempt = 1,
                                displayGeneration = 1L,
                                success = true,
                                worldReady = true,
                                hudConfirmed = true,
                            ),
                        )
                    }

                    "PetitSixPondFishing" -> {
                        writeReceipt(
                            resultDir,
                            AgentTaskResultWire(
                                executionId = executionId,
                                taskInstanceId = "inst-pond",
                                taskAttempt = 1,
                                displayGeneration = 1L,
                                success = false,
                                errorCode = RunErrorCode.FRAMEWORK_TASK_FAILED,
                            ),
                        )
                    }
                }
                id++
            }
            every { MaaTaskerWait(any(), any()) } answers {
                val entry = posted.last()
                if (entry == "PetitSixPondFishing") {
                    // 进服后紧接的业务任务仅跑 10s 即秒崩（< 60s 健康阈值，尽管距重启已过 110s > 90s 冷却）
                    clockMs.addAndGet(10_000L)
                }
                if (entry == "PetitStartGame") MaaStatus.SUCCEEDED else MaaStatus.FAILED
            }
            every { MaaTaskerStopping(any()) } returns 0
        }

        val coordinator = RunDispatchCoordinator(
            executionId = executionId,
            frozenDisplayGeneration = 1L,
            strictDisplayGeneration = true,
        )
        val summary = SharedTaskQueueExecutor.execute(
            lib = lib,
            initialTasker = dummyTasker,
            tasks = listOf(
                startAppItem("inst-start"),
                businessItem("PetitSixPondFishing", "inst-pond", requiresWorldReady = true),
            ),
            resilienceConfig = QueueResilienceConfig(),
            coordinator = coordinator,
            resultChannel = channel,
            hasAgents = true,
            receiptWaitMs = 50L,
            recoveryPolicy = AppRecoveryPolicyConfig(
                autoRelaunchEnabled = true,
                autoRelaunchMaxAttempts = 1,
                autoRelaunchResetAttemptsOnRecovery = true,
                skipStartAppWhenInWorld = false,
            ),
            hooks = object : SharedTaskQueueHooks {
                override fun resolveDisplayGeneration(): Long = 1L
                override fun resolveTargetPackage(item: SharedTaskQueueItem): String = targetPkg
                override fun nowElapsedMs(): Long = clockMs.get()
                override fun captureRecoveryRuntimeSnapshot(item: SharedTaskQueueItem) = RecoveryRuntimeSnapshot(
                    displayId = 66,
                    watchdogAppDied = true,
                )

                override fun relaunchTargetAppForRecovery(
                    packageName: String,
                    recreateVd: Boolean,
                    reason: String,
                ): L4RelaunchResult {
                    relaunchCalls++
                    return L4RelaunchResult(ok = true, displayId = 66, newDisplayGeneration = 1L)
                }
            },
        )

        assertEquals(
            "world provider recovery must NOT reset budget before a business task runs >= 60s or succeeds",
            1,
            relaunchCalls,
        )
        assertEquals(listOf("PetitStartApp", "PetitStartGame", "PetitSixPondFishing"), posted)
        assertEquals(RunOutcome.COMPLETED_WITH_FAILURES, summary.runOutcome)
        assertEquals(2, summary.taskOutcomes.size)
        assertEquals(TaskOutcome.SUCCEEDED.name, summary.taskOutcomes[0].outcome)
        assertEquals(TaskOutcome.FAILED.name, summary.taskOutcomes[1].outcome)
    }

    // ── 8. RunPlanPayload JSON 往返与老 JSON 缺字段向后兼容 + 诊断模型解析 ──

    @Test
    fun `RunPlanPayload round-trips recovery fields and deserializes legacy JSON with safe defaults`() {
        assertEquals(1, AppRecoveryPolicyConfig.clampMaxAttempts(0))
        assertEquals(3, AppRecoveryPolicyConfig.clampMaxAttempts(3))
        assertEquals(5, AppRecoveryPolicyConfig.clampMaxAttempts(5))
        assertEquals(5, AppRecoveryPolicyConfig.clampMaxAttempts(99))

        val payload = RunPlanPayload(
            resourcePaths = listOf("./resource"),
            screenWidth = 1280,
            screenHeight = 720,
            displayMode = DisplayMode.BACKGROUND,
            tasks = listOf(
                RuntimeTaskPayload(
                    taskName = "PetitStartApp",
                    entry = "PetitStartApp",
                    pipelineOverrides = emptyList(),
                    taskInstanceId = "s1",
                ),
            ),
            autoRelaunchEnabled = true,
            autoRelaunchMaxAttempts = 5,
            autoRelaunchOnUnexpectedTaskFailure = true,
            autoRelaunchResetAttemptsOnRecovery = true,
            skipStartAppWhenInWorld = false,
        )

        val encoded = runPlanWireJson.encodeToString(payload)
        val decoded = runPlanWireJson.decodeFromString<RunPlanPayload>(encoded)
        assertTrue(decoded.autoRelaunchEnabled)
        assertEquals(5, decoded.autoRelaunchMaxAttempts)
        assertTrue(decoded.autoRelaunchOnUnexpectedTaskFailure)
        assertTrue(decoded.autoRelaunchResetAttemptsOnRecovery)
        assertFalse(decoded.skipStartAppWhenInWorld)

        // 老版本客户端/特权进程发送的 JSON 不含新增字段时，必须向后兼容安全落回默认值
        val legacyJson = """
            {
              "resourcePaths": ["./resource"],
              "screenWidth": 1280,
              "screenHeight": 720,
              "displayMode": 0,
              "tasks": []
            }
        """.trimIndent()
        val legacyDecoded = runPlanWireJson.decodeFromString<RunPlanPayload>(legacyJson)
        assertFalse("autoRelaunchEnabled must default to false on legacy JSON", legacyDecoded.autoRelaunchEnabled)
        assertEquals(1, legacyDecoded.autoRelaunchMaxAttempts)
        assertFalse(
            "autoRelaunchOnUnexpectedTaskFailure must default to false on legacy JSON",
            legacyDecoded.autoRelaunchOnUnexpectedTaskFailure,
        )
        assertFalse(
            "autoRelaunchResetAttemptsOnRecovery must default to false on legacy JSON",
            legacyDecoded.autoRelaunchResetAttemptsOnRecovery,
        )
        assertTrue("skipStartAppWhenInWorld must default to true on legacy JSON", legacyDecoded.skipStartAppWhenInWorld)

        // 校验 AIDL #132（含 Long l4TriggerCount 与 l4LastTriggerElapsedMs）与 #134 JSON 解析兼容性
        val diag = InputRecoveryDiagnosticsSnapshot.parseJson(
            """{"l1ToL3CircuitBroken":true,"consecutiveDirectFailures":7,"lastDirectFailureSecurityException":false,"shellFallbackDenied":false,"l4TriggerCount":2,"l4LastTriggerElapsedMs":123456,"needsVirtualDisplayRecreate":true,"inColdStartWindow":false}""",
        )
        assertTrue(diag.l1ToL3CircuitBroken)
        assertEquals(7, diag.consecutiveDirectFailures)
        assertEquals(2L, diag.l4TriggerCount)
        assertEquals(123456L, diag.l4LastTriggerElapsedMs)
        assertTrue(diag.needsVirtualDisplayRecreate)
        assertFalse(diag.inColdStartWindow)

        val diagWithoutTimestamp = InputRecoveryDiagnosticsSnapshot.parseJson("""{"l4TriggerCount":1}""")
        assertEquals(1L, diagWithoutTimestamp.l4TriggerCount)
        assertEquals(-1L, diagWithoutTimestamp.l4LastTriggerElapsedMs)

        val relaunch = L4RelaunchResult.parseJson(
            """{"ok":true,"recreatedVd":true,"displayId":66,"prevDisplayGeneration":1,"newDisplayGeneration":2,"firstFrameMs":420,"errorCode":"","detail":""}""",
        )
        assertTrue(relaunch.ok)
        assertTrue(relaunch.recreatedVd)
        assertEquals(66, relaunch.displayId)
        assertEquals(1L, relaunch.prevDisplayGeneration)
        assertEquals(2L, relaunch.newDisplayGeneration)
        assertEquals(420L, relaunch.firstFrameMs)
    }
}
