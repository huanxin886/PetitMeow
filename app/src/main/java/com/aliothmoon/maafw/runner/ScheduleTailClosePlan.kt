package com.aliothmoon.maafw.runner

/**
 * 定时截止收尾状态机阶段（对齐上游 PR #1798 三态隔离语义）：
 * - [RUNNING_BODY]：正在执行正文任务，到点需先停正文并原子切换至队尾 `PetitStopApp`；
 * - [IN_TRAILING_CLEANUP]：已处于队尾关游戏收尾段，定时截止不再误中断正在执行的关游戏（手动硬停仍立即生效）；
 * - [FINISHED]：本轮截止调度生命周期已完结。
 */
enum class ScheduleDeadlinePhase {
    RUNNING_BODY,
    IN_TRAILING_CLEANUP,
    FINISHED,
}

/**
 * 定时计划的正文段与队尾连续关游戏收尾段拆分结果。
 */
data class ScheduleTailCloseSplit(
    val bodyTasks: List<RuntimeTask>,
    val trailingCloseTasks: List<RuntimeTask>,
) {
    val hasBody: Boolean get() = bodyTasks.isNotEmpty()
    val hasTrailingClose: Boolean get() = trailingCloseTasks.isNotEmpty()
    val trailingInstanceIds: Set<String> = trailingCloseTasks
        .mapNotNull { it.taskInstanceId.takeIf(String::isNotBlank) }
        .toSet()
}

/**
 * 定时截止到达时的动作决策（纯函数输出，便于单测全分支覆盖）。
 */
enum class ScheduleDeadlineAction {
    /** 本轮已结束或已被新一轮顶替，绝不误停。 */
    IGNORE_MISMATCHED_EXECUTION,

    /** 已有用户手动取消信号，手动硬停优先于定时截止与队尾收尾。 */
    IGNORE_MANUAL_HARD_STOP,

    /** 当前已自然进入队尾 `PetitStopApp` 收尾段，不中断正在执行的关游戏。 */
    KEEP_RUNNING_TRAILING_CLEANUP,

    /** 停止正文挂机任务，随后在收尾钩子阶段原子拉起独立队尾 `PetitStopApp` 收尾段。 */
    STOP_BODY_AND_ARM_TAIL_CLOSE,

    /** 队列不含队尾 `PetitStopApp`，沿用既有定时到点停止语义。 */
    STOP_WITHOUT_TAIL_CLOSE,
}

/**
 * 定时硬停保留队尾 `PetitStopApp` 原子收尾的拆分与判定工具（对应上游 PR #1798）。
 */
object ScheduleTailClosePlan {
    const val CANONICAL_STOP_APP_ENTRY = "PetitStopApp"
    private const val LEGACY_CLOSE_GAME_ENTRY = "MaaPetit_CloseGame"
    private const val LEGACY_CLOSE_GAME_KEY = "close_game"
    private const val CLEANUP_EXECUTION_SUFFIX = ":tail-close"

    /** 判断单个运行任务是否为队尾关游戏收尾任务（支持 `PetitStopApp` 与上游兼容别名）。 */
    fun isTrailingStopAppTask(task: RuntimeTask): Boolean =
        isTrailingStopAppToken(task.entry) || isTrailingStopAppToken(task.taskName)

    fun isTrailingStopAppToken(token: String?): Boolean {
        val cleaned = token?.trim().orEmpty()
        if (cleaned.isEmpty()) return false
        return cleaned == CANONICAL_STOP_APP_ENTRY ||
            cleaned == LEGACY_CLOSE_GAME_ENTRY ||
            cleaned == LEGACY_CLOSE_GAME_KEY
    }

    /**
     * 将计划末尾连续的 `PetitStopApp` 拆分为独立收尾段；
     * 中间穿插的关游戏任务仍留在正文段，仅末尾连续段被视为定时截止需保留的原子收尾。
     */
    fun split(plan: RunPlan): ScheduleTailCloseSplit {
        val tasks = plan.tasks
        if (tasks.isEmpty()) {
            return ScheduleTailCloseSplit(bodyTasks = emptyList(), trailingCloseTasks = emptyList())
        }
        var splitIndex = tasks.size
        while (splitIndex > 0 && isTrailingStopAppTask(tasks[splitIndex - 1])) {
            splitIndex -= 1
        }
        return ScheduleTailCloseSplit(
            bodyTasks = tasks.subList(0, splitIndex),
            trailingCloseTasks = tasks.subList(splitIndex, tasks.size),
        )
    }

    /**
     * 构造仅含队尾关游戏收尾段的独立 [RunPlan]：
     * 禁用失败续跑与自动重启自愈，确保收尾段最小化且不会在关游戏后反向拉起应用。
     */
    fun buildCleanupPlan(original: RunPlan, split: ScheduleTailCloseSplit): RunPlan? {
        if (!split.hasTrailingClose) return null
        return original.copy(
            tasks = split.trailingCloseTasks,
            skippedTasks = emptyList(),
            continueOnFailure = false,
            autoRelaunchEnabled = false,
            autoRelaunchOnUnexpectedTaskFailure = false,
        )
    }

    /** 为独立队尾收尾段派生稳定且与原轮次区分的 executionId。 */
    fun cleanupExecutionId(originExecutionId: String): String =
        "$originExecutionId$CLEANUP_EXECUTION_SUFFIX"

    /**
     * 判断当前活动执行是否已经自然进入队尾 `PetitStopApp` 收尾段：
     * - 纯关游戏队列（无正文段）直接视为处于收尾段；
     * - 已完成任务数达到正文段长度，说明正文已全部结束并进入队尾段；
     * - 优先按唯一 `currentTaskInstanceId` 精确匹配队尾实例，避免正文段中穿插的同名任务造成误判。
     */
    fun isAlreadyInTrailingCleanup(
        split: ScheduleTailCloseSplit,
        active: ActiveExecution,
    ): Boolean {
        if (!split.hasTrailingClose) return false
        if (!split.hasBody) return true
        if (active.completedTaskCount >= split.bodyTasks.size) return true
        val currentInstanceId = active.currentTaskInstanceId?.takeIf(String::isNotBlank)
        if (currentInstanceId != null && split.trailingInstanceIds.isNotEmpty()) {
            return currentInstanceId in split.trailingInstanceIds
        }
        // 仅当正文段不存在关游戏任务时，才按任务名兜底识别
        val bodyContainsStopApp = split.bodyTasks.any(::isTrailingStopAppTask)
        return !bodyContainsStopApp && isTrailingStopAppToken(active.currentTaskName)
    }

    /**
     * 判断原轮次的 [taskResults] 中是否已经执行过队尾 `PetitStopApp` 任务，
     * 防止截止时刻与正文自然收尾临界竞态时重复拉起两次关游戏。
     */
    fun didTrailingCloseAlreadyRun(
        split: ScheduleTailCloseSplit,
        taskResults: List<TaskResult>,
    ): Boolean {
        if (!split.hasTrailingClose || taskResults.isEmpty()) return false
        if (split.trailingInstanceIds.isNotEmpty()) {
            val matchedByInstance = taskResults.any { res ->
                res.taskInstanceId in split.trailingInstanceIds &&
                    res.outcome != TaskOutcome.CANCELLED &&
                    res.outcome != TaskOutcome.SKIPPED
            }
            if (matchedByInstance) return true
        }
        if (taskResults.size > split.bodyTasks.size) {
            val tailSlice = taskResults.subList(split.bodyTasks.size, taskResults.size)
            return tailSlice.any { res ->
                isTrailingStopAppToken(res.taskName) &&
                    res.outcome != TaskOutcome.CANCELLED &&
                    res.outcome != TaskOutcome.SKIPPED
            }
        }
        return false
    }

    /** 在定时截止到达瞬间，依据当前执行态、手动取消标志与拆分结果做出确定性决策。 */
    fun evaluateDeadlineAction(
        expectedExecutionId: String,
        split: ScheduleTailCloseSplit,
        active: ActiveExecution?,
        manualCancelRequested: Boolean,
    ): ScheduleDeadlineAction {
        if (active == null || active.executionId != expectedExecutionId) {
            return ScheduleDeadlineAction.IGNORE_MISMATCHED_EXECUTION
        }
        if (manualCancelRequested || active.stopOrigin == StopOrigin.USER_CANCEL) {
            return ScheduleDeadlineAction.IGNORE_MANUAL_HARD_STOP
        }
        if (isAlreadyInTrailingCleanup(split, active)) {
            return ScheduleDeadlineAction.KEEP_RUNNING_TRAILING_CLEANUP
        }
        return if (split.hasTrailingClose) {
            ScheduleDeadlineAction.STOP_BODY_AND_ARM_TAIL_CLOSE
        } else {
            ScheduleDeadlineAction.STOP_WITHOUT_TAIL_CLOSE
        }
    }
}
