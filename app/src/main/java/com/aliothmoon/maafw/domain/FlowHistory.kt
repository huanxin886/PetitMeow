package com.aliothmoon.maafw.domain

/**
 * 任务队列编辑快照（对齐上游 MaaPetit PR #1925 `useFlowHistory.ts` `FlowEdit`）。
 *
 * - [tasks] 与 [drafts] 决定语义签名（构成真正的撤销/重做历史步）；
 * - [selectedTaskId]、[collapsedLoopIds]、[expandedTaskIds] 属于纯界面展示态，
 *   变化时绝不推入历史栈、绝不清空重做栈，避免折叠/展开或点选污染撤销历史。
 */
data class FlowEditSnapshot(
    val tasks: List<ConfiguredTask>,
    val drafts: List<TaskLoopGroup> = emptyList(),
    val selectedTaskId: String? = null,
    val collapsedLoopIds: Set<String> = emptySet(),
    val expandedTaskIds: Set<String> = emptySet(),
) {
    /** 仅包含队列结构与空循环草稿的语义签名，刻意忽略全部纯 UI 展开/折叠/选中态。 */
    fun contentSignature(): FlowContentSignature = FlowContentSignature(
        tasks = tasks,
        drafts = drafts,
    )
}

/** 供 [FlowHistory] 判重使用的不可变内容签名。 */
data class FlowContentSignature(
    val tasks: List<ConfiguredTask>,
    val drafts: List<TaskLoopGroup>,
)

/**
 * 自动流 50 步有界撤销/重做历史栈（对齐上游 MaaPetit PR #1925 `useFlowHistory.ts` `FlowHistory`）。
 *
 * 行为不变量：
 * 1. [past] 长度上限默认 [MAX_STEPS]（50 步），超出时淘汰最早一步；
 * 2. 纯 UI 状态变化（如折叠/展开循环组、切换选中行）命中相同 [FlowContentSignature] 时，
 *    仅原地刷新 [current] 以便撤销回来后恢复最新折叠/选中位置，既不推入 [past] 也不清空 [future]；
 * 3. 一旦发生真实语义变更，将旧 [current] 压入 [past] 并清空 [future]；
 * 4. 撤销/重做写回存储后若收到同签名回流，[record] 自动幂等跳过，不会冲掉重做栈。
 */
class FlowHistory(
    val maxSteps: Int = MAX_STEPS,
) {
    init {
        require(maxSteps > 0) { "FlowHistory.maxSteps must be positive: $maxSteps" }
    }

    private val past = ArrayDeque<FlowEditSnapshot>()
    private val future = ArrayDeque<FlowEditSnapshot>()
    private var current: FlowEditSnapshot? = null
    private var currentSignature: FlowContentSignature? = null

    val canUndo: Boolean get() = past.isNotEmpty()
    val canRedo: Boolean get() = future.isNotEmpty()
    val undoCount: Int get() = past.size
    val redoCount: Int get() = future.size

    fun currentSnapshot(): FlowEditSnapshot? = current

    /**
     * 记录一次队列快照：
     * - 同语义签名（仅 UI 态变化或写回回声）：原地更新 [current]，不污染撤销/重做栈；
     * - 新语义签名：将旧 [current] 压入 [past]（超出 [maxSteps] 丢弃最老步）并清空 [future]。
     */
    fun record(next: FlowEditSnapshot) {
        val nextSignature = next.contentSignature()
        val prev = current
        if (prev != null && currentSignature == nextSignature) {
            current = next
            return
        }
        if (prev != null) {
            past.addLast(prev)
            while (past.size > maxSteps) {
                past.removeFirst()
            }
            future.clear()
        }
        current = next
        currentSignature = nextSignature
    }

    /** 撤销一步；无历史可撤时返回 `null`。 */
    fun undo(): FlowEditSnapshot? = move(redo = false)

    /** 重做一步；无前向记录时返回 `null`。 */
    fun redo(): FlowEditSnapshot? = move(redo = true)

    /** 按方向移动指针（`redo = false` 撤销，`redo = true` 重做），返回目标快照。 */
    fun move(redo: Boolean): FlowEditSnapshot? {
        val source = if (redo) future else past
        val opposite = if (redo) past else future
        val cur = current ?: return null
        val target = source.removeLastOrNull() ?: return null
        opposite.addLast(cur)
        while (opposite.size > maxSteps) {
            opposite.removeFirst()
        }
        current = target
        currentSignature = target.contentSignature()
        return target
    }

    /** 切换配置方案或进入新编辑作用域时清空历史，并可选装入初始基线快照。 */
    fun reset(initial: FlowEditSnapshot? = null) {
        past.clear()
        future.clear()
        current = initial
        currentSignature = initial?.contentSignature()
    }

    companion object {
        const val MAX_STEPS: Int = 50
    }
}
