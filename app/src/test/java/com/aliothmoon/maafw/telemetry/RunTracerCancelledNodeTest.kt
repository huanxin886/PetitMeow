package com.aliothmoon.maafw.telemetry

import com.aliothmoon.maafw.maa.MaaMsg
import com.aliothmoon.maafw.runner.FocusChannel
import com.aliothmoon.maafw.runner.FocusMessage
import com.aliothmoon.maafw.runner.RunnerEvent
import io.mockk.every
import io.mockk.mockk
import io.sentry.ISpan
import io.sentry.SpanStatus
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** MaaFramework v6.0.0 Node.PipelineNode.Cancelled 追踪单测。 */
class RunTracerCancelledNodeTest {

    @Test
    fun `cancelled pipeline node is traced with CANCELLED status and duration`() {
        val nodeData = mutableMapOf<String, Any>()
        var nodeFinishedStatus: SpanStatus? = null
        val nodeSpan = mockk<ISpan>(relaxed = true) {
            every { setData(any(), any()) } answers {
                nodeData[firstArg()] = secondArg()
            }
            every { finish(any<SpanStatus>()) } answers {
                nodeFinishedStatus = firstArg()
            }
        }
        val taskSpan = mockk<ISpan>(relaxed = true) {
            every { startChild("petitmeow.node", "Collect") } returns nodeSpan
        }
        val txSpan = mockk<ISpan>(relaxed = true) {
            every { startChild("petitmeow.task", "启动游戏") } returns taskSpan
        }

        var now = 1_000L
        val tracer = RunTracer(
            startTransaction = { _, _ -> txSpan },
            clock = { now },
        )

        tracer.onEvent("exec-1", RunnerEvent.Progress("启动游戏", 0, 1))
        tracer.onEvent(
            "exec-1",
            RunnerEvent.Focus(
                focus = FocusMessage(
                    message = MaaMsg.NODE_PIPELINE_NODE_STARTING,
                    content = "",
                    channels = emptySet(),
                    trace = false,
                ),
                details = """{"task_id":7,"node_id":3,"name":"Collect"}""",
            ),
        )
        now = 1_250L
        tracer.onEvent(
            "exec-1",
            RunnerEvent.Focus(
                focus = FocusMessage(
                    message = MaaMsg.NODE_PIPELINE_NODE_CANCELLED,
                    content = "",
                    channels = emptySet(),
                    trace = true,
                ),
                details = """{"task_id":7,"node_id":3,"name":"Collect"}""",
            ),
        )

        assertEquals(SpanStatus.CANCELLED, nodeFinishedStatus)
        assertNull(nodeData["stage"])
        assertEquals(250L, nodeData["duration_ms"])
        assertTrue(nodeData.containsKey("duration_ms"))
    }
}
