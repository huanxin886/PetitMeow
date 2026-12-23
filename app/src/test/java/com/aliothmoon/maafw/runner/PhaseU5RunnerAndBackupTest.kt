package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.config.backup.FullDataBackupBundle
import com.aliothmoon.maafw.config.backup.FullDataBackupHelper
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.maa.MaaAgentClientLibrary
import com.aliothmoon.maafw.maa.MaaFrameworkLibrary
import com.aliothmoon.maafw.maa.MaaStatus
import com.aliothmoon.maafw.remote.AgentSession
import com.aliothmoon.maafw.schedule.ScheduleStrategyStore
import com.aliothmoon.maafw.schedule.awaitLoaded
import com.aliothmoon.maafw.stats.CustomTodoItem
import com.aliothmoon.maafw.stats.DailyTodoBus
import com.aliothmoon.maafw.stats.DailyTodoFile
import com.aliothmoon.maafw.stats.DailyTodoJson
import com.aliothmoon.maafw.stats.NeighborHandbookBus
import com.aliothmoon.maafw.stats.NeighborStoreJson
import com.aliothmoon.maafw.stats.PickupItemRecord
import com.aliothmoon.maafw.stats.PickupLedgerFile
import com.aliothmoon.maafw.stats.PickupSource
import com.aliothmoon.maafw.stats.PickupStatsJson
import com.aliothmoon.maafw.stats.PickupStatsStore
import com.aliothmoon.maafw.stats.SettledNeighborsFile
import com.aliothmoon.maafw.stats.TodoCadence
import com.sun.jna.Pointer
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorCode
import io.github.huanxin886.petitmeow.core.storage.StorageLayout
import io.mockk.every
import io.mockk.mockk
import io.mockk.verify
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.nio.file.Files
import java.util.zip.ZipEntry
import java.util.zip.ZipInputStream
import java.util.zip.ZipOutputStream
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

/**
 * Phase U5-KT 核心单元测试：
 * 1. [SharedTaskQueueExecutor] 派发、依赖阻断、熔断终止、逻辑终结封口与 [MaaNativeHelpers.awaitAgentConnect] 崩溃退出报告；
 * 2. [RunOutcomeMapper] 全状态映射与失败停机归因防覆写；
 * 3. [ScheduleStrategyStore.awaitLoaded] 立即就绪、延迟就绪与超时返回；
 * 4. [FullDataBackupHelper] 新增 5 项用户数据往返备份恢复、敏感路径严拒与旧版无新段 ZIP 向后兼容。
 */
class PhaseU5RunnerAndBackupTest {

    @get:Rule
    val temp = TemporaryFolder()

    private val dummyTasker = Pointer.createConstant(0x1001L)
    private val dummyClient = Pointer.createConstant(0x2002L)

    // ── 1. SharedTaskQueueExecutor & MaaNativeHelpers ──

    @Test
    fun `SharedTaskQueueExecutor blocks dependent tasks on world provider failure and trips circuit breaker`() {
        val resultDir = temp.newFolder("u5-queue-exec")
        val channel = AgentResultChannel(resultDir).apply { ensureReadyAndPrune() }
        val postedEntries = mutableListOf<String>()
        val settledOutcomes = mutableListOf<TaskOutcomeWire>()
        var touchCleanups = 0

        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            var nextTaskId = 10L
            every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                val entry = secondArg<String>()
                postedEntries += entry
                nextTaskId++
            }
            every { MaaTaskerWait(dummyTasker, any()) } returns MaaStatus.FAILED
            every { MaaTaskerStopping(dummyTasker) } returns 0
        }

        val coordinator = RunDispatchCoordinator(executionId = "u5-exec-block")
        val tasks = listOf(
            SharedTaskQueueItem(
                taskName = "PetitStartGame",
                entry = "PetitStartGame",
                pipelineOverrides = emptyList(),
                taskInstanceId = "inst-start",
                providesWorldReady = true,
                requiresWorldReady = false,
                taskCategory = TaskCategory.WORLD_PROVIDER,
            ),
            SharedTaskQueueItem(
                taskName = "PetitClaimMail",
                entry = "PetitClaimMail",
                pipelineOverrides = emptyList(),
                taskInstanceId = "inst-mail",
                providesWorldReady = false,
                requiresWorldReady = true,
                taskCategory = TaskCategory.BUSINESS,
            ),
        )

        val summary = SharedTaskQueueExecutor.execute(
            lib = lib,
            initialTasker = dummyTasker,
            tasks = tasks,
            resilienceConfig = QueueResilienceConfig(continueOnFailure = false, maxConsecutiveFailures = 3),
            coordinator = coordinator,
            resultChannel = channel,
            hasAgents = false,
            receiptWaitMs = 5L,
            hooks = object : SharedTaskQueueHooks {
                override fun onTaskSettled(spec: DispatchTaskSpec, item: SharedTaskQueueItem, outcome: TaskOutcomeWire) {
                    settledOutcomes += outcome
                }

                override fun releaseTouchesSafely(coordinator: RunDispatchCoordinator) {
                    touchCleanups++
                }
            },
        )

        assertEquals(listOf("PetitStartGame"), postedEntries)
        assertEquals(RunOutcome.COMPLETED_WITH_FAILURES, summary.runOutcome)
        assertEquals(2, settledOutcomes.size)
        assertEquals(TaskOutcome.FAILED.name, settledOutcomes[0].outcome)
        assertEquals(TaskOutcome.BLOCKED.name, settledOutcomes[1].outcome)
        assertNotNull(settledOutcomes[1].causeEventId)
        assertTrue("Touch cleanup should run on failure", touchCleanups >= 1)

        // 验证 continueOnFailure + 连续失败熔断在达到阈值后中止剩余任务
        val breakerPosted = mutableListOf<String>()
        val breakerLib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            var id = 100L
            every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                breakerPosted += secondArg<String>()
                id++
            }
            every { MaaTaskerWait(dummyTasker, any()) } returns MaaStatus.FAILED
            every { MaaTaskerStopping(dummyTasker) } returns 0
        }
        val breakerTasks = (1..3).map { i ->
            SharedTaskQueueItem(
                taskName = "CustomTask$i",
                entry = "CustomTask$i",
                pipelineOverrides = emptyList(),
                taskInstanceId = "inst-cb-$i",
                providesWorldReady = false,
                requiresWorldReady = false,
                taskCategory = TaskCategory.DIAGNOSTIC,
            )
        }
        val breakerSummary = SharedTaskQueueExecutor.execute(
            lib = breakerLib,
            initialTasker = dummyTasker,
            tasks = breakerTasks,
            resilienceConfig = QueueResilienceConfig(continueOnFailure = true, maxConsecutiveFailures = 2),
            coordinator = RunDispatchCoordinator(executionId = "u5-exec-cb"),
            resultChannel = AgentResultChannel(temp.newFolder("u5-queue-cb")).apply { ensureReadyAndPrune() },
            hasAgents = false,
            receiptWaitMs = 5L,
        )
        assertEquals(listOf("CustomTask1", "CustomTask2"), breakerPosted)
        assertEquals(RunOutcome.COMPLETED_WITH_FAILURES, breakerSummary.runOutcome)
    }

    @Test
    fun `SharedTaskQueueExecutor halts immediately when terminated and MaaNativeHelpers awaits exit report`() {
        val lib = mockk<MaaFrameworkLibrary>(relaxed = true)
        var cleaned = false
        val summary = SharedTaskQueueExecutor.execute(
            lib = lib,
            initialTasker = dummyTasker,
            tasks = listOf(
                SharedTaskQueueItem("PetitNoOp", "PetitNoOp", emptyList(), "inst-term"),
            ),
            resilienceConfig = QueueResilienceConfig(),
            coordinator = RunDispatchCoordinator(executionId = "u5-exec-term"),
            resultChannel = AgentResultChannel(temp.newFolder("u5-queue-term")).apply { ensureReadyAndPrune() },
            hasAgents = false,
            hooks = object : SharedTaskQueueHooks {
                override fun isTerminated(): Boolean = true
                override fun releaseTouchesSafely(coordinator: RunDispatchCoordinator) {
                    cleaned = true
                }
            },
        )
        assertTrue(cleaned)
        assertTrue(summary.taskOutcomes.isEmpty())
        verify(exactly = 0) { lib.MaaTaskerPostTask(any(), any(), any()) }
        verify(exactly = 1) { lib.MaaTaskerPostStop(dummyTasker) }

        // 非阻塞 Alive 探针 + 提前退出时必须 awaitExitReport()
        val agentLib = mockk<MaaAgentClientLibrary>(relaxed = true) {
            every { MaaAgentClientAlive(dummyClient) } returns 0
        }
        var exitReportAwaited = false
        val crashedSession = object : AgentSession {
            override val executable: String = "libpetit_agent.so"
            override fun isAlive(): Boolean = false
            override fun expectExit() {}
            override fun close() {}
            override fun awaitExitReport() {
                exitReportAwaited = true
            }
        }
        val outcome = MaaNativeHelpers.awaitAgentConnect(
            agentLib = agentLib,
            client = dummyClient,
            session = crashedSession,
            timeoutMillis = 10_000L,
            stopRequested = { false },
            pollMillis = 5L,
        )
        assertEquals(AgentConnectOutcome.EXITED_EARLY, outcome)
        assertTrue(exitReportAwaited)
        verify(exactly = 0) { agentLib.MaaAgentClientConnect(any()) }
    }

    // ── 2. RunOutcomeMapper ──

    @Test
    fun `RunOutcomeMapper maps every RunOutcome consistently and protects pending failure stop`() {
        val taskResults = listOf(TaskResult(taskName = "T1", success = true))

        val completed = RunOutcomeMapper.mapOutcomeCode(
            outcome = RunOutcome.COMPLETED,
            reason = "",
            taskResults = taskResults,
        )
        assertTrue(completed is ExecutionResult.Completed)
        assertEquals(taskResults, completed.taskResults)

        val partialFail = RunOutcomeMapper.mapOutcomeCode(
            outcome = RunOutcome.COMPLETED_WITH_FAILURES,
            reason = "partial",
            taskResults = taskResults,
            primaryErrorCode = RunErrorCode.WORLD_HUD_TIMEOUT,
            primaryCauseEventId = "evt-1",
            stopOrigin = StopOrigin.NONE,
        )
        assertTrue(partialFail is ExecutionResult.CompletedWithFailures)
        assertEquals(RunErrorCode.WORLD_HUD_TIMEOUT, partialFail.errorCode)
        assertEquals("evt-1", partialFail.causeEventId)
        assertEquals(StopOrigin.BUSINESS_FAILURE, partialFail.stopOrigin)

        val userCancelled = RunOutcomeMapper.mapOutcomeCode(
            outcome = RunOutcome.CANCELLED,
            reason = "",
            taskResults = taskResults,
        )
        assertTrue(userCancelled is ExecutionResult.Cancelled)
        assertEquals(RunErrorCode.TASK_CANCELLED, userCancelled.errorCode)
        assertEquals(StopOrigin.USER_CANCEL, userCancelled.stopOrigin)

        // 挂起业务熔断优先于迟到 CANCELLED
        val protectedFailure = RunOutcomeMapper.mapOutcomeCode(
            outcome = RunOutcome.CANCELLED,
            reason = "",
            taskResults = taskResults,
            primaryCauseEventId = "evt-2",
            pendingFailureStop = PendingFailureStopInfo("FRAME_WHITE_PERSISTENT", StopOrigin.DISPLAY_INVALID),
        )
        assertTrue(protectedFailure is ExecutionResult.CompletedWithFailures)
        assertEquals("FRAME_WHITE_PERSISTENT", protectedFailure.errorCode)
        assertEquals(StopOrigin.DISPLAY_INVALID, protectedFailure.stopOrigin)

        val agentFail = RunOutcomeMapper.mapOutcomeCode(
            outcome = RunOutcome.AGENT_LAUNCH_FAILED,
            reason = "0",
            taskResults = taskResults,
            resolveAgentLaunchFailure = { idx -> UiText.Verbatim("agent-$idx") },
        )
        assertTrue(agentFail is ExecutionResult.Failed)
        assertEquals("AGENT_LAUNCH_FAILED", agentFail.errorCode)
        assertEquals(UiText.Verbatim("agent-0"), (agentFail as ExecutionResult.Failed).reason)

        val prepFail = RunOutcomeMapper.mapOutcomeCode(
            outcome = RunOutcome.PREPARE_FAILED,
            reason = PrepareFailureCode.CONTROLLER_CREATE,
            taskResults = taskResults,
            resolvePrepareFailure = { code -> UiText.Verbatim("prep-$code") },
        )
        assertTrue(prepFail is ExecutionResult.Failed)
        assertEquals(PrepareFailureCode.CONTROLLER_CREATE, prepFail.errorCode)
        assertEquals(UiText.Verbatim("prep-${PrepareFailureCode.CONTROLLER_CREATE}"), (prepFail as ExecutionResult.Failed).reason)

        val unknownFail = RunOutcomeMapper.mapOutcomeCode(
            outcome = RunOutcome.FAILED,
            reason = "native crash",
            taskResults = taskResults,
        )
        assertTrue(unknownFail is ExecutionResult.Failed)
        assertEquals(StopOrigin.BUSINESS_FAILURE, unknownFail.stopOrigin)

        val normalized = RunOutcomeMapper.normalizeFailureStop("  ", " detail ", StopOrigin.USER_CANCEL)
        assertEquals(RunErrorCode.FRAMEWORK_TASK_FAILED, normalized.errorCode)
        assertEquals("detail", normalized.reason)
        assertEquals(StopOrigin.BUSINESS_FAILURE, normalized.stopOrigin)
    }

    // ── 3. ScheduleStrategyStore.awaitLoaded ──

    @Test
    fun `ScheduleStrategyStore awaitLoaded handles immediate ready, delayed ready, and timeout`() = runTest {
        val loadedFlow = MutableStateFlow(true)
        val readyStore = mockk<ScheduleStrategyStore> {
            every { isLoaded } returns loadedFlow
        }
        assertTrue(readyStore.awaitLoaded(timeoutMs = 100L))

        val stuckStore = mockk<ScheduleStrategyStore> {
            every { isLoaded } returns MutableStateFlow(false)
        }
        assertFalse(stuckStore.awaitLoaded(timeoutMs = 50L))

        val delayedFlow = MutableStateFlow(false)
        val delayedStore = mockk<ScheduleStrategyStore> {
            every { isLoaded } returns delayedFlow
        }
        val flipJob = launch {
            delay(30L)
            delayedFlow.value = true
        }
        assertTrue(delayedStore.awaitLoaded(timeoutMs = 500L))
        flipJob.join()
    }

    // ── 4. FullDataBackupSupport 新增 5 项用户数据 + 敏感排除 + 旧版向后兼容 ──

    @Test
    fun `FullDataBackupHelper round-trips 5 new user data stores, excludes secrets, and supports legacy ZIP`() {
        val srcExt = Files.createTempDirectory("u5-bk-src-ext-").toFile()
        val srcInt = Files.createTempDirectory("u5-bk-src-int-").toFile()
        val dstExt = Files.createTempDirectory("u5-bk-dst-ext-").toFile()
        val dstInt = Files.createTempDirectory("u5-bk-dst-int-").toFile()
        try {
            val srcLayout = StorageLayout(externalRoot = srcExt, internalFilesDir = srcInt)
            val dstLayout = StorageLayout(externalRoot = dstExt, internalFilesDir = dstInt)
            val acctKey = "acct_0123456789abcdef"

            val flowerJson = """{"inventory":{"rose_red":12},"ledger":{},"journal":[],"collected":["rose_red"]}"""
            val todoDefaultJson = DailyTodoJson.encodeToString(
                DailyTodoFile.serializer(),
                DailyTodoFile(
                    updatedAtMs = 10L,
                    dayKey = "2026-12-22",
                    weekKey = "2026-W52",
                    items = listOf(CustomTodoItem("t1", "Mail", TodoCadence.DAILY.wire, completed = true)),
                ),
            )
            val todoAcctJson = DailyTodoJson.encodeToString(
                DailyTodoFile.serializer(),
                DailyTodoFile(
                    updatedAtMs = 11L,
                    dayKey = "2026-12-22",
                    weekKey = "2026-W52",
                    items = listOf(CustomTodoItem("t2", "Fish", TodoCadence.DAILY.wire, completed = false)),
                ),
            )
            val neighborDefaultJson = NeighborStoreJson.encodeToString(
                SettledNeighborsFile.serializer(),
                SettledNeighborsFile(updatedAtMs = 20L, metIds = listOf("glenn"), settledIds = listOf("glenn")),
            )
            val neighborAcctJson = NeighborStoreJson.encodeToString(
                SettledNeighborsFile.serializer(),
                SettledNeighborsFile(updatedAtMs = 21L, metIds = listOf("morse"), settledIds = listOf("morse")),
            )
            val pickupDefaultJson = PickupStatsJson.encodeToString(
                PickupLedgerFile.serializer(),
                PickupLedgerFile(
                    updatedAtMs = 30L,
                    dailyByDay = mapOf(
                        "2026-12-22" to listOf(PickupItemRecord("贝壳", PickupSource.SHORE.wire, count = 5, lastSeenAtMs = 30L)),
                    ),
                    allTime = listOf(PickupItemRecord("贝壳", PickupSource.SHORE.wire, count = 5, lastSeenAtMs = 30L)),
                ),
            )
            val pickupAcctJson = PickupStatsJson.encodeToString(
                PickupLedgerFile.serializer(),
                PickupLedgerFile(
                    updatedAtMs = 31L,
                    dailyByDay = mapOf(
                        "2026-12-22" to listOf(PickupItemRecord("珊瑚", PickupSource.SHORE.wire, count = 9, lastSeenAtMs = 31L)),
                    ),
                    allTime = listOf(PickupItemRecord("珊瑚", PickupSource.SHORE.wire, count = 9, lastSeenAtMs = 31L)),
                ),
            )
            val customSeqJson = """{"schemaVersion":1,"id":"patrol_demo","name":"Demo","steps":[]}"""
            val secretNamedSeqJson = """{"schemaVersion":1,"id":"my_secret_route","name":"Secret Route","steps":[]}"""

            // 写入全部 5 项新增用户数据（含合法但文件名带 secret 的自定义序列，验证不被误杀）
            AtomicFileStore.writeTextAtomic(File(srcInt, FullDataBackupHelper.FLOWER_WORKBENCH_REL_PATH), flowerJson)
            AtomicFileStore.writeTextAtomic(File(srcExt, "account_stats/daily_todo_default/daily_todo.json"), todoDefaultJson)
            AtomicFileStore.writeTextAtomic(File(srcExt, "account_stats/accounts/$acctKey/daily_todo/daily_todo.json"), todoAcctJson)
            AtomicFileStore.writeTextAtomic(File(srcExt, "account_stats/neighbors_default/settled_neighbors.json"), neighborDefaultJson)
            AtomicFileStore.writeTextAtomic(File(srcExt, "account_stats/accounts/$acctKey/neighbors/settled_neighbors.json"), neighborAcctJson)
            AtomicFileStore.writeTextAtomic(File(srcExt, "account_stats/pickup_default/pickup_ledger.json"), pickupDefaultJson)
            AtomicFileStore.writeTextAtomic(File(srcExt, "account_stats/accounts/$acctKey/pickup/pickup_ledger.json"), pickupAcctJson)
            AtomicFileStore.writeTextAtomic(File(srcLayout.customSequencesDir, "patrol_demo.json"), customSeqJson)
            AtomicFileStore.writeTextAtomic(File(srcLayout.customSequencesDir, "my_secret_route.json"), secretNamedSeqJson)

            // 埋入严禁打包的敏感/凭据/盐/手势/日志缓存文件
            val saltMarker = "DO_NOT_EXPORT_SALT_MARKER"
            val gestureMarker = "DO_NOT_EXPORT_GESTURE_MARKER"
            val secretXmlMarker = "DO_NOT_EXPORT_WECHAT_SECRET"
            val logMarker = "DO_NOT_EXPORT_LOG_CACHE"
            AtomicFileStore.writeTextAtomic(srcLayout.accountSaltFile, saltMarker)
            AtomicFileStore.writeTextAtomic(srcLayout.piAccountSaltFile, saltMarker)
            AtomicFileStore.writeTextAtomic(File(srcInt, "unlock/gesture.json"), """{"secret":"$gestureMarker"}""")
            AtomicFileStore.writeTextAtomic(File(srcInt, "shared_prefs/petit_wechat_secrets.xml"), "<map>$secretXmlMarker</map>")
            AtomicFileStore.writeTextAtomic(File(srcInt, "shared_prefs/petit_telegram_secrets.xml"), "<map>$secretXmlMarker</map>")
            AtomicFileStore.writeTextAtomic(File(srcLayout.logDir, "runtime.log"), logMarker)
            AtomicFileStore.writeTextAtomic(File(srcLayout.customSequencesDir, "account_salt.bin"), saltMarker)
            AtomicFileStore.writeTextAtomic(File(srcLayout.customSequencesDir, "leak.xml"), secretXmlMarker)

            // 导出 ZIP 并验证全部 5 项在列且敏感文件零泄漏
            val zipBytes = FullDataBackupHelper.exportZipBytes(srcLayout)
            val entryNames = mutableListOf<String>()
            val zipDump = StringBuilder()
            ZipInputStream(zipBytes.inputStream()).use { zis ->
                while (true) {
                    val e = zis.nextEntry ?: break
                    entryNames += e.name
                    zipDump.append(zis.readBytes().toString(Charsets.UTF_8))
                    zis.closeEntry()
                }
            }
            val dumpedText = zipDump.toString()
            assertFalse("account_salt.bin must never appear in backup ZIP", dumpedText.contains(saltMarker))
            assertFalse("unlock gesture must never appear in backup ZIP", dumpedText.contains(gestureMarker))
            assertFalse("secret xml must never appear in backup ZIP", dumpedText.contains(secretXmlMarker))
            assertFalse("runtime log cache must never appear in backup ZIP", dumpedText.contains(logMarker))
            assertTrue("my_secret_route.json must not be false-positive filtered", "custom_sequences/my_secret_route.json" in entryNames)
            assertTrue(
                entryNames.none {
                    "account_salt" in it || "gesture" in it || "_secrets" in it || it.endsWith(".log") || it.endsWith(".xml")
                },
            )

            // 从 ZIP 原子恢复至全新目录并核验 5 项数据全部无损还原 + 经生产序列化器/Store 真实解码验证
            FullDataBackupHelper.restoreZipWithRollback(dstLayout, zipBytes)
            assertEquals(flowerJson, File(dstInt, FullDataBackupHelper.FLOWER_WORKBENCH_REL_PATH).readText(Charsets.UTF_8))
            assertEquals(todoDefaultJson, File(dstExt, "account_stats/daily_todo_default/daily_todo.json").readText(Charsets.UTF_8))
            assertEquals(todoAcctJson, File(dstExt, "account_stats/accounts/$acctKey/daily_todo/daily_todo.json").readText(Charsets.UTF_8))
            assertEquals(neighborDefaultJson, File(dstExt, "account_stats/neighbors_default/settled_neighbors.json").readText(Charsets.UTF_8))
            assertEquals(neighborAcctJson, File(dstExt, "account_stats/accounts/$acctKey/neighbors/settled_neighbors.json").readText(Charsets.UTF_8))
            assertEquals(pickupDefaultJson, File(dstExt, "account_stats/pickup_default/pickup_ledger.json").readText(Charsets.UTF_8))
            assertEquals(pickupAcctJson, File(dstExt, "account_stats/accounts/$acctKey/pickup/pickup_ledger.json").readText(Charsets.UTF_8))
            assertEquals(customSeqJson, File(dstLayout.customSequencesDir, "patrol_demo.json").readText(Charsets.UTF_8))
            assertEquals(secretNamedSeqJson, File(dstLayout.customSequencesDir, "my_secret_route.json").readText(Charsets.UTF_8))
            assertFalse(dstLayout.accountSaltFile.exists())
            assertFalse(File(dstInt, "unlock/gesture.json").exists())

            val restoredDefaultPickup = PickupStatsStore(storageDir = File(dstExt, "account_stats/pickup_default"))
            assertEquals(1, restoredDefaultPickup.snapshot().allTimeItems.size)
            assertEquals("贝壳", restoredDefaultPickup.snapshot().allTimeItems.single().itemName)
            assertEquals(5, restoredDefaultPickup.snapshot().allTimeItems.single().count)
            val restoredAcctPickup = PickupStatsJson.decodeFromString(
                PickupLedgerFile.serializer(),
                File(dstExt, "account_stats/accounts/$acctKey/pickup/pickup_ledger.json").readText(Charsets.UTF_8),
            )
            assertEquals(9, restoredAcctPickup.allTime.single().count)

            // 显式拦截恶意注入路径（手势、盐、Bot 密文、缓存目录、路径穿越、非法 JSON）
            val maliciousBundles = listOf(
                FullDataBackupBundle(internalUserFiles = mapOf("unlock/gesture.json" to """{"x":1}""")),
                FullDataBackupBundle(internalUserFiles = mapOf("../escape.json" to """{"x":1}""")),
                FullDataBackupBundle(customSequenceFiles = mapOf("custom_sequences/../../evil.json" to """{"x":1}""")),
                FullDataBackupBundle(customSequenceFiles = mapOf("custom_sequences/petit_telegram_secrets.json" to """{"x":1}""")),
                FullDataBackupBundle(statsFiles = mapOf("account_stats/account_salt.bin" to """{"x":1}""")),
                FullDataBackupBundle(statsFiles = mapOf("cache/temp.json" to """{"x":1}""")),
            )
            for (bad in maliciousBundles) {
                try {
                    FullDataBackupHelper.restoreWithRollback(dstLayout, bad)
                    fail("Should have rejected unsafe bundle: $bad")
                } catch (e: IOException) {
                    assertTrue("Expected PATH_UNSAFE, got: ${e.message}", e.message.orEmpty().contains(StorageErrorCode.PATH_UNSAFE))
                }
            }

            // 校验失败时原盘文件毫发无伤
            try {
                FullDataBackupHelper.restoreWithRollback(
                    dstLayout,
                    FullDataBackupBundle(customSequenceFiles = mapOf("custom_sequences/patrol_demo.json" to "{not-valid-json")),
                )
                fail("Should reject malformed JSON before touching disk")
            } catch (e: IOException) {
                assertTrue(e.message.orEmpty().contains(StorageErrorCode.IO_WRITE_FAILED))
            }
            assertEquals(customSeqJson, File(dstLayout.customSequencesDir, "patrol_demo.json").readText(Charsets.UTF_8))

            // 旧版无新段 ZIP（缺少 internalUserFiles / customSequenceFiles）100% 向后兼容恢复
            val legacyDstExt = Files.createTempDirectory("u5-bk-legacy-dst-").toFile()
            try {
                val legacyFish = """{"schemaVersion":1,"updatedAtMs":99,"sessions":[]}"""
                val legacyManifestJson = """{"schemaVersion":1,"statsFiles":{"fishing_stats/ledger.json":${kotlinx.serialization.json.JsonPrimitive(legacyFish)}}}"""
                val legacyZipBytes = ByteArrayOutputStream().use { bos ->
                    ZipOutputStream(bos).use { zos ->
                        zos.putNextEntry(ZipEntry(FullDataBackupHelper.ZIP_BUNDLE_ENTRY))
                        zos.write(legacyManifestJson.toByteArray(Charsets.UTF_8))
                        zos.closeEntry()
                    }
                    bos.toByteArray()
                }
                FullDataBackupHelper.restoreZipWithRollback(StorageLayout(externalRoot = legacyDstExt), legacyZipBytes)
                assertEquals(legacyFish, File(legacyDstExt, "fishing_stats/ledger.json").readText(Charsets.UTF_8))

                // 无 manifest 的旧版平铺条目 ZIP 同样可恢复
                val flatDstExt = Files.createTempDirectory("u5-bk-flat-dst-").toFile()
                try {
                    val flatZipBytes = ByteArrayOutputStream().use { bos ->
                        ZipOutputStream(bos).use { zos ->
                            zos.putNextEntry(ZipEntry("fishing_stats/ledger.json"))
                            zos.write(legacyFish.toByteArray(Charsets.UTF_8))
                            zos.closeEntry()
                        }
                        bos.toByteArray()
                    }
                    FullDataBackupHelper.restoreZipWithRollback(StorageLayout(externalRoot = flatDstExt), flatZipBytes)
                    assertEquals(legacyFish, File(flatDstExt, "fishing_stats/ledger.json").readText(Charsets.UTF_8))
                } finally {
                    flatDstExt.deleteRecursively()
                }
            } finally {
                legacyDstExt.deleteRecursively()
            }
        } finally {
            srcExt.deleteRecursively()
            srcInt.deleteRecursively()
            dstExt.deleteRecursively()
            dstInt.deleteRecursively()
        }
    }

    @Test
    fun `FullDataRestoreTransaction rollback restores original primary and bak without polluting bak`() {
        val ext = Files.createTempDirectory("u5-bk-rollback-bak-").toFile()
        try {
            val layout = StorageLayout(externalRoot = ext)
            val target = File(layout.customSequencesDir, "route_a.json")
            val bakFile = AtomicFileStore.backupFileFor(target)

            val olderBakPayload = """{"schemaVersion":1,"id":"route_a","name":"v0_bak","steps":[]}"""
            val originalPayload = """{"schemaVersion":1,"id":"route_a","name":"v1_primary","steps":[]}"""
            val abortedPayload = """{"schemaVersion":1,"id":"route_a","name":"v2_aborted","steps":[]}"""

            // 建立既有主文件 + 既有 .bak（传 existingValidator 使旧主文件成为 .bak 回滚点）
            AtomicFileStore.writeTextAtomic(target, olderBakPayload, maintainBackup = true)
            AtomicFileStore.writeTextAtomic(
                target,
                originalPayload,
                maintainBackup = true,
                existingValidator = { it.isNotBlank() },
            )
            assertEquals(originalPayload, target.readText(Charsets.UTF_8))
            assertEquals(olderBakPayload, bakFile.readText(Charsets.UTF_8))

            val tx = FullDataBackupHelper.restoreWithRollback(
                layout,
                FullDataBackupBundle(
                    customSequenceFiles = mapOf("custom_sequences/route_a.json" to abortedPayload),
                ),
            )
            assertEquals(abortedPayload, target.readText(Charsets.UTF_8))

            // 事务回滚后：主文件恢复为 v1_primary，且 .bak 保持原 v0_bak 绝不被 v2_aborted 污染
            tx.rollback()
            assertEquals(originalPayload, target.readText(Charsets.UTF_8))
            assertEquals(olderBakPayload, bakFile.readText(Charsets.UTF_8))
            assertFalse(bakFile.readText(Charsets.UTF_8).contains("v2_aborted"))
        } finally {
            ext.deleteRecursively()
        }
    }

    @Test
    fun `same-account full restore reloads DailyTodoBus before NeighborHandbookBus without overwriting restored todos`() {
        val ext = Files.createTempDirectory("u5-bk-reload-order-").toFile()
        val fixedNow = 1_766_390_400_000L // 2025-12-22 08:00 UTC
        try {
            val todoDir = File(ext, "account_stats/daily_todo_default")
            val neighborDir = File(ext, "account_stats/neighbors_default")
            val clock: () -> Long = { fixedNow }

            DailyTodoBus.resetForTest()
            NeighborHandbookBus.resetForTest()
            DailyTodoBus.initialize(storageDir = todoDir, clock = clock)
            NeighborHandbookBus.initialize(storageDir = neighborDir, clock = clock)

            // 恢复前内存持有旧待办与旧居民
            DailyTodoBus.addCustomItem("OldBeforeRestore", TodoCadence.DAILY)
            NeighborHandbookBus.setSettled("glenn", true)

            // 模拟同账号全量恢复直接把新备份写到磁盘
            val restoredTodoJson = DailyTodoJson.encodeToString(
                DailyTodoFile.serializer(),
                DailyTodoFile(
                    updatedAtMs = fixedNow,
                    dayKey = DailyTodoBus.state.value.dayKey,
                    weekKey = DailyTodoBus.state.value.weekKey,
                    items = listOf(CustomTodoItem("restored_1", "RestoredFromBackup", TodoCadence.DAILY.wire, completed = true)),
                ),
            )
            val restoredNeighborJson = NeighborStoreJson.encodeToString(
                SettledNeighborsFile.serializer(),
                SettledNeighborsFile(
                    updatedAtMs = fixedNow,
                    metIds = listOf("morse"),
                    settledIds = listOf("morse"),
                ),
            )
            val layout = StorageLayout(externalRoot = ext)
            FullDataBackupHelper.restoreWithRollback(
                layout,
                FullDataBackupBundle(
                    statsFiles = mapOf(
                        "account_stats/daily_todo_default/daily_todo.json" to restoredTodoJson,
                        "account_stats/neighbors_default/settled_neighbors.json" to restoredNeighborJson,
                    ),
                ),
            )

            // 严格按 ScheduleModule 修复后的顺序重载：先 DailyTodoBus，再 NeighborHandbookBus
            DailyTodoBus.reload()
            NeighborHandbookBus.reload()

            val titles = DailyTodoBus.state.value.items.map { it.title }
            assertTrue("Restored todo item must survive neighbor sync: $titles", "RestoredFromBackup" in titles)
            assertFalse("Pre-restore stale todo must not overwrite restored disk file", "OldBeforeRestore" in titles)
            assertEquals(setOf("morse"), NeighborHandbookBus.state.value.settledIds)
            assertEquals(listOf("morse"), DailyTodoBus.state.value.neighborProgress.map { it.neighborId })

            // 复读磁盘确认未被旧内存覆写
            val onDisk = DailyTodoJson.decodeFromString(
                DailyTodoFile.serializer(),
                File(todoDir, "daily_todo.json").readText(Charsets.UTF_8),
            )
            assertTrue(onDisk.items.any { it.title == "RestoredFromBackup" })
        } finally {
            DailyTodoBus.resetForTest()
            NeighborHandbookBus.resetForTest()
            ext.deleteRecursively()
        }
    }
}
