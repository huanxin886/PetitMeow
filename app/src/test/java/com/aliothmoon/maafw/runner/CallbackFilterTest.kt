package com.aliothmoon.maafw.runner

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class CallbackFilterTest {

    @Test
    fun `callbacks somebody reads pass`() {
        listOf(
            "Resource.Loading.Starting",
            "Controller.Action.Succeeded",
            "Tasker.Task.Starting",
            "Tasker.Task.Failed",
            "Node.PipelineNode.Starting",
            "Node.PipelineNode.Failed",
            "Node.PipelineNode.Cancelled",
            // 本仓 Phase H3 TelemetryStdoutRouter 额外消费的细粒度遥测回调
            "Node.Recognition.Starting",
            "Node.Recognition.Failed",
            "Node.Action.Succeeded",
            "Node.WaitFreezes.Starting",
        ).forEach { assertTrue(it, CallbackFilter.isConsumed(it, NO_FOCUS)) }
    }

    @Test
    fun `unconsumed high-frequency callbacks without focus are dropped`() {
        listOf(
            "Node.NextList.Starting",
            "Node.NextList.Succeeded",
            "Node.RecognitionNode.Starting",
            "Node.ActionNode.Succeeded",
            "Node.Transition",
        ).forEach { assertFalse(it, CallbackFilter.isConsumed(it, NO_FOCUS)) }
    }

    @Test
    fun `focus gets through on any callback`() {
        assertTrue(
            CallbackFilter.isConsumed("Node.NextList.Failed", """{"focus":{"Node.NextList.Failed":"没找到"}}"""),
        )
    }

    /** 只配 trace 的没有正文，遥测要读 */
    @Test
    fun `trace-only focus gets through`() {
        assertTrue(
            CallbackFilter.isConsumed(
                "Node.NextList.Failed",
                """{"focus":{"Node.NextList.Failed":{"trace":true}}}""",
            ),
        )
    }

    /** 整份 focus 挂在该节点的每条回调上，只有自己有模板的那条要发 */
    @Test
    fun `focus declared for another message does not count`() {
        assertFalse(
            CallbackFilter.isConsumed("Node.NextList.Failed", """{"focus":{"Node.Action.Succeeded":"买到了"}}"""),
        )
    }

    /** 空事件名要报成 MalformedCallback */
    @Test
    fun `an empty message is still reported`() {
        assertTrue(CallbackFilter.isConsumed("", "{}"))
    }

    private companion object {
        const val NO_FOCUS = """{"focus":null,"name":"A"}"""
    }
}
