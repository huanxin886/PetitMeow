package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.project.ZipSafety
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import java.io.File
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit

/**
 * Agent <-> Runner 权威任务结果通道：
 *
 * 主通道：Runner 派发前原子写入 `active_task.json`，Agent 结束前原子写入 `res_<exec>_<inst>_<attempt>.json`；
 * 兜底通道：磁盘不可写时，由 Runner 的直接输出泵截获 `@@PETIT:TASK_RESULT@@ <json>`（绝不经过 DROP_OLDEST 流），
 * 并通过受限 CountDownLatch（<= 150ms）立即唤醒读取。
 */
class AgentResultChannel(
    private val resultDir: File,
) {
    private data class ResultKey(
        val executionId: String,
        val taskInstanceId: String,
        val taskAttempt: Int,
    )

    private data class ActiveScope(
        val descriptor: ActiveTaskDescriptorWire,
        val allowUnscopedBinding: Boolean,
    )

    private val memoryReceipts = ConcurrentHashMap<ResultKey, AgentTaskResultWire>()
    private val waiters = ConcurrentHashMap<ResultKey, CountDownLatch>()
    private val activeTaskLock = Any()
    private var activeScope: ActiveScope? = null
    private val completedActionsByExecution = LinkedHashMap<String, MutableSet<String>>()

    fun directoryPath(): String = resultDir.absolutePath

    fun ensureReadyAndPrune() {
        runCatching {
            if (!resultDir.isDirectory) resultDir.mkdirs()
            val files = resultDir.listFiles()
                ?.filter {
                    it.isFile &&
                        it.name.endsWith(".json") &&
                        it.name != ACTIVE_TASK_FILE &&
                        it.name != STOP_SIGNAL_FILE
                }
                ?.sortedByDescending { it.lastModified() }
                .orEmpty()
            if (files.size > MAX_RETAINED_RESULT_FILES) {
                files.drop(MAX_RETAINED_RESULT_FILES).forEach { runCatching { it.delete() } }
            }
        }
    }

    /** 投递单任务前写入原子 active_task.json 并清除同名旧回执。 */
    fun prepareForTask(
        executionId: String,
        taskInstanceId: String,
        taskAttempt: Int,
        displayGeneration: Long,
        taskName: String,
        entry: String,
    ): File? {
        val key = ResultKey(executionId, taskInstanceId, taskAttempt)
        memoryReceipts.remove(key)
        waiters[key] = CountDownLatch(1)

        val fileName = safeResultFileName(executionId, taskInstanceId, taskAttempt)
        val resultFile = resolveSafeChild(fileName) ?: return null
        runCatching { if (resultFile.exists()) resultFile.delete() }
        clearStopSignal()

        val descriptor = ActiveTaskDescriptorWire(
            executionId = executionId,
            taskInstanceId = taskInstanceId,
            taskAttempt = taskAttempt,
            displayGeneration = displayGeneration,
            taskName = taskName,
            entry = entry,
            resultFile = fileName,
        )
        synchronized(activeTaskLock) {
            activeScope?.descriptor?.let { prev ->
                recordCompletedActionLocked(prev)
            }
            val completedInExec = completedActionsByExecution[executionId].orEmpty()
            val normEntry = entry.trim().lowercase()
            val normName = taskName.trim().lowercase()
            val seenBefore = (normEntry.isNotEmpty() && normEntry in completedInExec) ||
                (normName.isNotEmpty() && normName in completedInExec)
            activeScope = ActiveScope(
                descriptor = descriptor,
                allowUnscopedBinding = !seenBefore,
            )
        }
        runCatching {
            val target = resolveSafeChild(ACTIVE_TASK_FILE) ?: return resultFile
            AtomicFileStore.writeTextAtomicOrThrow(
                target = target,
                content = runPlanWireJson.encodeToString(descriptor),
                maintainBackup = false,
            )
        }
        return resultFile
    }

    /** 在 MaaTaskerPostStop 前原子落盘停止来源，避免 Agent 将守护熔断/业务失败误报为用户取消。 */
    fun writeStopSignal(
        executionId: String,
        stopOrigin: String,
        errorCode: String,
        reason: String = "",
    ) {
        val signal = StopSignalWire(
            executionId = executionId,
            stopOrigin = stopOrigin,
            errorCode = errorCode,
            reason = reason,
        )
        runCatching {
            val target = resolveSafeChild(STOP_SIGNAL_FILE) ?: return
            AtomicFileStore.writeTextAtomicOrThrow(
                target = target,
                content = runPlanWireJson.encodeToString(signal),
                maintainBackup = false,
            )
        }
    }

    /** 清理本轮停止归因文件，防止跨任务/跨轮次残留。 */
    fun clearStopSignal() {
        runCatching {
            val target = resolveSafeChild(STOP_SIGNAL_FILE) ?: return
            if (target.exists()) target.delete()
        }
    }

    /** 由 Agent stdout 泵线程直接调用，拦截全任务结构化回执行并执行幂等去重（绝不经 DROP_OLDEST _events）。 */
    fun onDirectAgentOutput(chunk: String) {
        if (!chunk.contains(TASK_RESULT_PREFIX)) return
        chunk.lineSequence().forEach { rawLine ->
            val trimmed = rawLine.trim()
            if (!trimmed.startsWith(TASK_RESULT_PREFIX)) return@forEach
            val payload = trimmed.removePrefix(TASK_RESULT_PREFIX).trim()
            if (payload.isEmpty()) return@forEach
            val parsed = AgentTaskResultParser.parseJson(payload) ?: return@forEach
            val (bound, expectedGen) = synchronized(activeTaskLock) {
                val scope = activeScope
                val resolved = AgentTaskResultParser.bindToActiveTask(
                    parsed = parsed,
                    activeTask = scope?.descriptor,
                    allowUnscopedBinding = scope?.allowUnscopedBinding ?: false,
                ) ?: return@synchronized (null to 0L)
                val gen = scope?.descriptor?.takeIf {
                    it.executionId == resolved.executionId &&
                        it.taskInstanceId == resolved.taskInstanceId &&
                        it.taskAttempt == resolved.taskAttempt
                }?.displayGeneration ?: 0L
                resolved to gen
            }
            if (bound == null) return@forEach
            val key = ResultKey(bound.executionId, bound.taskInstanceId, bound.taskAttempt)
            if (expectedGen > 0L && bound.displayGeneration != expectedGen) {
                return@forEach
            }
            memoryReceipts.compute(key) { _, prev ->
                AgentTaskResultParser.chooseMoreSpecificReceipt(prev, bound)
            }
            waiters[key]?.countDown()
        }
    }

    /**
     * MaaTaskerWait 返回后同步查询结果：
     * 1. 读取原子落盘结果文件与内存直通回执，先严格按 `(executionId, taskInstanceId, taskAttempt, displayGeneration)`
     *    过滤错作用域/过期候选，再按语义优先级与具体度幂等合并（优先保留细粒度硬失败）；
     * 2. 若仍缺失且 [awaitIfMissing] 为真，在受限 [maxWaitMs] 内等待回执到达。
     */
    fun readReceipt(
        executionId: String,
        taskInstanceId: String,
        taskAttempt: Int,
        resultFile: File?,
        awaitIfMissing: Boolean,
        maxWaitMs: Long = DEFAULT_RECEIPT_WAIT_MS,
        expectedDisplayGeneration: Long = 0L,
    ): AgentTaskResultWire? {
        val key = ResultKey(executionId, taskInstanceId, taskAttempt)
        val scope = synchronized(activeTaskLock) { activeScope }
        val effectiveGen = when {
            expectedDisplayGeneration > 0L -> expectedDisplayGeneration
            scope != null &&
                scope.descriptor.executionId == executionId &&
                scope.descriptor.taskInstanceId == taskInstanceId &&
                scope.descriptor.taskAttempt == taskAttempt -> scope.descriptor.displayGeneration
            else -> 0L
        }
        try {
            combinedReceipt(resultFile, key, effectiveGen, scope)?.let { return it }
            if (awaitIfMissing && maxWaitMs > 0L) {
                waiters[key]?.await(maxWaitMs, TimeUnit.MILLISECONDS)
                val latestScope = synchronized(activeTaskLock) { activeScope }
                combinedReceipt(resultFile, key, effectiveGen, latestScope)?.let { return it }
            }
            return null
        } finally {
            waiters.remove(key)
            memoryReceipts.remove(key)
            synchronized(activeTaskLock) {
                val current = activeScope?.descriptor
                if (current != null &&
                    current.executionId == executionId &&
                    current.taskInstanceId == taskInstanceId &&
                    current.taskAttempt == taskAttempt
                ) {
                    recordCompletedActionLocked(current)
                    activeScope = null
                }
            }
        }
    }

    private fun recordCompletedActionLocked(descriptor: ActiveTaskDescriptorWire) {
        if (descriptor.executionId.isBlank()) return
        val actions = completedActionsByExecution.getOrPut(descriptor.executionId) { LinkedHashSet() }
        descriptor.entry.trim().lowercase().takeIf(String::isNotEmpty)?.let(actions::add)
        descriptor.taskName.trim().lowercase().takeIf(String::isNotEmpty)?.let(actions::add)
        while (completedActionsByExecution.size > MAX_TRACKED_EXECUTIONS) {
            val eldest = completedActionsByExecution.keys.firstOrNull() ?: break
            completedActionsByExecution.remove(eldest)
        }
    }

    private fun matchesTargetScope(
        receipt: AgentTaskResultWire?,
        key: ResultKey,
        expectedDisplayGeneration: Long,
    ): AgentTaskResultWire? {
        if (receipt == null) return null
        if (receipt.executionId != key.executionId) return null
        if (receipt.taskInstanceId != key.taskInstanceId) return null
        if (receipt.taskAttempt != key.taskAttempt) return null
        if (expectedDisplayGeneration > 0L && receipt.displayGeneration != expectedDisplayGeneration) return null
        return receipt
    }

    private fun combinedReceipt(
        file: File?,
        key: ResultKey,
        expectedDisplayGeneration: Long,
        scope: ActiveScope?,
    ): AgentTaskResultWire? {
        val fromFile = matchesTargetScope(readFileReceipt(file, scope), key, expectedDisplayGeneration)
        val fromMem = matchesTargetScope(memoryReceipts[key], key, expectedDisplayGeneration)
        return when {
            fromFile == null -> fromMem
            fromMem == null -> fromFile
            else -> AgentTaskResultParser.chooseMoreSpecificReceipt(fromFile, fromMem)
        }
    }

    private fun readFileReceipt(file: File?, scope: ActiveScope?): AgentTaskResultWire? {
        if (file == null || !file.isFile) return null
        val verified = resolveSafeChild(file.name) ?: return null
        if (verified.canonicalPath != file.canonicalPath) return null
        return runCatching {
            val text = verified.readText(Charsets.UTF_8)
            val parsed = AgentTaskResultParser.parseJson(text) ?: return@runCatching null
            AgentTaskResultParser.bindToActiveTask(
                parsed = parsed,
                activeTask = scope?.descriptor,
                allowUnscopedBinding = scope?.allowUnscopedBinding ?: false,
            )
        }.getOrNull()
    }

    /** 仅允许普通文件名且 canonical 严格位于 [resultDir] 内，防路径穿越与符号链接逃逸。 */
    internal fun resolveSafeChild(fileName: String): File? {
        if (fileName.isBlank() || '/' in fileName || '\\' in fileName || ".." in fileName) {
            return null
        }
        return runCatching { ZipSafety.resolveSafeTarget(resultDir, fileName) }.getOrNull()
    }

    companion object {
        const val ENV_RESULT_DIR = "PETIT_RESULT_DIR"
        const val ACTIVE_TASK_FILE = "active_task.json"
        const val STOP_SIGNAL_FILE = "stop_signal.json"
        const val TASK_RESULT_PREFIX = "@@PETIT:TASK_RESULT@@"
        const val DEFAULT_RECEIPT_WAIT_MS = 150L
        const val DEFAULT_NON_WORLD_RECEIPT_WAIT_MS = 40L
        private const val MAX_RETAINED_RESULT_FILES = 64
        private const val MAX_TRACKED_EXECUTIONS = 16

        internal fun safeResultFileName(
            executionId: String,
            taskInstanceId: String,
            taskAttempt: Int,
        ): String {
            fun clean(raw: String): String =
                raw.replace(Regex("[^A-Za-z0-9._-]"), "_").take(48).ifBlank { "x" }
            return "res_${clean(executionId)}__${clean(taskInstanceId)}__a${taskAttempt}.json"
        }
    }
}

/** 将结构化线格式任务结果转为 App 权威 [TaskResult]。 */
fun TaskOutcomeWire.toTaskResult(): TaskResult {
    val parsedOutcome = TaskOutcome.fromWire(outcome)
        ?: when {
            cancelled -> TaskOutcome.CANCELLED
            success -> TaskOutcome.SUCCEEDED
            else -> TaskOutcome.FAILED
        }
    return TaskResult(
        taskName = taskName,
        success = parsedOutcome.isSuccess,
        message = message,
        taskInstanceId = taskInstanceId,
        taskAttempt = taskAttempt,
        outcome = parsedOutcome,
        errorCode = errorCode,
        causeEventId = causeEventId,
        eventId = eventId,
        frameworkStatus = frameworkStatus,
        businessConfirmed = businessConfirmed,
        displayGeneration = displayGeneration,
        lastStage = lastStage,
        evidence = evidence,
    )
}
