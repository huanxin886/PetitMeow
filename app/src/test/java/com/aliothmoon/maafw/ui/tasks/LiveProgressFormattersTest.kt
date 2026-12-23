package com.aliothmoon.maafw.ui.tasks

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.runner.ExecutionResult
import com.aliothmoon.maafw.runner.LiveRunMetricsAccumulator
import com.aliothmoon.maafw.runner.ParsedMetricPayload
import com.aliothmoon.maafw.runner.RunErrorCode
import com.aliothmoon.maafw.runner.RunLogTaskStatus
import com.aliothmoon.maafw.runner.StopOrigin
import com.aliothmoon.maafw.runner.TaskResult
import com.aliothmoon.maafw.telemetry.RunDiagnosticReport
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class LiveProgressFormattersTest {

    @Test
    fun `known snake_case phases map to localized string resources and unknown internal keys are hidden on user strip`() {
        assertEquals(R.string.live_phase_fish_end, livePhaseLabelResOrNull("fish_session_end"))
        assertEquals(R.string.live_phase_wait_bite, livePhaseLabelResOrNull("wait_bite"))
        assertEquals(R.string.live_phase_wait_bite, livePhaseLabelResOrNull("fishing_wait_bite"))
        assertEquals(R.string.live_phase_reel, livePhaseLabelResOrNull("reel"))
        assertEquals(R.string.live_phase_album_sync, livePhaseLabelResOrNull("album_sync_progress"))
        assertEquals(R.string.live_phase_woodcutting, livePhaseLabelResOrNull("woodcutting_progress"))
        assertNull(livePhaseLabelResOrNull("future_unmapped_phase"))

        assertTrue(isRawInternalPhaseKey("fish_session_end"))
        assertTrue(isRawInternalPhaseKey("future_unmapped_phase"))
        assertFalse(isRawInternalPhaseKey("等待咬钩"))

        val mapped = resolveLivePhaseDisplay(
            rawPhase = "fish_session_end",
            allowRawInternalKey = false,
            resolveString = { resId -> "res:$resId" },
        )
        assertEquals("res:${R.string.live_phase_fish_end}", mapped)

        // 普通任务条屏蔽未知内部 snake_case 键名，悬浮调试面板允许回显便于排障
        assertNull(
            resolveLivePhaseDisplay(
                rawPhase = "future_unmapped_phase",
                allowRawInternalKey = false,
                resolveString = { "res:$it" },
            ),
        )
        assertEquals(
            "future_unmapped_phase",
            resolveLivePhaseDisplay(
                rawPhase = "future_unmapped_phase",
                allowRawInternalKey = true,
                resolveString = { "res:$it" },
            ),
        )
        // 非 snake_case 的人工可读文案保持透传
        assertEquals(
            "自定义阶段",
            resolveLivePhaseDisplay(
                rawPhase = "自定义阶段",
                allowRawInternalKey = false,
                resolveString = { "res:$it" },
            ),
        )
    }

    @Test
    fun `non-stage side-channel metric events do not clobber active or empty phase while keeping counters`() {
        var now = 1_000L
        val acc = LiveRunMetricsAccumulator(clock = { now })
        acc.beginRun("run-phase", startedAtMs = now)

        // 空阶段时收到侧信道事件保持 phase=null、phaseStartedAtMs=0，且照常合并计数器
        now = 1_500L
        acc.mergeMetric(
            ParsedMetricPayload(
                phase = " ACCOUNT_UID ",
                counters = mapOf("casts" to 1.0),
            ),
        )
        assertNull(acc.snapshot().phase)
        assertEquals(0L, acc.snapshot().phaseStartedAtMs)
        assertEquals(1.0, acc.snapshot().counters["casts"] ?: 0.0, 1e-6)

        now = 2_000L
        acc.mergeMetric(ParsedMetricPayload(phase = "wait_bite"))
        assertEquals("wait_bite", acc.snapshot().phase)
        assertEquals(2_000L, acc.snapshot().phaseStartedAtMs)

        for (sideEvent in listOf(
            "cast_result",
            "fish_session_meta",
            "account_uid",
            "account_uid_detected",
            "harvest_session_reset",
            "redeem_account",
        )) {
            now += 500L
            acc.mergeMetric(ParsedMetricPayload(phase = sideEvent))
            assertEquals("wait_bite", acc.snapshot().phase)
            assertEquals(2_000L, acc.snapshot().phaseStartedAtMs)
        }
    }

    @Test
    fun `resolveLiveProgressVisualState prevents stale report red bleed during running and cancelled runs`() {
        // 第 1 轮失败留下的 latestReport=OUTCOME_FAILED 不得污染第 2 轮运行中状态
        val runningFresh = resolveLiveProgressVisualState(
            running = true,
            latestResult = null,
            latestReportOutcome = RunDiagnosticReport.OUTCOME_FAILED,
            metricsErrorCode = null,
            lastTaskStatus = RunLogTaskStatus.Failed,
        )
        assertEquals(RunLogTaskStatus.Running, runningFresh.status)
        assertFalse(runningFresh.isError)
        assertFalse(runningFresh.isInterrupted)
        assertNull(runningFresh.displayErrorCode)

        // 第 2 轮被取消，即使旧报告仍停在 OUTCOME_FAILED 或残留 errorCode，也必须统一为琥珀色中断而非红框+橙徽章冲突
        val cancelledWithStaleReport = resolveLiveProgressVisualState(
            running = false,
            latestResult = ExecutionResult.Cancelled(emptyList()),
            latestReportOutcome = RunDiagnosticReport.OUTCOME_FAILED,
            metricsErrorCode = "  task_cancelled ",
            lastTaskStatus = RunLogTaskStatus.Failed,
        )
        assertEquals(RunLogTaskStatus.Interrupted, cancelledWithStaleReport.status)
        assertFalse(cancelledWithStaleReport.isError)
        assertTrue(cancelledWithStaleReport.isInterrupted)
        assertNull(cancelledWithStaleReport.displayErrorCode)

        // 即使取消前曾有过非取消错误码，终态为 Cancelled 时整条进度条仍保持一致的中断语义
        val cancelledWithResidualErr = resolveLiveProgressVisualState(
            running = false,
            latestResult = ExecutionResult.Cancelled(emptyList()),
            latestReportOutcome = RunDiagnosticReport.OUTCOME_CANCELLED,
            metricsErrorCode = "LOW_STAMINA",
            lastTaskStatus = RunLogTaskStatus.Interrupted,
        )
        assertEquals(RunLogTaskStatus.Interrupted, cancelledWithResidualErr.status)
        assertFalse(cancelledWithResidualErr.isError)
        assertTrue(cancelledWithResidualErr.isInterrupted)
        assertNull(cancelledWithResidualErr.displayErrorCode)
    }

    @Test
    fun `resolveLiveProgressStripStatus treats ExecutionResult Completed as authoritative over stale lastTaskStatus`() {
        // 第 2 轮干净完成，不得因旧报告/截断日志里的 stale lastTaskStatus=Interrupted 或 Failed 而降级
        assertEquals(
            RunLogTaskStatus.Succeeded,
            resolveLiveProgressStripStatus(
                running = false,
                latestResult = ExecutionResult.Completed(listOf(TaskResult("PetitInlandLakeFishing", success = true))),
                latestReportOutcome = RunDiagnosticReport.OUTCOME_FAILED,
                metricsErrorCode = null,
                lastTaskStatus = RunLogTaskStatus.Interrupted,
            ),
        )
        // 当前轮 Completed 内包含未成功任务或非取消错误码时，准确判为 Failed
        assertEquals(
            RunLogTaskStatus.Failed,
            resolveLiveProgressStripStatus(
                running = false,
                latestResult = ExecutionResult.Completed(listOf(TaskResult("PetitInlandLakeFishing", success = false))),
                latestReportOutcome = RunDiagnosticReport.OUTCOME_OK,
                metricsErrorCode = null,
                lastTaskStatus = RunLogTaskStatus.Succeeded,
            ),
        )
        assertEquals(
            RunLogTaskStatus.Interrupted,
            resolveLiveProgressStripStatus(
                running = false,
                latestResult = ExecutionResult.Completed(
                    taskResults = listOf(TaskResult("PetitInlandLakeFishing", success = true)),
                    stopOrigin = StopOrigin.TIMEOUT,
                ),
                latestReportOutcome = RunDiagnosticReport.OUTCOME_OK,
                metricsErrorCode = null,
                lastTaskStatus = RunLogTaskStatus.Succeeded,
            ),
        )
    }

    @Test
    fun `resolveLiveProgressStripStatus covers all fallback report outcomes and error codes`() {
        assertEquals(
            RunLogTaskStatus.Failed,
            resolveLiveProgressStripStatus(
                running = false,
                latestResult = ExecutionResult.Failed(uiTextOf(R.string.tasks_status_failed)),
                latestReportOutcome = RunDiagnosticReport.OUTCOME_FAILED,
                metricsErrorCode = "AGENT_CRASH",
                lastTaskStatus = RunLogTaskStatus.Failed,
            ),
        )
        assertEquals(
            RunLogTaskStatus.Failed,
            resolveLiveProgressStripStatus(
                running = false,
                latestResult = ExecutionResult.CompletedWithFailures(emptyList()),
                latestReportOutcome = RunDiagnosticReport.OUTCOME_PARTIAL,
                metricsErrorCode = null,
                lastTaskStatus = null,
            ),
        )
        assertEquals(
            RunLogTaskStatus.Failed,
            resolveLiveProgressStripStatus(
                running = false,
                latestResult = null,
                latestReportOutcome = RunDiagnosticReport.OUTCOME_PARTIAL,
                metricsErrorCode = null,
                lastTaskStatus = null,
            ),
        )
        assertEquals(
            RunLogTaskStatus.Interrupted,
            resolveLiveProgressStripStatus(
                running = false,
                latestResult = null,
                latestReportOutcome = RunDiagnosticReport.OUTCOME_CANCELLED,
                metricsErrorCode = null,
                lastTaskStatus = null,
            ),
        )
        assertEquals(
            RunLogTaskStatus.Interrupted,
            resolveLiveProgressStripStatus(
                running = false,
                latestResult = null,
                latestReportOutcome = RunDiagnosticReport.OUTCOME_NOT_RUN,
                metricsErrorCode = null,
                lastTaskStatus = null,
            ),
        )
        assertEquals(
            RunLogTaskStatus.Failed,
            resolveLiveProgressStripStatus(
                running = false,
                latestResult = null,
                latestReportOutcome = RunDiagnosticReport.OUTCOME_OK,
                metricsErrorCode = "WHITE_SPLASH_TIMEOUT",
                lastTaskStatus = RunLogTaskStatus.Succeeded,
            ),
        )
        assertEquals(
            RunLogTaskStatus.Interrupted,
            resolveLiveProgressStripStatus(
                running = false,
                latestResult = null,
                latestReportOutcome = null,
                metricsErrorCode = RunErrorCode.TASK_CANCELLED,
                lastTaskStatus = RunLogTaskStatus.Running,
            ),
        )
        assertNull(
            resolveLiveProgressStripStatus(
                running = false,
                latestResult = null,
                latestReportOutcome = null,
                metricsErrorCode = null,
                lastTaskStatus = RunLogTaskStatus.Running,
            ),
        )
    }
}
