package com.aliothmoon.maafw.domain

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * 自动流 50 步有界撤销/重做历史栈单元测试（对齐上游 MaaPetit PR #1925 `flowEditing.test.ts`）：
 * 覆盖 50 步上限裁剪、撤销/重做指针回溯、新编辑清空重做栈、纯 UI 折叠/选中态不污染历史栈与作用域重置。
 */
class FlowHistoryTest {

    private fun task(
        id: String,
        loop: TaskLoopGroup? = TaskLoopGroup("group", 3),
    ): ConfiguredTask = ConfiguredTask(
        taskName = "task_$id",
        enabled = true,
        instanceId = id,
        loop = loop,
    )

    @Test
    fun `restores removed tasks empty drafts and focus while ignoring UI collapse and selection changes`() {
        val history = FlowHistory()
        val empty = FlowEditSnapshot(tasks = emptyList(), drafts = emptyList(), selectedTaskId = null)
        val draft = empty.copy(drafts = listOf(TaskLoopGroup("group", 3)))
        val withOneExpanded = FlowEditSnapshot(
            tasks = listOf(task("1")),
            drafts = emptyList(),
            selectedTaskId = "1",
            collapsedLoopIds = emptySet(),
            expandedTaskIds = setOf("1"),
        )
        // 仅切换折叠态与选中行：语义签名不变，不消耗撤销步也不污染历史栈
        val withOneCollapsed = withOneExpanded.copy(
            selectedTaskId = "1",
            collapsedLoopIds = setOf("group"),
            expandedTaskIds = emptySet(),
        )

        history.record(empty)
        assertFalse(history.canUndo)
        assertFalse(history.canRedo)

        history.record(draft)
        assertEquals(1, history.undoCount)

        history.record(withOneExpanded)
        assertEquals(2, history.undoCount)

        history.record(withOneCollapsed)
        // UI 折叠变化绝不新增撤销步
        assertEquals(2, history.undoCount)
        assertFalse(history.canRedo)

        history.record(empty)
        assertEquals(3, history.undoCount)

        // 撤销第 1 步：回到删除前的最新 UI 态（已折叠）
        val stepBack1 = history.undo()
        assertEquals("1", stepBack1?.selectedTaskId)
        assertEquals(setOf("group"), stepBack1?.collapsedLoopIds)
        assertTrue(history.canRedo)

        // 在撤销后仅切换纯 UI 折叠/选中态，绝不清空 redo 栈
        history.record(stepBack1!!.copy(collapsedLoopIds = emptySet(), selectedTaskId = null))
        assertTrue(history.canRedo)
        assertEquals(1, history.redoCount)

        // 撤销第 2 步：恢复空循环草稿
        val stepBack2 = history.undo()
        assertEquals(draft, stepBack2)
        assertEquals(2, history.redoCount)

        // 重做第 1 步：恢复任务 1 及最近一次记录的 UI 态
        val stepForward = history.redo()
        assertEquals(listOf(task("1")), stepForward?.tasks)

        // 写入新的语义编辑后，重做栈立即清空
        history.record(empty.copy(tasks = listOf(task("2"))))
        assertFalse(history.canRedo)
        assertEquals(0, history.redoCount)
    }

    @Test
    fun `enforces strict 50-step upper bound and drops oldest steps on overflow`() {
        val history = FlowHistory()
        assertEquals(50, history.maxSteps)

        // 初始态 0 + 后续 60 次语义编辑 = 61 个状态 -> 仅保留最近 50 步撤销历史
        for (i in 0..60) {
            history.record(FlowEditSnapshot(tasks = listOf(task("step_$i", loop = null))))
        }
        assertEquals(50, history.undoCount)
        assertEquals("step_60", history.currentSnapshot()?.tasks?.single()?.instanceId)

        val poppedIds = ArrayList<String>()
        while (history.canUndo) {
            poppedIds.add(history.undo()!!.tasks.single().instanceId)
        }
        assertEquals(50, poppedIds.size)
        // 最早可撤回到 step_10，step_0..step_9 已被有界栈淘汰
        assertEquals("step_59", poppedIds.first())
        assertEquals("step_10", poppedIds.last())
        assertNull(history.undo())

        // 完整重做 50 步回到 step_60
        assertEquals(50, history.redoCount)
        var lastRedone: FlowEditSnapshot? = null
        while (history.canRedo) {
            lastRedone = history.redo()
        }
        assertEquals("step_60", lastRedone?.tasks?.single()?.instanceId)
        assertNull(history.redo())
    }

    @Test
    fun `duplicate echo record after undo preserves redo stack and reset clears scope cleanly`() {
        val history = FlowHistory()
        val s0 = FlowEditSnapshot(tasks = listOf(task("A", loop = null)))
        val s1 = FlowEditSnapshot(tasks = listOf(task("A", loop = null), task("B", loop = null)))

        history.record(s0)
        history.record(s1)

        val undone = history.undo()
        assertEquals(s0, undone)
        assertTrue(history.canRedo)

        // 模拟持久化回流发出相同任务列表：幂等跳过，绝不抹掉 redo
        history.record(FlowEditSnapshot(tasks = s0.tasks, collapsedLoopIds = setOf("any")))
        assertTrue(history.canRedo)
        assertEquals(1, history.redoCount)

        // 切换配置方案时 reset 彻底清空历史
        history.reset(s1)
        assertFalse(history.canUndo)
        assertFalse(history.canRedo)
        assertEquals(s1, history.currentSnapshot())
    }
}
