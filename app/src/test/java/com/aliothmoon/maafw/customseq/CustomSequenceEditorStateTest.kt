package com.aliothmoon.maafw.customseq

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class CustomSequenceEditorStateTest {

    @Test
    fun `mutator handles add update duplicate reorder and remove cleanly`() {
        var doc = CustomSequenceDocument(name = "Test")
        doc = CustomSequenceEditorMutator.addStep(
            doc,
            CustomSequenceStep.Move("s1", CommonMoveDirection.FORWARD, 2000),
        )
        doc = CustomSequenceEditorMutator.addStep(
            doc,
            CustomSequenceStep.Tap("s2", 0.75, 0.60),
        )
        assertEquals(2, doc.steps.size)

        // 复制第一步并验证 ID 不冲突
        doc = CustomSequenceEditorMutator.duplicateStep(doc, 0)
        assertEquals(3, doc.steps.size)
        assertEquals(3, doc.steps.map { it.id }.toSet().size)

        // 排序：将最后一步移到首位
        doc = CustomSequenceEditorMutator.reorderStep(doc, 2, 0)
        assertTrue(doc.steps[0] is CustomSequenceStep.Tap)

        // 修改与删除
        doc = CustomSequenceEditorMutator.updateStep(doc, 0) {
            (it as CustomSequenceStep.Tap).copy(u = 0.25)
        }
        assertEquals(0.25, (doc.steps[0] as CustomSequenceStep.Tap).u, 1e-6)

        doc = CustomSequenceEditorMutator.removeStep(doc, 1)
        assertEquals(2, doc.steps.size)
        assertTrue(CustomSequenceValidator.validate(doc).isValid)
    }

    @Test
    fun `default pure movement document matches upstream 744 route`() {
        val doc = CustomSequenceEditorMutator.defaultPureMovementDocument()
        assertTrue(doc.isPureMovement)
        val common = CustomSequenceCodec.toCommonMovementSteps(doc)!!
        assertEquals(
            """[["backward","0.7"],["right","1"]]""",
            MovementStepsCodec.serializeTupleJson(common),
        )
    }
}
