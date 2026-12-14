package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.i18n.UiText
import io.github.huanxin886.petitmeow.core.logging.CurrentTaskProgress
import io.github.huanxin886.petitmeow.core.logging.DisplaySnapshotSummary
import io.github.huanxin886.petitmeow.core.logging.EventOutcome
import io.github.huanxin886.petitmeow.core.logging.StructuredLogEvent

/**
 * 本轮运行日志的写口
 *
 * 挂载物与编排只认这一面：不碰 [RunLogRecorder]、不发 [RunnerEvent]、不选 [RunLogKind]。
 * 分级是外壳自己的 Info / Warning / Error，落盘与配色由实现映射。
 * 会话文件的开/关也在这里——观察者只依赖本接口，不依赖落盘实现
 */
interface RunJournal {

    suspend fun begin(plan: RunPlan, executionId: String)

    suspend fun end(executionId: String, reason: RunEndReason)

    fun note(executionId: String, level: RunNote, text: UiText)

    /** 写入控制端已判定的结构化事实；默认空实现以保持旧测试桩零破坏兼容。 */
    fun recordStructuredFact(event: StructuredLogEvent, isMetric: Boolean = false) = Unit

    /** 记录指定任务实例进入执行态（支持重试递增 taskAttempt 而不增加计划总数）。 */
    fun recordTaskStarted(
        executionId: String,
        taskInstanceId: String,
        taskAttempt: Int = 1,
        configHash: String? = null,
    ) = Unit

    /** 记录单个任务实例已判定的终态（含 BLOCKED/RESULT_MISSING/FAILED/SUCCEEDED/CANCELLED/SKIPPED）。 */
    fun recordTaskSettled(
        executionId: String,
        result: TaskResult,
        stage: String = "dispatch",
        elapsedMs: Long? = null,
        durationMs: Long? = null,
        postTimeoutInputEvidenceCount: Int? = null,
    ) = Unit

    /** 记录权威停止来源，防止业务失败触发的 PostStop 被后续取消信号覆盖。 */
    fun recordStopRequested(executionId: String, origin: StopOrigin) = Unit

    /** 更新当前任务细粒度进度（等待 HUD / 巡逻圈数 / 自定义动作步骤等）。 */
    fun updateCurrentTaskProgress(
        executionId: String,
        taskInstanceId: String?,
        progress: CurrentTaskProgress?,
    ) = Unit

    /** 同步显示与采集侧已确认摘要到权威快照。 */
    fun updateDisplaySummary(summary: DisplaySnapshotSummary) = Unit

    /** 记录无任务阶段的授权/启动尝试结果（`executionId` 可为空）。 */
    fun recordAuthFact(
        attemptId: String?,
        stage: String,
        outcome: EventOutcome,
        errorCode: String? = null,
        nextAction: String? = null,
        evidence: Map<String, String> = emptyMap(),
        eventId: String? = null,
    ) = Unit
}

/** 外壳自产行的级别；与 MXU 回调那套 [RunLogKind] 分开，避免 hook 去选 Verbose / Agent */
enum class RunNote {
    Debug,
    Info,
    Warning,
    Error,
}

fun RunJournal.debug(executionId: String, text: UiText) = note(executionId, RunNote.Debug, text)

fun RunJournal.info(executionId: String, text: UiText) = note(executionId, RunNote.Info, text)

fun RunJournal.warn(executionId: String, text: UiText) = note(executionId, RunNote.Warning, text)

fun RunJournal.error(executionId: String, text: UiText) = note(executionId, RunNote.Error, text)

/** 单测与没有落盘的调用方 */
object DiscardingRunJournal : RunJournal {
    override suspend fun begin(plan: RunPlan, executionId: String) = Unit
    override suspend fun end(executionId: String, reason: RunEndReason) = Unit
    override fun note(executionId: String, level: RunNote, text: UiText) = Unit
}
