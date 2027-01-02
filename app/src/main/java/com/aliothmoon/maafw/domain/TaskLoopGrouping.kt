package com.aliothmoon.maafw.domain

import kotlinx.serialization.Serializable

/**
 * 自动流任务循环分组元数据（对齐上游 MaaPetit PR #1925 `taskLoop.ts`）。
 *
 * 约束不变量：
 * - 同一 [id] 的任务在队列中必须连续排列，且共享相同的 [rounds]；
 * - 额外展开副本数 `(rounds - 1) * groupSize` 不得超过 [TaskLoopGrouping.MAX_LOOP_COPIES]（200），
 *   防止误填大轮次导致任务计划与运行时列表爆炸。
 */
@Serializable
data class TaskLoopGroup(
    val id: String,
    val rounds: Int,
)

/** 队列拖拽来源：单个任务实例或整组循环块。 */
sealed interface TaskQueueDragSource {
    data class SingleTask(val instanceId: String) : TaskQueueDragSource
    data class LoopGroup(val loopId: String) : TaskQueueDragSource
}

/** 队列放置槽位：[index] 为原队列边界下标，[loop] 非空时表示落入对应循环组内。 */
data class TaskQueueDropSlot(
    val index: Int,
    val loop: TaskLoopGroup? = null,
)

/** 面向任务列表渲染的连续分组行模型。 */
sealed interface TaskQueueRow<out T> {
    data class Single<T>(val task: T) : TaskQueueRow<T>
    data class LoopBlock<T>(val loop: TaskLoopGroup, val tasks: List<T>) : TaskQueueRow<T>
}

/** 运行期跨循环轮次的聚合状态。 */
enum class LoopAggregateStatus {
    IDLE,
    PENDING,
    RUNNING,
    SUCCEEDED,
    FAILED,
}

/** 运行期展开循环后的总进度摘要，并将当前执行副本映射回原任务行 ID。 */
data class LoopRunProgress(
    val currentIndex: Int,
    val completed: Int,
    val total: Int,
    val runningInstanceId: String?,
)

/**
 * 自动流循环分组纯函数核心（严格对齐上游 MaaPetit PR #1925 `client/src/utils/taskLoop.ts`）。
 *
 * - 零 Android 依赖，所有操作返回新列表（不原地修改调用方集合）；
 * - 任何非法轮次、超 200 副本上限、嵌套循环或拆裂已有循环的操作均安全返回原列表不变。
 */
object TaskLoopGrouping {
    /** 单个循环分组允许额外展开的最大副本任务总数（不含首轮原任务）。 */
    const val MAX_LOOP_COPIES: Int = 200

    /** 循环分组最小轮次（1 轮等价于解散分组）。 */
    const val MIN_LOOP_ROUNDS: Int = 2

    /** 展开第 2..N 轮时追加到原 `instanceId` 后的确定性分隔符。 */
    const val LOOP_INSTANCE_SUFFIX: String = "~loop"

    private val LOOP_COPY_ID_REGEX = Regex("""^(.+)~loop(\d+)$""")

    /** 按分组任务数 [groupSize] 计算合法轮次上限：`1 + floor(200 / max(1, groupSize))`。 */
    fun maxRounds(groupSize: Int): Int = 1 + MAX_LOOP_COPIES / maxOf(1, groupSize)

    /** 校验在 [groupSize] 个任务下 [rounds] 是否处于 `2..maxRounds(groupSize)` 合法区间。 */
    fun validRounds(rounds: Int, groupSize: Int): Boolean =
        groupSize >= 1 && rounds >= MIN_LOOP_ROUNDS && rounds <= maxRounds(groupSize)

    /** 从运行时 `instanceId`（如 `abc~loop2`）还原原任务行 ID（`abc`）。 */
    fun baseInstanceId(runtimeInstanceId: String): String =
        LOOP_COPY_ID_REGEX.matchEntire(runtimeInstanceId)?.groupValues?.get(1) ?: runtimeInstanceId

    /** 构造第 [round] 轮（`round >= 2`）的确定性副本 ID。 */
    fun loopCopyInstanceId(baseInstanceId: String, round: Int): String =
        "$baseInstanceId$LOOP_INSTANCE_SUFFIX$round"

    /** 将连续同 `loop.id` 的相邻任务聚合成块；非循环任务各自独立成单元素列表。 */
    fun <T> groupRows(
        tasks: List<T>,
        loopOf: (T) -> TaskLoopGroup?,
    ): List<List<T>> {
        if (tasks.isEmpty()) return emptyList()
        val groups = ArrayList<MutableList<T>>(tasks.size)
        for (task in tasks) {
            val loopId = loopOf(task)?.id?.takeIf(String::isNotEmpty)
            val prev = groups.lastOrNull()
            val prevLoopId = prev?.firstOrNull()?.let(loopOf)?.id?.takeIf(String::isNotEmpty)
            if (loopId != null && prev != null && prevLoopId == loopId) {
                prev.add(task)
            } else {
                groups.add(mutableListOf(task))
            }
        }
        return groups
    }

    fun groupRows(tasks: List<ConfiguredTask>): List<List<ConfiguredTask>> =
        groupRows(tasks) { it.loop }

    /** 构造强类型 UI 渲染行列表（独立任务 vs 连续循环块）。 */
    fun <T> buildQueueRows(
        tasks: List<T>,
        loopOf: (T) -> TaskLoopGroup?,
    ): List<TaskQueueRow<T>> = groupRows(tasks, loopOf).map { block ->
        val loop = loopOf(block.first())
        if (loop != null && loop.id.isNotBlank()) {
            TaskQueueRow.LoopBlock(loop = loop, tasks = block)
        } else {
            TaskQueueRow.Single(block.first())
        }
    }

    /**
     * 校验全部循环分组不变量：
     * 1. 每个循环 ID 非空且在队列中仅出现一段连续区间（不得分裂）；
     * 2. 同组所有任务轮次一致；
     * 3. 轮次满足 [validRounds]（不超 [MAX_LOOP_COPIES] 上限）。
     */
    fun validLoopGroups(tasks: List<ConfiguredTask>): Boolean {
        val seenIds = HashSet<String>()
        for (rows in groupRows(tasks)) {
            val loop = rows.first().loop ?: continue
            if (loop.id.isBlank() || !seenIds.add(loop.id)) return false
            if (!validRounds(loop.rounds, rows.size)) return false
            if (rows.any { it.loop?.rounds != loop.rounds }) return false
        }
        return true
    }

    /**
     * 安全插入单个任务：
     * - [target] 为 `null` 时追加到队列末尾；
     * - [target] 非空时插在对应循环组末尾（若为新建空循环则插在队尾），并在超过 200 副本上限时拒绝并返回原列表。
     */
    fun insertTask(
        tasks: List<ConfiguredTask>,
        task: ConfiguredTask,
        target: TaskLoopGroup? = null,
    ): List<ConfiguredTask> = insertTasks(tasks, listOf(task), target)

    /** 批量安全插入任务；若目标循环加入整批后会突破 200 副本上限，则整批拒绝并返回原列表。 */
    fun insertTasks(
        tasks: List<ConfiguredTask>,
        newTasks: List<ConfiguredTask>,
        target: TaskLoopGroup? = null,
    ): List<ConfiguredTask> {
        if (newTasks.isEmpty()) return tasks
        if (target == null) {
            return tasks + newTasks.map { it.copy(loop = null, loopSource = null) }
        }
        if (target.id.isBlank()) return tasks
        val members = tasks.filter { it.loop?.id == target.id }
        val canonicalLoop = members.firstOrNull()?.loop ?: target
        if (!validRounds(canonicalLoop.rounds, members.size + newTasks.size)) return tasks
        val insertAt = if (members.isNotEmpty()) {
            tasks.indexOfLast { it.loop?.id == target.id } + 1
        } else {
            tasks.size
        }
        val wrapped = newTasks.map { it.copy(loop = canonicalLoop, loopSource = null) }
        val result = ArrayList<ConfiguredTask>(tasks.size + wrapped.size)
        result.addAll(tasks.subList(0, insertAt))
        result.addAll(wrapped)
        result.addAll(tasks.subList(insertAt, tasks.size))
        return result
    }

    /**
     * 为指定成员集合设置或调整循环轮次；`rounds == 1` 表示解散循环分组并保留原任务顺序。
     * 若新分组会破坏连续性或突破 200 副本上限，返回原列表不变。
     */
    fun setLoop(
        tasks: List<ConfiguredTask>,
        memberInstanceIds: Set<String>,
        loopId: String,
        rounds: Int,
    ): List<ConfiguredTask> {
        if (memberInstanceIds.isEmpty()) return tasks
        val matchedCount = tasks.count { it.instanceId in memberInstanceIds }
        if (matchedCount == 0) return tasks
        if (rounds != 1 && (loopId.isBlank() || !validRounds(rounds, matchedCount))) return tasks

        val targetLoop = if (rounds == 1) null else TaskLoopGroup(id = loopId, rounds = rounds)
        val next = tasks.map { task ->
            if (task.instanceId in memberInstanceIds) task.copy(loop = targetLoop) else task
        }
        return if (rounds == 1 || validLoopGroups(next)) next else tasks
    }

    /** 在组内复制任务：保留源任务所在循环并校验增加 1 个成员后仍不突破 200 副本上限。 */
    fun duplicateTask(
        tasks: List<ConfiguredTask>,
        sourceInstanceId: String,
        copy: ConfiguredTask,
    ): List<ConfiguredTask> {
        val index = tasks.indexOfFirst { it.instanceId == sourceInstanceId }
        if (index < 0) return tasks
        val source = tasks[index]
        val loop = source.loop
        if (loop != null) {
            val size = tasks.count { it.loop?.id == loop.id }
            if (!validRounds(loop.rounds, size + 1)) return tasks
        }
        val next = ArrayList<ConfiguredTask>(tasks.size + 1)
        next.addAll(tasks.subList(0, index + 1))
        next.add(copy.copy(loop = loop, loopSource = null))
        next.addAll(tasks.subList(index + 1, tasks.size))
        return next
    }

    /**
     * 安全放置单个任务或整组循环块到指定槽位（精确移植上游 `dropInQueue`）：
     * - 禁止循环嵌套（`LoopGroup` 不能拖入另一个循环内）；
     * - 禁止把外部任务插到其他循环中间将其劈成两段；
     * - 拖入目标循环时必须贴邻该循环成员（或为新空循环），且加入后不超 200 副本上限。
     */
    fun dropInQueue(
        tasks: List<ConfiguredTask>,
        source: TaskQueueDragSource,
        slot: TaskQueueDropSlot,
    ): List<ConfiguredTask> {
        val index = slot.index
        val targetLoop = slot.loop
        if (index !in 0..tasks.size) return tasks
        val movingWholeLoop = source is TaskQueueDragSource.LoopGroup
        if (movingWholeLoop && targetLoop != null) return tasks

        val moving = when (source) {
            is TaskQueueDragSource.LoopGroup -> tasks.filter { it.loop?.id == source.loopId }
            is TaskQueueDragSource.SingleTask -> tasks.filter { it.instanceId == source.instanceId }
        }
        if (moving.isEmpty()) return tasks

        val movingIds = moving.mapTo(HashSet(moving.size)) { it.instanceId }
        val rest = tasks.filter { it.instanceId !in movingIds }
        val removedBeforeIndex = tasks.subList(0, index).count { it.instanceId in movingIds }
        val at = index - removedBeforeIndex

        val leftLoopId = rest.getOrNull(at - 1)?.loop?.id
        val rightLoopId = rest.getOrNull(at)?.loop?.id
        // 不能把任务或块插进另一个循环内部，避免拆裂连续分组
        if (leftLoopId != null && leftLoopId == rightLoopId && leftLoopId != targetLoop?.id) {
            return tasks
        }

        val resolvedLoop: TaskLoopGroup? = if (targetLoop != null) {
            if (targetLoop.id.isBlank()) return tasks
            val members = rest.filter { it.loop?.id == targetLoop.id }
            if (members.isNotEmpty() && leftLoopId != targetLoop.id && rightLoopId != targetLoop.id) {
                return tasks
            }
            val canonical = members.firstOrNull()?.loop ?: targetLoop
            if (!validRounds(canonical.rounds, members.size + 1)) return tasks
            canonical
        } else {
            null
        }

        val placed = if (movingWholeLoop) {
            moving
        } else {
            listOf(moving.first().copy(loop = resolvedLoop))
        }
        val next = ArrayList<ConfiguredTask>(tasks.size)
        next.addAll(rest.subList(0, at))
        next.addAll(placed)
        next.addAll(rest.subList(at, rest.size))
        return next
    }

    /** 基于目标行所属父分组移动单条任务（用于移动端拖拽排序与上下移动，防拆裂循环）。 */
    fun moveLoopRows(
        tasks: List<ConfiguredTask>,
        fromIndex: Int,
        toIndex: Int,
    ): List<ConfiguredTask> {
        if (fromIndex !in tasks.indices || toIndex !in tasks.indices || fromIndex == toIndex) {
            return tasks
        }
        val sourceId = tasks[fromIndex].instanceId
        val targetSlotIndex = toIndex + if (fromIndex < toIndex) 1 else 0
        return dropInQueue(
            tasks = tasks,
            source = TaskQueueDragSource.SingleTask(sourceId),
            slot = TaskQueueDropSlot(index = targetSlotIndex, loop = tasks[toIndex].loop),
        )
    }

    /**
     * 将循环分组展开为按运行顺序排列的扁平任务队列（供 [com.aliothmoon.maafw.runner.RunPlanBuilder] 使用）：
     * - 首轮保留原任务及原 `instanceId`；
     * - 第 `2..rounds` 轮按顺序追加克隆体，赋确定性唯一 `instanceId = "${task.instanceId}~loop$round"` 并记录 `loopSource`。
     */
    fun materializeLoops(tasks: List<ConfiguredTask>): List<ConfiguredTask> {
        if (tasks.isEmpty()) return emptyList()
        val result = ArrayList<ConfiguredTask>(tasks.size)
        for (rows in groupRows(tasks)) {
            result.addAll(rows)
            val rounds = rows.first().loop?.rounds ?: 1
            if (!validRounds(rounds, rows.size)) continue
            for (round in 2..rounds) {
                for (task in rows) {
                    result.add(
                        task.copy(
                            instanceId = loopCopyInstanceId(task.instanceId, round),
                            loop = null,
                            loopSource = task.instanceId,
                        ),
                    )
                }
            }
        }
        return result
    }

    /**
     * 将展开态任务队列无损折叠还原为紧凑循环分组（对齐上游 `restoreLoopRows`）：
     * - 仅当全部 `~loop2..~loopN` 副本数量完整、位置连续、无重复 ID 且业务字段完全一致时折叠；
     * - 任何被独立改过参数、残缺或重复的轮次均保留为独立任务并剥离过期 `loop`/`loopSource`，绝不丢数据。
     */
    fun restoreLoopRows(tasks: List<ConfiguredTask>): List<ConfiguredTask> {
        if (tasks.isEmpty()) return emptyList()
        val copyCounts = HashMap<String, Int>()
        val declaredSizes = HashMap<String, Int>()
        val positions = HashMap<String, Int>(tasks.size)
        val duplicates = HashSet<String>()

        tasks.forEachIndexed { idx, row ->
            if (positions.putIfAbsent(row.instanceId, idx) != null) {
                duplicates.add(row.instanceId)
            }
            row.loop?.id?.let { id ->
                declaredSizes[id] = (declaredSizes[id] ?: 0) + 1
            }
            val source = LOOP_COPY_ID_REGEX.matchEntire(row.instanceId)?.groupValues?.get(1)
            if (source != null) {
                copyCounts[source] = (copyCounts[source] ?: 0) + 1
            }
        }

        val restored = ArrayList<ConfiguredTask>(tasks.size)
        val usedLoopIds = HashSet<String>()
        var i = 0
        while (i < tasks.size) {
            val first = tasks[i]
            val secondRoundIndex = positions[loopCopyInstanceId(first.instanceId, 2)] ?: i
            val rounds = first.loop?.rounds ?: ((copyCounts[first.instanceId] ?: 0) + 1)
            val loopId = first.loop?.id ?: "loop-${first.instanceId}"
            val size = secondRoundIndex - i
            val declaredMatches = if (first.loop != null) {
                declaredSizes[loopId] == size
            } else {
                loopId !in declaredSizes
            }

            if (size > 0 && loopId.isNotBlank() && loopId !in usedLoopIds &&
                validRounds(rounds, size) && declaredMatches && i + size * rounds <= tasks.size
            ) {
                val originals = tasks.subList(i, secondRoundIndex)
                var complete = true
                for (offset in originals.indices) {
                    val source = originals[offset]
                    if (source.loopSource != null ||
                        source.instanceId in duplicates ||
                        (copyCounts[source.instanceId] ?: 0) != rounds - 1 ||
                        source.loop?.id != first.loop?.id ||
                        source.loop?.rounds != first.loop?.rounds
                    ) {
                        complete = false
                        break
                    }
                    for (round in 2..rounds) {
                        val copy = tasks[i + size * (round - 1) + offset]
                        if (copy.instanceId in duplicates || !matchesCopy(source, copy, round)) {
                            complete = false
                            break
                        }
                    }
                    if (!complete) break
                }
                if (complete) {
                    usedLoopIds.add(loopId)
                    val group = TaskLoopGroup(id = loopId, rounds = rounds)
                    for (source in originals) {
                        restored.add(source.copy(loop = group, loopSource = null))
                    }
                    i += size * rounds
                    continue
                }
            }

            restored.add(first.copy(loop = null, loopSource = null))
            i++
        }
        return restored
    }

    /** 为复制配置或导入配置重映射全部循环 ID，防止不同配置间共享旧 ID。 */
    fun remapLoopIds(
        tasks: List<ConfiguredTask>,
        idGenerator: () -> String = ::newTaskInstanceId,
    ): List<ConfiguredTask> {
        if (tasks.none { it.loop != null }) return tasks
        val mapping = HashMap<String, String>()
        return tasks.map { task ->
            val loop = task.loop ?: return@map task
            val nextId = mapping.getOrPut(loop.id, idGenerator)
            task.copy(loop = loop.copy(id = nextId))
        }
    }

    /** 计算展开循环后的整轮运行进度，并将当前执行副本映射回原任务行 ID。 */
    fun loopRunProgress(
        tasks: List<ConfiguredTask>,
        states: Map<String, LoopAggregateStatus> = emptyMap(),
    ): LoopRunProgress {
        val queue = materializeLoops(tasks)
        val submitted = queue.filter { row ->
            val status = states[row.instanceId]
            status != null && status != LoopAggregateStatus.IDLE
        }
        val active = if (submitted.isNotEmpty()) submitted else queue.filter { it.enabled }
        val total = maxOf(active.size, 1)
        val completed = active.count { row ->
            val status = states[row.instanceId]
            status == LoopAggregateStatus.SUCCEEDED || status == LoopAggregateStatus.FAILED
        }
        val running = submitted.firstOrNull { states[it.instanceId] == LoopAggregateStatus.RUNNING }
        return LoopRunProgress(
            currentIndex = minOf(completed + 1, total),
            completed = completed,
            total = total,
            runningInstanceId = running?.loopSource ?: running?.instanceId,
        )
    }

    /** 汇总某条原任务及其全部循环轮次的最高优先级状态（运行中 > 失败 > 等待 > 成功 > 空闲）。 */
    fun loopStatus(
        task: ConfiguredTask,
        states: Map<String, LoopAggregateStatus>,
    ): LoopAggregateStatus {
        val first = states[task.instanceId] ?: LoopAggregateStatus.IDLE
        val loop = task.loop ?: return first
        if (loop.rounds > MAX_LOOP_COPIES + 1) return first
        val seen = HashSet<LoopAggregateStatus>(4)
        seen.add(first)
        for (round in 2..loop.rounds) {
            seen.add(states[loopCopyInstanceId(task.instanceId, round)] ?: LoopAggregateStatus.IDLE)
        }
        return when {
            LoopAggregateStatus.RUNNING in seen -> LoopAggregateStatus.RUNNING
            LoopAggregateStatus.FAILED in seen -> LoopAggregateStatus.FAILED
            LoopAggregateStatus.PENDING in seen -> LoopAggregateStatus.PENDING
            LoopAggregateStatus.SUCCEEDED in seen -> LoopAggregateStatus.SUCCEEDED
            else -> LoopAggregateStatus.IDLE
        }
    }

    private fun matchesCopy(
        source: ConfiguredTask,
        copy: ConfiguredTask,
        round: Int,
    ): Boolean = copy.instanceId == loopCopyInstanceId(source.instanceId, round) &&
        copy.loop == null &&
        (copy.loopSource == null || copy.loopSource == source.instanceId) &&
        copy.taskName == source.taskName &&
        copy.customLabel == source.customLabel &&
        copy.enabled == source.enabled &&
        copy.enabledByController == source.enabledByController &&
        copy.optionValues == source.optionValues
}
