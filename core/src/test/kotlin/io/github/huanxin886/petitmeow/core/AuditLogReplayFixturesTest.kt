package io.github.huanxin886.petitmeow.core

import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportFormatter
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportScope
import io.github.huanxin886.petitmeow.core.logging.DisplaySnapshotSummary
import io.github.huanxin886.petitmeow.core.logging.EventOutcome
import io.github.huanxin886.petitmeow.core.logging.LEGACY_SCHEMA_VERSION
import io.github.huanxin886.petitmeow.core.logging.OBSERVABILITY_UNKNOWN
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import io.github.huanxin886.petitmeow.core.logging.PlannedTaskSpec
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.StructuredLogEvent
import io.github.huanxin886.petitmeow.core.logging.TaskLifecycleStatus
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * 三起审计日志的脱敏片段重放夹具测试（不依赖本地原始 ZIP，不含设备敏感信息/UID/令牌）。
 *
 * 覆盖 `audit-2026-12-12.md`：
 * 1. `164922`（OnePlus / API 37）：无任务 `executionId=null` 授权诊断（AUTH-01）
 * 2. `143352`（黑鲨 / API 30）：Binder 已连但 27/27 NOT_RUN 与 PI 目录/日志降级区分（PI-01）
 * 3. `163851`（HBN / API 32）：HUD 300s 超时后旧日志如实呈现后续输入 vs 修复后零后续输入，且不将 IME 警告误归因为白屏（RUN-01/VD-01/VD-02）
 */
class AuditLogReplayFixturesTest {

    @Test
    fun `fixture 164922 auth without executionId exports timeline without claiming Shizuku killed`() {
        val agg = RunProgressAggregator(appSessionId = "fixture-164922", clock = { 1_765_528_908_000L })
        val events = listOf(
            StructuredLogEvent(
                schemaVersion = LEGACY_SCHEMA_VERSION,
                appSessionId = "fixture-164922",
                attemptId = "att-1",
                executionId = null,
                eventId = "164922-e1",
                source = "service_bind",
                sourceSeq = 1L,
                wallTime = "2026-12-12T16:18:43+08:00",
                stage = "auth",
                event = "session_started",
                outcome = EventOutcome.UNKNOWN,
                evidence = mapOf("bindObserved" to "false", "selfOStopCount" to "3"),
            ),
            StructuredLogEvent(
                appSessionId = "fixture-164922",
                attemptId = "att-4",
                executionId = null,
                eventId = "164922-e4",
                source = "auth",
                sourceSeq = 2L,
                wallTime = "2026-12-12T16:41:48+08:00",
                stage = "auth",
                event = "auth_binder_pending",
                outcome = EventOutcome.FAILED,
                errorCode = ObservabilityErrorCode.AUTH_BINDER_PENDING,
                evidence = mapOf("backend" to "SHIZUKU", "binderPing" to "false", "bindObserved" to "false"),
                critical = true,
            ),
        )

        agg.recordAuthAttempt(
            attemptId = "att-4",
            stage = "auth",
            outcome = EventOutcome.FAILED,
            errorCode = ObservabilityErrorCode.AUTH_BINDER_PENDING,
            evidence = events.last().evidence,
            wallTime = events.last().wallTime,
            eventId = events.last().eventId,
        )

        val snap = agg.currentSnapshot()
        assertNull(snap.executionId)
        assertEquals(ObservabilityErrorCode.AUTH_BINDER_PENDING, snap.primaryFailure?.errorCode)

        val summary = DiagnosticExportFormatter.renderSummaryText(
            scope = DiagnosticExportScope.AuthAndBoot,
            snapshot = snap,
            events = events,
            health = snap.diagnosticsHealth,
        )
        assertTrue(summary.contains("execution_id: null"))
        assertTrue(summary.contains("AUTH_BINDER_PENDING"))
        assertTrue(summary.contains("event_count: 2"))
        // 严禁在无证据时把原因臆断为 Shizuku 被杀
        assertFalse(summary.lowercase().contains("shizuku killed"))
    }

    @Test
    fun `fixture 143352 distinguishes missing legacy errno, PI_ROOT_UNAVAILABLE, and degradable LOG_DIR_UNWRITABLE`() {
        val agg = RunProgressAggregator(appSessionId = "fixture-143352", clock = { 1_765_520_881_000L })

        // 旧日志回放：Binder 已连，setup 返回 false，原始 errno 未知（不得写 0 或猜测 EACCES）
        agg.beginRun(
            executionId = "143352-legacy-round-1",
            plannedTasks = listOf(PlannedTaskSpec("t-1", "PetitCoastalFishing", "Coastal Patrol")),
        )
        val legacyNotRun = agg.endRun(
            executionId = "143352-legacy-round-1",
            requestedOutcome = SessionOutcome.NOT_RUN,
            eventId = "143352-e1",
            stage = "setup",
            errorCode = ObservabilityErrorCode.PI_ROOT_UNAVAILABLE,
            evidence = mapOf("binderConnected" to "true", "remoteErrno" to OBSERVABILITY_UNKNOWN),
            wallTime = "2026-12-12T14:08:01+08:00",
        )
        assertEquals(SessionOutcome.NOT_RUN, legacyNotRun.sessionOutcome)
        assertEquals(OBSERVABILITY_UNKNOWN, legacyNotRun.primaryFailure?.evidence?.get("remoteErrno"))

        // 新诊断：仅日志目录不可写属于可降级（LOG_DIR_UNWRITABLE），绝不锁定为 PI 初始化失败
        agg.beginRun(
            executionId = "143352-v2-log-degraded",
            plannedTasks = listOf(PlannedTaskSpec("t-1", "PetitCoastalFishing", "Coastal Patrol")),
        )
        agg.onTaskStarted("143352-v2-log-degraded", "t-1", taskAttempt = 1)
        agg.onTaskSettled(
            executionId = "143352-v2-log-degraded",
            taskInstanceId = "t-1",
            taskAttempt = 1,
            status = TaskLifecycleStatus.SUCCEEDED,
            eventId = "143352-v2-ok",
            evidence = mapOf("logDirWarning" to ObservabilityErrorCode.LOG_DIR_UNWRITABLE),
        )
        val degradedOk = agg.endRun(
            executionId = "143352-v2-log-degraded",
            requestedOutcome = SessionOutcome.COMPLETED,
            errorCode = ObservabilityErrorCode.LOG_DIR_UNWRITABLE,
        )
        assertEquals(SessionOutcome.COMPLETED, degradedOk.sessionOutcome)
        assertNull("LOG_DIR_UNWRITABLE must not set primary failure", degradedOk.primaryFailure)
    }

    @Test
    fun `fixture 163851 legacy replay truthfully reports post-timeout inputs while fixed replay verifies zero inputs`() {
        // 1. 旧日志（正式版 0.3.4）回放：300s HUD 超时后仍有 70 次输入回调（27 down + 27 up + 16 swipe）
        val legacyAgg = RunProgressAggregator(appSessionId = "fixture-163851-legacy", clock = { 1_765_526_840_000L })
        legacyAgg.beginRun(
            executionId = "163851-round-1",
            plannedTasks = listOf(
                PlannedTaskSpec("start-1", "PetitStartApp", "Start Game", providesWorldReady = true),
                PlannedTaskSpec("patrol-1", "PetitCoastalFishing", "Coastal Patrol", requiresWorldReady = true),
            ),
        )
        legacyAgg.onTaskStarted("163851-round-1", "start-1", taskAttempt = 1)
        legacyAgg.onTaskSettled(
            executionId = "163851-round-1",
            taskInstanceId = "start-1",
            taskAttempt = 1,
            status = TaskLifecycleStatus.FAILED,
            eventId = "163851-r1-timeout",
            stage = "world_ready",
            errorCode = ObservabilityErrorCode.WORLD_HUD_TIMEOUT,
            evidence = mapOf(
                "framework" to "SUCCEEDED",
                "hudConfirmed" to "false",
                "lastStage" to "title_enter",
                "timeoutMs" to "300000",
                "postTimeoutTouchDown" to "27",
                "postTimeoutTouchUp" to "27",
                "postTimeoutSwipe" to "16",
            ),
            wallTime = "2026-12-12T16:07:20+08:00",
            postTimeoutInputEvidenceCount = 70,
        )
        val legacyEnded = legacyAgg.endRun("163851-round-1", SessionOutcome.FAILED)
        val legacySummary = DiagnosticExportFormatter.renderSummaryText(
            scope = DiagnosticExportScope.Session("163851-round-1"),
            snapshot = legacyEnded,
            events = emptyList(),
            health = legacyEnded.diagnosticsHealth,
        )
        assertTrue(legacySummary.contains("post_timeout_inputs: 70 (post_timeout_inputs_detected)"))
        assertFalse(
            "Legacy replay MUST NOT falsely claim zero subsequent inputs",
            legacySummary.contains("verified_no_subsequent_input"),
        )

        // 2. 修复后 v2 回放：外层 SUCCEEDED 但 HUD 超时 -> 后继 patrol 标 BLOCKED，零后续输入
        val fixedAgg = RunProgressAggregator(appSessionId = "fixture-163851-fixed", clock = { 1_765_526_840_000L })
        fixedAgg.updateDisplaySummary(
            DisplaySnapshotSummary(
                displayId = 2,
                displayGeneration = 1L,
                frameId = null,
                frameAgeMs = null,
                requestedSize = "1280x720",
                actualSize = "1280x720",
                readyForBusinessInput = false,
                errorCode = ObservabilityErrorCode.CAPTURE_STALE,
            ),
        )
        fixedAgg.beginRun(
            executionId = "163851-fixed-round",
            plannedTasks = listOf(
                PlannedTaskSpec("start-1", "PetitStartApp", "Start Game", providesWorldReady = true),
                PlannedTaskSpec("patrol-1", "PetitCoastalFishing", "Coastal Patrol", requiresWorldReady = true),
            ),
        )
        fixedAgg.onTaskStarted("163851-fixed-round", "start-1", taskAttempt = 1)
        fixedAgg.onTaskSettled(
            executionId = "163851-fixed-round",
            taskInstanceId = "start-1",
            taskAttempt = 1,
            status = TaskLifecycleStatus.FAILED,
            eventId = "fixed-timeout",
            stage = "world_ready",
            errorCode = ObservabilityErrorCode.WORLD_HUD_TIMEOUT,
            evidence = mapOf(
                "framework" to "SUCCEEDED",
                "hudConfirmed" to "false",
                "timeoutMs" to "300000",
                "imePolicyWarning" to ObservabilityErrorCode.IME_POLICY_UNTRUSTED_SKIPPED,
            ),
            postTimeoutInputEvidenceCount = 0,
        )
        fixedAgg.onTaskSettled(
            executionId = "163851-fixed-round",
            taskInstanceId = "patrol-1",
            taskAttempt = 0,
            status = TaskLifecycleStatus.BLOCKED,
            eventId = "fixed-blocked",
            stage = "dispatch",
            errorCode = ObservabilityErrorCode.DEPENDENCY_NOT_READY,
            causeEventId = "fixed-timeout",
        )
        val fixedEnded = fixedAgg.endRun("163851-fixed-round", SessionOutcome.FAILED)
        val fixedSummary = DiagnosticExportFormatter.renderSummaryText(
            scope = DiagnosticExportScope.CurrentRun,
            snapshot = fixedEnded,
            events = emptyList(),
            health = fixedEnded.diagnosticsHealth,
        )
        assertEquals(ObservabilityErrorCode.WORLD_HUD_TIMEOUT, fixedEnded.primaryFailure?.errorCode)
        assertTrue(fixedSummary.contains("post_timeout_inputs: 0 (verified_no_subsequent_input)"))
        assertTrue(fixedSummary.contains("status=BLOCKED"))
        assertTrue(fixedSummary.contains("cause_event_id=fixed-timeout"))
    }
}
