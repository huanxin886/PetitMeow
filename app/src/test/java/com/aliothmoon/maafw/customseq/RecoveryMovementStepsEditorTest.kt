package com.aliothmoon.maafw.customseq

import com.aliothmoon.maafw.ui.customseq.RecoveryMovementMutator
import com.aliothmoon.maafw.ui.customseq.isRecoveryMovementStepsOption

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class RecoveryMovementStepsEditorTest {

    @Test
    fun `recovery option detector matches S1 AutoRecovery_Movements and PostHomeMovements`() {
        assertTrue(isRecoveryMovementStepsOption("AutoRecovery_Movements"))
        assertTrue(isRecoveryMovementStepsOption("CoastalUnstuck_PostHomeMovements"))
        assertFalse(isRecoveryMovementStepsOption("ShopBuy_ItemsList"))
        assertFalse(isRecoveryMovementStepsOption("CustomSeq_StepsJson"))
    }

    @Test
    fun `recovery mutator produces task_recovery PostHomeMovementStep compatible JSON`() {
        val defaults = RecoveryMovementMutator.defaultRoute()
        assertEquals(
            """[["backward","2"],["right","0.7"],["backward","2.5"],["right","2"]]""",
            RecoveryMovementMutator.serialize(defaults),
        )

        var steps = RecoveryMovementMutator.addStep(defaults, CommonMoveDirection.WAIT, 500)
        steps = RecoveryMovementMutator.updateStep(steps, 1) { it.copy(sprint = true) }
        steps = RecoveryMovementMutator.reorderStep(steps, 4, 0)
        steps = RecoveryMovementMutator.duplicateStep(steps, 0)
        steps = RecoveryMovementMutator.removeStep(steps, 0)

        val json = RecoveryMovementMutator.serialize(steps)
        val parsed = MovementStepsCodec.parse(json) as MovementStepsParseResult.Success
        assertEquals(5, parsed.steps.size)
        assertEquals(CommonMoveDirection.WAIT, parsed.steps[0].direction)
        assertEquals(500, parsed.steps[0].durationMs)
        assertTrue(parsed.steps[2].sprint)
    }
}
