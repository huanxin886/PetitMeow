package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class RunLogComposerStopTest {

    private val ctx = RunLogContext(currentTaskName = "DailyTask")

    @Test
    fun agentStoppedTaskLoggedAsFailedWhenTaskFinishedNotCancelled() {
        val composer = RunLogComposer(onMetric = null)
        composer.compose(
            RunnerEvent.Callback("Tasker.Task.Starting", """{"entry":"Daily"}"""),
            id = 1L,
            atMillis = 1_000L,
            context = ctx,
        )
        // Framework emits post_stop marker while task is running
        assertNull(
            composer.compose(
                RunnerEvent.Callback("Tasker.Task.Starting", """{"entry":"MaaTaskerPostStop"}"""),
                id = 2L,
                atMillis = 2_000L,
                context = ctx,
            ),
        )
        // Task callback completes after stop — held pending TaskFinished
        assertNull(
            composer.compose(
                RunnerEvent.Callback("Tasker.Task.Succeeded", """{"entry":"Daily","status":"cancelled"}"""),
                id = 3L,
                atMillis = 3_000L,
                context = ctx,
            ),
        )
        // Shell did NOT cancel -> agent-initiated stop must be logged as Error / Failed
        val resolved = composer.compose(
            RunnerEvent.TaskFinished(index = 0, success = false, cancelled = false),
            id = 4L,
            atMillis = 3_100L,
            context = ctx,
        )
        assertEquals(RunLogKind.Error, resolved?.kind)
        assertEquals(RunLogTaskMark(RunLogTaskEdge.Failed, "DailyTask"), resolved?.task)
        assertTrue(resolved?.text is UiText.Resource)
    }

    @Test
    fun shellCancelledTaskLoggedAsCancelledInfoWithoutFailedMark() {
        val composer = RunLogComposer(onMetric = null)
        composer.compose(
            RunnerEvent.Callback("Tasker.Task.Starting", """{"entry":"Daily"}"""),
            id = 1L,
            atMillis = 1_000L,
            context = ctx,
        )
        assertNull(
            composer.compose(
                RunnerEvent.Callback("Tasker.Task.Starting", """{"entry":"MaaTaskerPostStop"}"""),
                id = 2L,
                atMillis = 1_500L,
                context = ctx,
            ),
        )
        assertNull(
            composer.compose(
                RunnerEvent.Callback("Tasker.Task.Failed", """{"entry":"Daily"}"""),
                id = 3L,
                atMillis = 2_000L,
                context = ctx,
            ),
        )
        val resolved = composer.compose(
            RunnerEvent.TaskFinished(index = 0, success = false, cancelled = true),
            id = 4L,
            atMillis = 2_100L,
            context = ctx,
        )
        assertEquals(RunLogKind.Info, resolved?.kind)
        assertNull(resolved?.task)
        val res = resolved?.text as UiText.Resource
        assertEquals(R.string.run_log_task_elapsed, res.resId)
        val inner = res.args.first() as UiText.Resource
        assertEquals(R.string.run_log_task_cancelled, inner.resId)
    }
}
