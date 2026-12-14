package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.i18n.uiTextFormatted
import com.aliothmoon.maafw.i18n.uiTextFromProject
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.schedule.ScheduleStrategy
import com.aliothmoon.maafw.settings.FakeAppSettingsGateway
import com.aliothmoon.maafw.ui.schedule.buildNaturalScheduleSentence
import com.aliothmoon.maafw.ui.schedule.buildScenarioGuardPills
import com.aliothmoon.maafw.ui.schedule.formatRelativeCountdown
import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogLevel
import io.github.huanxin886.petitmeow.core.logging.LogQueryFilter
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.logging.SqliteLogBackend
import java.util.concurrent.atomic.AtomicInteger
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.runBlocking
import kotlinx.serialization.json.JsonObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test

class AutoOpsAndZeroTutorialUiTest {

    private fun testPlan(): RunPlan = RunPlan(
        projectName = "PetitMeow",
        projectVersion = "0.3.5",
        controller = ControllerDefinition(name = "petit_android"),
        resource = ResourceDefinition(name = "default", paths = listOf("./resource")),
        runConfigurationId = RunConfigurationId("c1"),
        tasks = listOf(
            RuntimeTask(
                taskName = "PetitCoastalFishing",
                entry = "PetitCoastalFishing",
                pipelineOverrides = emptyList<JsonObject>(),
            ),
        ),
    )

    @Test
    fun `AutoOpsGuardHook logs 42C thermal throttle and halts runner at 45C critical threshold`() = runBlocking {
        val workerScope = CoroutineScope(SupervisorJob() + Dispatchers.Default)
        try {
            val runner = StubRunnerPort(
                scope = workerScope,
                scenario = StubRunnerScenario(prepareDelayMillis = 20_000L, taskDelayMillis = 20_000L),
            )
            val execId = "thermal-exec-01"
            val plan = testPlan()
            assertEquals(RunnerCommandResult.Accepted, runner.start(plan, execId))

            val rows = mutableListOf<LogEvent>()
            val logStore = SingleWriterLogStore(
                backend = object : SqliteLogBackend {
                    override fun initializeSchema() = Unit
                    override fun insertBatch(events: List<LogEvent>) {
                        synchronized(rows) { rows += events }
                    }
                    override fun query(filter: LogQueryFilter): List<LogEvent> = synchronized(rows) { rows.toList() }
                    override fun pruneOldestBeyond(maxRows: Int): Int = 0
                    override fun countAll(): Int = synchronized(rows) { rows.size }
                    override fun close() = Unit
                },
            )

            val readings = floatArrayOf(38.5f, 42.6f, 45.4f)
            val idx = AtomicInteger(0)
            val hook = AutoOpsGuardHook(
                settings = FakeAppSettingsGateway(),
                runnerPort = runner,
                logStore = logStore,
                notifications = null,
                thermalReader = { readings[idx.getAndIncrement().coerceAtMost(readings.lastIndex)] },
                scope = workerScope,
                pollIntervalMs = 25L,
            )

            val ctx = RunContext(
                trigger = RunTrigger.Manual,
                runMode = RunMode.BACKGROUND,
                plan = plan,
                journal = DiscardingRunJournal,
                executionId = execId,
            )
            val engaged = hook.engage(ctx) as EngageResult.Engaged

            for (attempt in 0 until 40) {
                val hasCritical = synchronized(rows) {
                    rows.any { it.module == AutoOpsGuardHook.MODULE_THERMAL_GUARD && it.level == LogLevel.FATAL }
                }
                val stopped = runner.state.value.phase == RunnerPhase.Stopping ||
                    runner.state.value.phase == RunnerPhase.Idle
                if (hasCritical && stopped) break
                delay(20L)
            }
            engaged.release.invoke(RunEndReason.Ran(ExecutionResult.Cancelled(emptyList())))

            synchronized(rows) {
                assertTrue(
                    rows.any { it.module == AutoOpsGuardHook.MODULE_THERMAL_GUARD && it.level == LogLevel.WARN },
                )
                assertTrue(
                    rows.any { it.module == AutoOpsGuardHook.MODULE_THERMAL_GUARD && it.level == LogLevel.FATAL },
                )
            }
            assertTrue(
                runner.state.value.phase == RunnerPhase.Stopping ||
                    runner.state.value.phase == RunnerPhase.Idle,
            )
        } finally {
            workerScope.cancel()
        }
    }

    @Test
    fun `AutoOpsGuardHook immediately halts runner on risk popup circuit breaker line`() = runBlocking {
        val workerScope = CoroutineScope(SupervisorJob() + Dispatchers.Default)
        try {
            val runner = StubRunnerPort(
                scope = workerScope,
                scenario = StubRunnerScenario(prepareDelayMillis = 20_000L, taskDelayMillis = 20_000L),
            )
            val execId = "risk-exec-01"
            val plan = testPlan()
            assertEquals(RunnerCommandResult.Accepted, runner.start(plan, execId))

            val rows = mutableListOf<LogEvent>()
            val logStore = SingleWriterLogStore(
                backend = object : SqliteLogBackend {
                    override fun initializeSchema() = Unit
                    override fun insertBatch(events: List<LogEvent>) {
                        synchronized(rows) { rows += events }
                    }
                    override fun query(filter: LogQueryFilter): List<LogEvent> = synchronized(rows) { rows.toList() }
                    override fun pruneOldestBeyond(maxRows: Int): Int = 0
                    override fun countAll(): Int = synchronized(rows) { rows.size }
                    override fun close() = Unit
                },
            )
            val hook = AutoOpsGuardHook(
                settings = FakeAppSettingsGateway(),
                runnerPort = runner,
                logStore = logStore,
                notifications = null,
                thermalReader = { 37.0f },
                scope = workerScope,
                pollIntervalMs = 5_000L,
            )
            val ctx = RunContext(
                trigger = RunTrigger.Manual,
                runMode = RunMode.BACKGROUND,
                plan = plan,
                journal = DiscardingRunJournal,
                executionId = execId,
            )
            val engaged = hook.engage(ctx) as EngageResult.Engaged

            val composer = RunLogComposer(onMetric = null)
            val riskEntry = composer.compose(
                event = RunnerEvent.AgentOutput(
                    line = "@@PETIT:RISK@@ security_captcha: 检测到安全验证弹窗，立即停止触控",
                    fromStderr = false,
                ),
                id = 1L,
                atMillis = 100L,
                context = RunLogContext(),
            )
            assertNotNull(riskEntry)
            assertEquals(RunLogKind.Error, riskEntry!!.kind)

            for (attempt in 0 until 40) {
                val tripped = synchronized(rows) {
                    rows.any { it.module == AutoOpsGuardHook.MODULE_CIRCUIT_BREAKER && it.level == LogLevel.FATAL }
                }
                val stopped = runner.state.value.phase == RunnerPhase.Stopping ||
                    runner.state.value.phase == RunnerPhase.Idle
                if (tripped && stopped) break
                delay(20L)
            }
            engaged.release.invoke(RunEndReason.Ran(ExecutionResult.Cancelled(emptyList())))

            synchronized(rows) {
                assertTrue(
                    rows.any { it.module == AutoOpsGuardHook.MODULE_CIRCUIT_BREAKER && it.level == LogLevel.FATAL },
                )
            }
            assertTrue(
                runner.state.value.phase == RunnerPhase.Stopping ||
                    runner.state.value.phase == RunnerPhase.Idle,
            )
        } finally {
            workerScope.cancel()
        }
    }

    @Test
    fun `schedule zero-tutorial helpers build natural single-sentence rule cards and countdowns`() {
        val strategy = ScheduleStrategy(
            name = "晚间日常",
            runConfigurationId = "cfg-daily",
            autoSleepAfterTask = true,
            closeAppAfterTask = true,
            skipAutoSleepIfAwake = true,
            forceStart = false,
        )
        val sentence = buildNaturalScheduleSentence(
            timingPhrase = uiTextFormatted("每天 22:30"),
            configName = "日常一条龙",
            strategy = strategy,
            globalCloseApp = false,
        )
        assertEquals(
            uiTextOf(
                R.string.schedule_summary_sentence,
                uiTextFormatted("每天 22:30"),
                uiTextFromProject("日常一条龙"),
                uiTextOf(
                    R.string.schedule_summary_finish_two,
                    uiTextOf(R.string.schedule_finish_close_game),
                    uiTextOf(R.string.schedule_finish_sleep_lock),
                ),
            ),
            sentence,
        )

        val pills = buildScenarioGuardPills(strategy, RunMode.BACKGROUND)
        assertTrue(pills.contains(uiTextOf(R.string.schedule_guard_pill_virtual_display)))
        assertTrue(pills.contains(uiTextOf(R.string.schedule_guard_pill_avoid_while_in_use)))
        assertTrue(pills.contains(uiTextOf(R.string.schedule_guard_pill_thermal_risk)))

        val countdown = formatRelativeCountdown(
            nextTriggerAt = 1_000_000L + (2L * 3600_000L) + (15L * 60_000L),
            nowMs = 1_000_000L,
        )
        assertEquals(uiTextOf(R.string.schedule_countdown_hours_minutes, 2L, 15L), countdown)
    }

    @Test
    fun `AutoOpsGuardHook emits throttle warning even when device starts already hot above 42C`() = runBlocking {
        val workerScope = CoroutineScope(SupervisorJob() + Dispatchers.Default)
        try {
            val runner = StubRunnerPort(
                scope = workerScope,
                scenario = StubRunnerScenario(prepareDelayMillis = 20_000L, taskDelayMillis = 20_000L),
            )
            val execId = "thermal-preheated-01"
            val plan = testPlan()
            assertEquals(RunnerCommandResult.Accepted, runner.start(plan, execId))

            val rows = mutableListOf<LogEvent>()
            val logStore = SingleWriterLogStore(
                backend = object : SqliteLogBackend {
                    override fun initializeSchema() = Unit
                    override fun insertBatch(events: List<LogEvent>) {
                        synchronized(rows) { rows += events }
                    }
                    override fun query(filter: LogQueryFilter): List<LogEvent> = synchronized(rows) { rows.toList() }
                    override fun pruneOldestBeyond(maxRows: Int): Int = 0
                    override fun countAll(): Int = synchronized(rows) { rows.size }
                    override fun close() = Unit
                },
            )

            // 开局即持续处于 43.2C（Astra 03-16：启动前预刷新不得消耗主策略 tierChanged，且日志不得虚假宣称已生效切换跳帧）
            val hook = AutoOpsGuardHook(
                settings = FakeAppSettingsGateway(),
                runnerPort = runner,
                logStore = logStore,
                notifications = null,
                thermalReader = { 43.2f },
                scope = workerScope,
                pollIntervalMs = 25L,
            )

            val ctx = RunContext(
                trigger = RunTrigger.Manual,
                runMode = RunMode.BACKGROUND,
                plan = plan,
                journal = DiscardingRunJournal,
                executionId = execId,
            )
            val engaged = hook.engage(ctx) as EngageResult.Engaged
            for (attempt in 0 until 40) {
                val hasWarn = synchronized(rows) {
                    rows.any { it.module == AutoOpsGuardHook.MODULE_THERMAL_GUARD && it.level == LogLevel.WARN }
                }
                if (hasWarn) break
                delay(20L)
            }
            engaged.release.invoke(RunEndReason.Ran(ExecutionResult.Cancelled(emptyList())))

            val warnEvents = synchronized(rows) {
                rows.filter { it.module == AutoOpsGuardHook.MODULE_THERMAL_GUARD && it.level == LogLevel.WARN }
            }
            assertTrue("Expected thermal throttle advisory warning on preheated start", warnEvents.isNotEmpty())
            assertTrue(
                "Warning must describe advisory state honestly rather than claiming active frame-skip switch",
                warnEvents.none { "switched to 3x" in it.message },
            )
        } finally {
            workerScope.cancel()
        }
    }
}
