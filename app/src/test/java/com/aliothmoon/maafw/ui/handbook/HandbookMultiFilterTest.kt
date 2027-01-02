package com.aliothmoon.maafw.ui.handbook

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * 通用四图鉴多选/反选/清空撤销（#1897）与进度明细批量全选/清空/跨重叠分组自动失效旧撤销（#1903）单元测试。
 */
class HandbookMultiFilterTest {

    @Test
    fun multiSelectionSupportsIncludeExcludeInvertAndPrecedence() {
        var sel = HandbookMultiSelection.empty<String>()
        assertTrue(sel.isEmpty)
        assertTrue(sel.matches("river"))

        // 多选正选：命中任一即通过
        sel = sel.toggleInclude("river").toggleInclude("sea")
        assertEquals(HandbookOptionTriState.INCLUDED, sel.stateOf("river"))
        assertTrue(sel.matches("river"))
        assertTrue(sel.matches("sea"))
        assertFalse(sel.matches("meadow"))

        // 切换到反选时自动从正选移除，保持互斥不变量
        sel = sel.toggleExclude("river")
        assertEquals(HandbookOptionTriState.EXCLUDED, sel.stateOf("river"))
        assertFalse("river" in sel.included)
        assertFalse(sel.matches("river"))
        assertTrue(sel.matches("sea"))

        // 多标签匹配：只要包含任一被反选标签就立即淘汰
        assertFalse(sel.matchesAny(listOf("sea", "river")))
        assertTrue(sel.matchesAny(listOf("sea", "meadow")))

        // 反选已选：正选与反选互换
        val inverted = sel.invertSelection()
        assertEquals(setOf("river"), inverted.included)
        assertEquals(setOf("sea"), inverted.excluded)
        assertTrue(inverted.matches("river"))
        assertFalse(inverted.matches("sea"))

        // 三态循环：NONE -> INCLUDED -> EXCLUDED -> NONE
        var tri = HandbookMultiSelection.empty<String>()
        tri = tri.cycleState("gold")
        assertEquals(HandbookOptionTriState.INCLUDED, tri.stateOf("gold"))
        tri = tri.cycleState("gold")
        assertEquals(HandbookOptionTriState.EXCLUDED, tri.stateOf("gold"))
        tri = tri.cycleState("gold")
        assertEquals(HandbookOptionTriState.NONE, tri.stateOf("gold"))
    }

    @Test
    fun clearableFilterSnapshotSupportsInPlaceUndoAndInvalidatesOnNewMutation() {
        val empty = setOf<String>()
        val initial = ClearableFilterSnapshot(current = setOf("gold", "river"))
        assertFalse(initial.canUndoClear)

        // 清空筛选后可原位撤销恢复
        val cleared = initial.clearAll(empty)
        assertTrue(cleared.current.isEmpty())
        assertTrue(cleared.canUndoClear)

        val restored = cleared.undoClear()
        assertEquals(setOf("gold", "river"), restored.current)
        assertFalse(restored.canUndoClear)

        // 清空后施加新筛选条件，旧撤销自动作废防止误覆盖
        val clearedAgain = restored.clearAll(empty)
        val mutated = clearedAgain.mutate(setOf("purple"))
        assertEquals(setOf("purple"), mutated.current)
        assertFalse(mutated.canUndoClear)
        assertEquals(setOf("purple"), mutated.undoClear().current)
    }

    @Test
    fun progressBatchSelectClearAndExactUndoRestorePartialState() {
        val groupA = listOf("f1", "f2", "f3")
        val initialCollected = setOf("f1", "i1")

        // 分组 A 全选：f2/f3 变为已收集
        val (undoAfterSelect, afterSelect) = HandbookProgressUndoState.EMPTY.recordOperation(
            targetKey = "kind:fish",
            itemIds = groupA,
            currentCollectedIds = initialCollected,
            action = ProgressBatchAction.SELECT_ALL,
        )
        assertEquals(setOf("f1", "f2", "f3", "i1"), afterSelect)
        assertTrue(undoAfterSelect.canUndo("kind:fish"))

        // 在原处撤销：精确恢复到 f1 已收集、f2/f3 未收集，且 i1 毫发无损
        val undoResult = undoAfterSelect.undoOperation("kind:fish", afterSelect)
        assertNotNull(undoResult)
        assertEquals(initialCollected, undoResult!!.second)
        assertFalse(undoResult.first.canUndo("kind:fish"))

        // 已经全选的分组再次执行全选，无实际变化时不生成空撤销箭头
        val (noOpUndo, noOpCollected) = HandbookProgressUndoState.EMPTY.recordOperation(
            targetKey = "kind:fish",
            itemIds = groupA,
            currentCollectedIds = setOf("f1", "f2", "f3"),
            action = ProgressBatchAction.SELECT_ALL,
        )
        assertEquals(setOf("f1", "f2", "f3"), noOpCollected)
        assertFalse(noOpUndo.canUndo("kind:fish"))
    }

    @Test
    fun progressUndoPreservesDisjointGroupsAndInvalidatesOverlappingGroups() {
        val fishKind = listOf("f1", "f2", "f3", "f4")
        val insectKind = listOf("i1", "i2")
        val fishSet = listOf("f1", "f2") // 与 fishKind 重叠，与 insectKind 不重叠
        val initialCollected = setOf("f1", "i1")

        // 1. 先全选水生大类
        val (u1, c1) = HandbookProgressUndoState.EMPTY.recordOperation(
            targetKey = "kind:fish",
            itemIds = fishKind,
            currentCollectedIds = initialCollected,
            action = ProgressBatchAction.SELECT_ALL,
        )
        assertTrue(u1.canUndo("kind:fish"))

        // 2. 再清空互不重叠的陆地大类 -> 两个分组的撤销应同时保留
        val (u2, c2) = u1.recordOperation(
            targetKey = "kind:insect",
            itemIds = insectKind,
            currentCollectedIds = c1,
            action = ProgressBatchAction.CLEAR_ALL,
        )
        assertTrue(u2.canUndo("kind:fish"))
        assertTrue(u2.canUndo("kind:insect"))
        assertEquals(setOf("f1", "f2", "f3", "f4"), c2)

        // 3. 对与「水生大类」重叠的套组「fishSet」执行清空 -> 较早的 kind:fish 撤销自动失效，互不重叠的 kind:insect 撤销保留！
        val (u3, c3) = u2.recordOperation(
            targetKey = "set:94001",
            itemIds = fishSet,
            currentCollectedIds = c2,
            action = ProgressBatchAction.CLEAR_ALL,
        )
        assertFalse(u3.canUndo("kind:fish"))
        assertTrue(u3.canUndo("kind:insect"))
        assertTrue(u3.canUndo("set:94001"))
        assertEquals(setOf("f3", "f4"), c3)

        // 撤销已失效的 kind:fish 返回 null，不会破坏新状态
        assertNull(u3.undoOperation("kind:fish", c3))

        // 撤销 set:94001 精确恢复 f1/f2 为已收集（与套组清空前的 c2 一致）
        val afterUndoSet = u3.undoOperation("set:94001", c3)!!
        assertEquals(setOf("f1", "f2", "f3", "f4"), afterUndoSet.second)
        assertTrue(afterUndoSet.first.canUndo("kind:insect"))

        // 撤销 kind:insect 独立恢复 i1 为已收集
        val afterUndoInsect = afterUndoSet.first.undoOperation("kind:insect", afterUndoSet.second)!!
        assertEquals(setOf("f1", "f2", "f3", "f4", "i1"), afterUndoInsect.second)
    }

    @Test
    fun wholeBookOperationAndExternalToggleInvalidateOverlappingUndo() {
        val allIds = listOf("f1", "f2", "i1")
        val (u1, c1) = HandbookProgressUndoState.EMPTY.recordOperation(
            targetKey = "kind:fish",
            itemIds = listOf("f1", "f2"),
            currentCollectedIds = emptySet(),
            action = ProgressBatchAction.SELECT_ALL,
        )
        assertTrue(u1.canUndo("kind:fish"))

        // 整本清空覆盖 f1/f2 -> 使 kind:fish 撤销自动失效，并保留整本撤销
        val (u2, c2) = u1.recordOperation(
            targetKey = HandbookProgressUndoState.WHOLE_BOOK_TARGET_KEY,
            itemIds = allIds,
            currentCollectedIds = c1,
            action = ProgressBatchAction.CLEAR_ALL,
        )
        assertEquals(emptySet<String>(), c2)
        assertFalse(u2.canUndo("kind:fish"))
        assertTrue(u2.canUndo(HandbookProgressUndoState.WHOLE_BOOK_TARGET_KEY))

        // 外部单点勾选 f1 -> 涉及 f1 的整本撤销自动失效
        val u3 = u2.invalidateForExternalChange(setOf("f1"))
        assertFalse(u3.canUndo(HandbookProgressUndoState.WHOLE_BOOK_TARGET_KEY))
    }
}
