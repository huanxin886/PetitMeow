package com.aliothmoon.maafw.telemetry

import com.aliothmoon.maafw.maa.MaaMsg
import com.aliothmoon.maafw.runner.RunnerEvent
import io.sentry.ISpan
import io.sentry.SpanStatus
import java.lang.reflect.Proxy
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class RunTracerCancelSpanTest {

    private class FakeSpan(
        val op: String,
        val desc: String,
    ) {
        val data = mutableMapOf<String, Any>()
        val children = mutableListOf<FakeSpan>()
        var finishedStatus: SpanStatus? = null

        fun asProxy(): ISpan = Proxy.newProxyInstance(
            ISpan::class.java.classLoader,
            arrayOf(ISpan::class.java),
        ) { _, method, args ->
            when (method.name) {
                "startChild" -> {
                    val childOp = args?.getOrNull(0)?.toString().orEmpty()
                    val childDesc = args?.getOrNull(1)?.toString().orEmpty()
                    FakeSpan(childOp, childDesc).also(children::add).asProxy()
                }
                "setData" -> {
                    val k = args?.getOrNull(0)?.toString()
                    val v = args?.getOrNull(1)
                    if (k != null && v != null) data[k] = v
                    Unit
                }
                "setTag" -> Unit
                "finish" -> {
                    finishedStatus = args?.getOrNull(0) as? SpanStatus
                    Unit
                }
                else -> when (method.returnType) {
                    java.lang.Boolean.TYPE -> false
                    java.lang.Integer.TYPE -> 0
                    java.lang.Long.TYPE -> 0L
                    else -> null
                }
            }
        } as ISpan
    }

    @Test
    fun cancelledPipelineNodeRecordsCancelledSpanAndDurationWithoutFailure() {
        var now = 1_000L
        lateinit var rootTx: FakeSpan
        val failures = mutableListOf<TaskFailure>()
        val tracer = RunTracer(
            startTransaction = { name, op -> FakeSpan(op, name).also { rootTx = it }.asProxy() },
            clock = { now },
            onTaskFailure = failures::add,
        )

        tracer.onEvent("exec-1", RunnerEvent.Progress("Daily", completed = 0, total = 1))
        tracer.onEvent(
            "exec-1",
            RunnerEvent.Callback(MaaMsg.TASKER_TASK_STARTING, """{"task_id":42}"""),
        )
        now = 1_200L
        tracer.onEvent(
            "exec-1",
            RunnerEvent.Callback(
                MaaMsg.NODE_PIPELINE_NODE_STARTING,
                """{"task_id":42,"node_id":7,"name":"WaitHome"}""",
            ),
        )
        now = 1_550L
        tracer.onEvent(
            "exec-1",
            RunnerEvent.Callback(
                MaaMsg.NODE_PIPELINE_NODE_CANCELLED,
                """{"task_id":42,"node_id":7,"name":"WaitHome"}""",
            ),
        )
        tracer.onEvent(
            "exec-1",
            RunnerEvent.TaskFinished(index = 0, success = false, cancelled = true),
        )

        val taskSpan = rootTx.children.single()
        val nodeSpan = taskSpan.children.single()
        assertEquals("WaitHome", nodeSpan.desc)
        assertEquals(SpanStatus.CANCELLED, nodeSpan.finishedStatus)
        assertEquals(350L, nodeSpan.data["duration_ms"])
        assertEquals(0, taskSpan.data["failed_nodes"])
        assertTrue(failures.isEmpty())
    }
}
