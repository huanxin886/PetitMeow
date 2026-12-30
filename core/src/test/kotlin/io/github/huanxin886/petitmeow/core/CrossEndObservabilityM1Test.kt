package io.github.huanxin886.petitmeow.core

import io.github.huanxin886.petitmeow.core.logging.AndroidSqliteLogBackend
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.CrossEndErrorCodes
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportFormatter
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportScope
import io.github.huanxin886.petitmeow.core.logging.DiagnosticsHealth
import io.github.huanxin886.petitmeow.core.logging.ErrorRetryPolicy
import io.github.huanxin886.petitmeow.core.logging.EventOutcome
import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogQueryFilter
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import io.github.huanxin886.petitmeow.core.logging.PlannedTaskSpec
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.logging.StructuredEventFilter
import io.github.huanxin886.petitmeow.core.logging.StructuredLogEvent
import io.github.huanxin886.petitmeow.core.logging.StructuredSqliteLogBackend
import io.github.huanxin886.petitmeow.core.logging.TaskLifecycleStatus
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * M1 跨端同源观测协议核心单测：
 * 1. 验证全部新增 `ENV_*` / `MODEL_*` / `PERCEPTION_*` / `GUARD_*` / `STORAGE_IO_FAILED` / `TASK_*` 错误码注册及向后兼容；
 * 2. 验证 `StructuredLogEvent.repeatCount` 在 `SingleWriterLogStore` 中的持久化/查询往返；
 * 3. 验证 `DiagnosticExportFormatter` 对高频重复错误输出可读聚合计数 `(xN)` 且完成隐私脱敏。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class CrossEndObservabilityM1Test {

    private class FakeStructuredSqliteBackend : StructuredSqliteLogBackend {
        val structured = mutableListOf<StructuredLogEvent>()
        val snapshots = linkedMapOf<String, AuthoritativeRunSnapshot>()

        override fun initializeSchema() = Unit
        override fun schemaVersion(): Int = 2
        override fun insertBatch(events: List<LogEvent>) = Unit
        override fun query(filter: LogQueryFilter): List<LogEvent> = emptyList()
        override fun pruneOldestBeyond(maxRows: Int): Int = 0
        override fun countAll(): Int = 0

        override fun insertStructuredBatch(events: List<StructuredLogEvent>) {
            for (e in events) {
                if (structured.none { it.eventId == e.eventId }) {
                    val persistedEvidence = AndroidSqliteLogBackend.mergeRepeatCountEvidence(e.evidence, e.repeatCount)
                    structured += e.copy(
                        evidence = persistedEvidence,
                        repeatCount = AndroidSqliteLogBackend.decodeRepeatCountFromEvidence(persistedEvidence),
                    )
                }
            }
        }

        override fun queryStructured(filter: StructuredEventFilter): List<StructuredLogEvent> =
            structured
                .filter { filter.executionId == null || it.executionId == filter.executionId }
                .filter { filter.errorCode == null || it.errorCode == filter.errorCode }
                .take(filter.limit)

        override fun pruneStructuredBeyond(maxRows: Int): Int = 0
        override fun countStructured(): Int = structured.size
        override fun upsertSessionSnapshot(snapshot: AuthoritativeRunSnapshot) {
            val key = snapshot.executionId ?: "app:${snapshot.appSessionId}"
            snapshots[key] = snapshot
        }

        override fun queryUnclosedSessionSnapshots(excludeAppSessionId: String): List<AuthoritativeRunSnapshot> = emptyList()
        override fun queryLatestSnapshot(executionId: String?, onlyFailed: Boolean): AuthoritativeRunSnapshot? =
            executionId?.let { snapshots[it] } ?: snapshots.values.lastOrNull()

        override fun close() = Unit
    }

    @Test
    fun `all M1 cross-end hierarchical error codes are registered alongside legacy and M0 codes`() {
        val expectedNewCodes = listOf(
            ObservabilityErrorCode.ENV_RESOURCE_MISSING,
            ObservabilityErrorCode.ENV_RUNTIME_UNAVAILABLE,
            ObservabilityErrorCode.MODEL_FILE_MISSING,
            ObservabilityErrorCode.MODEL_LOAD_FAILED,
            ObservabilityErrorCode.MODEL_SHAPE_MISMATCH,
            ObservabilityErrorCode.MODEL_INFER_FAILED,
            ObservabilityErrorCode.MODEL_INFER_SLOW,
            ObservabilityErrorCode.MODEL_EP_FALLBACK,
            ObservabilityErrorCode.MODEL_EP_CIRCUIT_OPEN,
            ObservabilityErrorCode.PERCEPTION_EMPTY_FRAME,
            ObservabilityErrorCode.PERCEPTION_STALE_FRAME,
            ObservabilityErrorCode.PERCEPTION_OCR_FAILED,
            ObservabilityErrorCode.GUARD_NETWORK_CIRCUIT_OPEN,
            ObservabilityErrorCode.GUARD_PAYMENT_RISK_BLOCKED,
            ObservabilityErrorCode.GUARD_OVERLAY_TIMEOUT,
            ObservabilityErrorCode.GUARD_EAT_BLOCKED,
            ObservabilityErrorCode.GUARD_TOOL_BROKEN,
            ObservabilityErrorCode.GUARD_BAIT_EXHAUSTED,
            ObservabilityErrorCode.STORAGE_IO_FAILED,
            ObservabilityErrorCode.TASK_INVALID_CONFIG,
            ObservabilityErrorCode.TASK_TIMEOUT,
            ObservabilityErrorCode.TASK_CANCELLED,
            ObservabilityErrorCode.TASK_PRECONDITION_FAILED,
            ObservabilityErrorCode.TASK_INTERNAL_ERROR,
        )

        assertEquals(CrossEndErrorCodes.observabilityCatalogEntries().size, expectedNewCodes.size)
        for (code in expectedNewCodes) {
            val meta = ObservabilityErrorCode.lookup(code)
            assertNotNull("Missing cross-end error code meta for $code", meta)
            assertEquals(code, meta!!.code)
            assertTrue("userHintKey blank for $code", meta.userHintKey.isNotBlank())
            assertTrue("nextActionKey blank for $code", meta.nextActionKey.isNotBlank())

            val resolved = ObservabilityErrorCode.describe(code)
            assertTrue("describe() must mark $code as known", resolved.known)
            assertEquals(meta.module, resolved.module)
        }

        // 仅告警/降级类错误码允许继续执行，硬故障绝不可归类为仅降级
        assertTrue(ObservabilityErrorCode.isDegradableOnly(ObservabilityErrorCode.MODEL_INFER_SLOW))
        assertTrue(ObservabilityErrorCode.isDegradableOnly(ObservabilityErrorCode.MODEL_EP_FALLBACK))
        assertTrue(ObservabilityErrorCode.isDegradableOnly(ObservabilityErrorCode.MODEL_EP_CIRCUIT_OPEN))
        assertFalse(ObservabilityErrorCode.isDegradableOnly(ObservabilityErrorCode.MODEL_LOAD_FAILED))
        assertFalse(ObservabilityErrorCode.isDegradableOnly(ObservabilityErrorCode.MODEL_INFER_FAILED))
        assertFalse(ObservabilityErrorCode.isDegradableOnly(ObservabilityErrorCode.GUARD_PAYMENT_RISK_BLOCKED))
        assertFalse(ObservabilityErrorCode.isDegradableOnly(ObservabilityErrorCode.GUARD_TOOL_BROKEN))
        assertEquals(ErrorRetryPolicy.NO_RETRY, ObservabilityErrorCode.lookup(ObservabilityErrorCode.MODEL_SHAPE_MISMATCH)?.retryPolicy)

        // 历史错误码与 M0 STORAGE_* 保持 100% 兼容
        assertNotNull(ObservabilityErrorCode.lookup(ObservabilityErrorCode.WORLD_HUD_TIMEOUT))
        assertNotNull(ObservabilityErrorCode.lookup(ObservabilityErrorCode.RESULT_MISSING))
        assertNotNull(ObservabilityErrorCode.lookup(ObservabilityErrorCode.STORAGE_DUAL_CORRUPTION))
        assertNotNull(ObservabilityErrorCode.lookup(ObservabilityErrorCode.STORAGE_IO_WRITE_FAILED))

        // 应用拉起细分错误码须全部注册为 known，防止回落 obs_err_unknown
        for (appStartCode in listOf(
            ObservabilityErrorCode.APP_START_PACKAGE_NOT_FOUND,
            ObservabilityErrorCode.APP_START_ACTIVITY_FAILED,
            ObservabilityErrorCode.APP_START_PIN_FAILED,
            ObservabilityErrorCode.APP_START_PROCESS_DEAD,
        )) {
            val desc = ObservabilityErrorCode.describe(appStartCode)
            assertTrue("describe() must mark $appStartCode as known", desc.known)
            assertEquals("app_start", desc.stage)
            assertTrue("userHintKey blank for $appStartCode", desc.userHintKey.isNotBlank())
        }
        assertEquals(
            "obs_err_app_start_package_not_found",
            ObservabilityErrorCode.describe(ObservabilityErrorCode.APP_START_PACKAGE_NOT_FOUND).userHintKey,
        )
        assertEquals(
            "obs_err_app_start_activity_failed",
            ObservabilityErrorCode.describe(ObservabilityErrorCode.APP_START_ACTIVITY_FAILED).userHintKey,
        )
    }

    @Test
    fun `structured event repeatCount persists through log store and renders aggregated suffix in summary`() = runTest {
        val backend = FakeStructuredSqliteBackend()
        val store = SingleWriterLogStore(
            backend = backend,
            baseDispatcher = StandardTestDispatcher(testScheduler),
            appSessionId = "app-m1-1",
        )
        val aggregator = RunProgressAggregator(appSessionId = "app-m1-1", clock = { 1_766_000_000_000L })
        aggregator.beginRun(
            executionId = "exec-m1-1",
            attemptId = "att-m1-1",
            plannedTasks = listOf(
                PlannedTaskSpec("fish-1", "PetitCoastalFishing", "Coastal Fishing", requiresWorldReady = true),
            ),
        )
        aggregator.onTaskStarted("exec-m1-1", "fish-1", taskAttempt = 1)
        val evidence = mapOf(
            "action" to "PetitCoastalFishing",
            "maturity" to "stable",
            "detail" to "ort infer timeout uid=12345678",
            "repeat_count" to "12",
        )
        aggregator.onTaskSettled(
            executionId = "exec-m1-1",
            taskInstanceId = "fish-1",
            taskAttempt = 1,
            status = TaskLifecycleStatus.FAILED,
            eventId = "ev-fish-infer-1",
            stage = "bite_detect",
            errorCode = ObservabilityErrorCode.MODEL_INFER_FAILED,
            evidence = evidence,
        )
        val snapshot = aggregator.endRun("exec-m1-1", SessionOutcome.FAILED)

        val event = StructuredLogEvent(
            appSessionId = "app-m1-1",
            executionId = "exec-m1-1",
            taskInstanceId = "fish-1",
            taskAttempt = 1,
            eventId = "ev-fish-infer-1",
            source = "runner",
            sourceSeq = 1L,
            wallTime = "2026-12-19T10:00:00Z",
            wallTimeEpochMs = 1_766_000_000_000L,
            stage = "bite_detect",
            event = "task_ended",
            outcome = EventOutcome.FAILED,
            errorCode = ObservabilityErrorCode.MODEL_INFER_FAILED,
            evidence = evidence,
            repeatCount = 12,
            critical = true,
        )
        val appended = store.appendStructured(event)
        assertTrue(appended.accepted)

        val queried = store.queryStructured(StructuredEventFilter(executionId = "exec-m1-1"))
        assertEquals(1, queried.size)
        assertEquals(12, queried.single().repeatCount)
        assertEquals(12, queried.single().effectiveRepeatCount())
        assertFalse(queried.single().evidence["detail"].orEmpty().contains("12345678"))

        val summary = DiagnosticExportFormatter.renderSummaryText(
            scope = DiagnosticExportScope.CurrentRun,
            snapshot = snapshot,
            events = queried,
            health = DiagnosticsHealth(),
        )
        assertTrue("Primary failure must display (x12): $summary", summary.contains("error_code: MODEL_INFER_FAILED (x12)"))
        assertTrue("Queue line must display (x12): $summary", summary.contains("error_code=MODEL_INFER_FAILED (x12)"))
        assertTrue("Aggregated Errors section must be rendered: $summary", summary.contains("[Aggregated Errors]"))
        assertTrue("Aggregated line must include stage and count: $summary", summary.contains("[bite_detect] task_ended error_code=MODEL_INFER_FAILED (x12)"))
        assertFalse("Summary must redact UID: $summary", summary.contains("12345678"))

        // repeatCount 为 null 或 1 时绝不附加 (x1) 或 [Aggregated Errors]
        assertEquals("", DiagnosticExportFormatter.formatRepeatSuffix(null))
        assertEquals("", DiagnosticExportFormatter.formatRepeatSuffix(1))
        assertEquals(" (x12)", DiagnosticExportFormatter.formatRepeatSuffix(12))
        val singleEvent = event.copy(eventId = "ev-single", repeatCount = 1, evidence = mapOf("action" to "PetitClaimMail"))
        assertNull(singleEvent.effectiveRepeatCount())
        val plainSummary = DiagnosticExportFormatter.renderSummaryText(
            scope = DiagnosticExportScope.CurrentRun,
            snapshot = snapshot.copy(primaryFailure = null, tasks = emptyList()),
            events = listOf(singleEvent),
            health = DiagnosticsHealth(),
        )
        assertFalse(plainSummary.contains("[Aggregated Errors]"))
        assertFalse(plainSummary.contains("(x1)"))
        store.close()
    }

    @Test
    fun `AndroidSqliteLogBackend repeatCount codec handles dirty values, maxOf, overflow, negative fallback, and multiline detail`() {
        // 1. 直接验证生产编解码函数：覆写非数字/<=1/溢出脏值，合法较大值取 maxOf
        val overwrittenDirty = AndroidSqliteLogBackend.mergeRepeatCountEvidence(
            evidence = mapOf("repeat_count" to "abc", "action" to "PetitCoastalFishing"),
            repeatCount = 12,
        )
        assertEquals("12", overwrittenDirty["repeat_count"])
        assertEquals(12, AndroidSqliteLogBackend.decodeRepeatCountFromEvidence(overwrittenDirty))

        val overwrittenOne = AndroidSqliteLogBackend.mergeRepeatCountEvidence(
            evidence = mapOf("repeat_count" to "1"),
            repeatCount = 5,
        )
        assertEquals("5", overwrittenOne["repeat_count"])

        val preservedHigher = AndroidSqliteLogBackend.mergeRepeatCountEvidence(
            evidence = mapOf("repeat_count" to "20"),
            repeatCount = 12,
        )
        assertEquals("20", preservedHigher["repeat_count"])
        assertEquals(20, AndroidSqliteLogBackend.decodeRepeatCountFromEvidence(preservedHigher))

        assertNull(AndroidSqliteLogBackend.decodeRepeatCountFromEvidence(mapOf("repeat_count" to "0")))
        assertNull(AndroidSqliteLogBackend.decodeRepeatCountFromEvidence(mapOf("repeat_count" to "-7")))
        assertNull(AndroidSqliteLogBackend.decodeRepeatCountFromEvidence(mapOf("repeat_count" to "999999999999999")))
        assertNull(AndroidSqliteLogBackend.decodeRepeatCountFromEvidence(mapOf("repeat_count" to "bad")))

        // 2. StructuredLogEvent.effectiveRepeatCount 在 repeatCount <= 1（0/负值）时正确回退至 evidence["repeat_count"]
        val fallbackEvent = StructuredLogEvent(
            appSessionId = "app-m1-2",
            executionId = "exec-m1-2",
            eventId = "ev-neg-fallback",
            source = "runner",
            wallTime = "2026-12-19T10:05:00Z",
            stage = "bite_detect",
            event = "task_ended",
            errorCode = ObservabilityErrorCode.MODEL_INFER_FAILED,
            evidence = mapOf("repeat_count" to "7", "detail" to "line1\r\nline2\nuid=98765432"),
            repeatCount = -3,
            critical = true,
        )
        assertEquals(7, fallbackEvent.effectiveRepeatCount())
        assertEquals(7, fallbackEvent.copy(repeatCount = 0).effectiveRepeatCount())

        // 3. DiagnosticExportFormatter 规范化含换行的 detail 为单行并完成脱敏
        val aggregator = RunProgressAggregator(appSessionId = "app-m1-2", clock = { 1_766_000_000_000L })
        val summary = DiagnosticExportFormatter.renderSummaryText(
            scope = DiagnosticExportScope.CurrentRun,
            snapshot = aggregator.currentSnapshot(),
            events = listOf(fallbackEvent),
            health = DiagnosticsHealth(),
        )
        val aggLine = summary.lineSequence().firstOrNull { it.startsWith("- [bite_detect]") }
        assertNotNull("Expected single-line aggregated entry: $summary", aggLine)
        assertTrue(aggLine!!.contains("error_code=MODEL_INFER_FAILED (x7)"))
        assertTrue(aggLine.contains("detail=line1 line2"))
        assertFalse(aggLine.contains("98765432"))
    }

    @Test
    fun `DiagnosticExportFormatter renders redacted Model Execution Provider section for EP fallback and circuit open`() {
        val aggregator = RunProgressAggregator(appSessionId = "app-m2-ep", clock = { 1_766_100_000_000L })
        aggregator.beginRun(
            executionId = "exec-m2-ep",
            attemptId = "att-m2-ep",
            plannedTasks = listOf(PlannedTaskSpec("wood-1", "PetitAutoWoodcutting", "Woodcutting")),
        )
        aggregator.onTaskStarted("exec-m2-ep", "wood-1", taskAttempt = 1)
        aggregator.onTaskSettled(
            executionId = "exec-m2-ep",
            taskInstanceId = "wood-1",
            taskAttempt = 1,
            status = TaskLifecycleStatus.SUCCEEDED,
            eventId = "ev-wood-1",
            stage = "model_probe",
            evidence = mapOf(
                "degradedErrorCode" to ObservabilityErrorCode.MODEL_EP_FALLBACK,
                "requested_ep" to "nnapi",
                "actual_ep" to "xnnpack",
                "detail" to "probe diff > 0.05",
            ),
        )
        val snap = aggregator.endRun("exec-m2-ep", SessionOutcome.COMPLETED)
        val circuitEvent = StructuredLogEvent(
            appSessionId = "app-m2-ep",
            executionId = "exec-m2-ep",
            eventId = "ev-ep-open",
            source = "agent",
            wallTime = "2026-12-19T12:10:00Z",
            stage = "model",
            event = "ep_circuit_open",
            outcome = EventOutcome.DEGRADED,
            errorCode = ObservabilityErrorCode.MODEL_EP_CIRCUIT_OPEN,
            evidence = mapOf(
                "model" to "fish_det",
                "requested_ep" to "nnapi",
                "actual_ep" to "xnnpack",
                "detail" to "consecutive failures\nuid=11223344",
            ),
            repeatCount = 4,
        )
        val summary = DiagnosticExportFormatter.renderSummaryText(
            scope = DiagnosticExportScope.CurrentRun,
            snapshot = snap,
            events = listOf(circuitEvent),
            health = DiagnosticsHealth(),
        )
        assertTrue(summary.contains("[Model Execution Provider]"))
        assertTrue(summary.contains("[model] MODEL_EP_CIRCUIT_OPEN (x4) model=fish_det requested_ep=nnapi actual_ep=xnnpack"))
        assertTrue(summary.contains("[PetitAutoWoodcutting] MODEL_EP_FALLBACK requested_ep=nnapi actual_ep=xnnpack detail=probe diff > 0.05"))
        assertFalse(summary.contains("11223344"))

        // 普通带 active_ep 的状态事件（无错误码）绝不可因 coveredTask 跳过同任务真正的 MODEL_EP_FALLBACK
        val statusOnlySameTaskEvent = StructuredLogEvent(
            appSessionId = "app-m2-ep",
            executionId = "exec-m2-ep",
            taskInstanceId = "wood-1",
            taskAttempt = 1,
            eventId = "ev-wood-status-only",
            source = "agent",
            wallTime = "2026-12-19T12:09:00Z",
            stage = "model_probe",
            event = "model_ep_summary",
            outcome = EventOutcome.RUNNING,
            errorCode = null,
            evidence = mapOf(
                "model" to "chop_tile_seg",
                "active_ep" to "xnnpack",
            ),
        )
        val mergedSummary = DiagnosticExportFormatter.renderSummaryText(
            scope = DiagnosticExportScope.CurrentRun,
            snapshot = snap,
            events = listOf(statusOnlySameTaskEvent),
            health = DiagnosticsHealth(),
        )
        assertTrue(
            "Status-only event with active_ep must appear: $mergedSummary",
            mergedSummary.contains("[model_probe] model=chop_tile_seg actual_ep=xnnpack"),
        )
        assertTrue(
            "Status-only event must NOT hide task's MODEL_EP_FALLBACK: $mergedSummary",
            mergedSummary.contains("[PetitAutoWoodcutting] MODEL_EP_FALLBACK requested_ep=nnapi actual_ep=xnnpack detail=probe diff > 0.05"),
        )
    }
}
