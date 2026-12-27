package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.i18n.UiText
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

private const val EXECUTION_ID = "e1"

@OptIn(ExperimentalCoroutinesApi::class)
class GameFpsWatcherTest {

    private class QueueReader(vararg values: Float?) : GameFpsReader {
        private val queue = ArrayDeque(values.toList())
        var readCount = 0
            private set

        override suspend fun readGameFps(): Float? {
            readCount++
            return queue.removeFirstOrNull() ?: queue.lastOrNull()
        }
    }

    private class RecordingJournal : RunJournal {
        val notes = mutableListOf<Pair<RunNote, UiText>>()

        override suspend fun begin(plan: RunPlan, executionId: String) = Unit
        override suspend fun end(executionId: String, reason: RunEndReason) = Unit
        override fun note(executionId: String, level: RunNote, text: UiText) {
            notes += level to text
        }
    }

    @Test
    fun `polling publishes valid values and unknown clears the display`() = runTest {
        val reader = QueueReader(60f, null)
        val watcher = GameFpsWatcher(reader, DiscardingRunJournal, backgroundScope)

        watcher.start(EXECUTION_ID)
        advanceTimeBy(1_001)
        assertEquals(60f, watcher.fps.value)

        advanceTimeBy(1_000)
        assertNull(watcher.fps.value)

        watcher.stop()
        assertEquals(2, reader.readCount)
    }

    @Test
    fun `sustained low fps logs once`() = runTest {
        val journal = RecordingJournal()
        val watcher = GameFpsWatcher(object : GameFpsReader {
            override suspend fun readGameFps(): Float? = 25f
        }, journal, backgroundScope)
        val advisor = GameFpsAdvisor()

        repeat(15) { watcher.pollOnce(EXECUTION_ID, advisor) }
        repeat(5) { watcher.pollOnce(EXECUTION_ID, advisor) }

        assertEquals(1, journal.notes.size)
        assertEquals(RunNote.Error, journal.notes.single().first)
    }

    @Test
    fun `sustained degraded fps logs a warning`() = runTest {
        val journal = RecordingJournal()
        val watcher = GameFpsWatcher(object : GameFpsReader {
            override suspend fun readGameFps(): Float? = 40f
        }, journal, backgroundScope)
        val advisor = GameFpsAdvisor()

        repeat(15) { watcher.pollOnce(EXECUTION_ID, advisor) }

        assertEquals(listOf(RunNote.Warning), journal.notes.map { it.first })
    }

    @Test
    fun `unreadable remote does not log low fps`() = runTest {
        val journal = RecordingJournal()
        val watcher = GameFpsWatcher(object : GameFpsReader {
            override suspend fun readGameFps(): Float? = null
        }, journal, backgroundScope)
        val advisor = GameFpsAdvisor()

        repeat(GameFpsAdvisor.DEFAULT_WINDOW_SIZE + GameFpsAdvisor.DEFAULT_MAX_IDLE_STREAK) {
            watcher.pollOnce(EXECUTION_ID, advisor)
        }

        assertNull(watcher.fps.value)
        assertEquals(emptyList<Pair<RunNote, UiText>>(), journal.notes)
    }

    /** 每轮自带判定器：上一轮报过的低帧率，新一轮照样要报 */
    @Test
    fun `a restarted round advises again`() = runTest {
        val journal = RecordingJournal()
        val watcher = GameFpsWatcher(object : GameFpsReader {
            override suspend fun readGameFps(): Float? = 25f
        }, journal, backgroundScope)

        watcher.start(EXECUTION_ID)
        advanceTimeBy(GameFpsAdvisor.DEFAULT_WINDOW_SIZE * 1_000L + 1)
        watcher.start("e2")
        advanceTimeBy(GameFpsAdvisor.DEFAULT_WINDOW_SIZE * 1_000L + 1)
        watcher.stop()

        assertEquals(2, journal.notes.size)
    }

    /** binder 读数取消不掉：读的途中被停了，回来的那次不能把旧帧率写回已清空的状态 */
    @Test
    fun `a read that lands after stop is dropped`() = runTest {
        lateinit var watcher: GameFpsWatcher
        watcher = GameFpsWatcher(object : GameFpsReader {
            override suspend fun readGameFps(): Float? {
                watcher.stop()
                return 60f
            }
        }, DiscardingRunJournal, backgroundScope)

        watcher.start(EXECUTION_ID)
        advanceTimeBy(1_001)

        assertNull(watcher.fps.value)
    }

    @Test
    fun `warnLowFps false publishes fps without logging low or degraded notes`() = runTest {
        val journal = RecordingJournal()
        val lowWatcher = GameFpsWatcher(
            reader = object : GameFpsReader {
                override suspend fun readGameFps(): Float? = 25f
            },
            journal = journal,
            scope = backgroundScope,
            warnLowFps = false,
        )
        val lowAdvisor = GameFpsAdvisor()
        repeat(GameFpsAdvisor.DEFAULT_WINDOW_SIZE + 5) { lowWatcher.pollOnce(EXECUTION_ID, lowAdvisor) }
        assertEquals(25f, lowWatcher.fps.value)

        val degradedWatcher = GameFpsWatcher(
            reader = object : GameFpsReader {
                override suspend fun readGameFps(): Float? = 40f
            },
            journal = journal,
            scope = backgroundScope,
            warnLowFps = false,
        )
        val degradedAdvisor = GameFpsAdvisor()
        repeat(GameFpsAdvisor.DEFAULT_WINDOW_SIZE + 5) { degradedWatcher.pollOnce(EXECUTION_ID, degradedAdvisor) }
        assertEquals(40f, degradedWatcher.fps.value)

        assertEquals(emptyList<Pair<RunNote, UiText>>(), journal.notes)
    }

    @Test
    fun `start polling with warnLowFps false suppresses low fps log`() = runTest {
        val journal = RecordingJournal()
        val watcher = GameFpsWatcher(
            reader = object : GameFpsReader {
                override suspend fun readGameFps(): Float? = 28f
            },
            journal = journal,
            scope = backgroundScope,
            warnLowFps = false,
        )

        watcher.start(EXECUTION_ID)
        advanceTimeBy(GameFpsAdvisor.DEFAULT_WINDOW_SIZE * 1_000L + 1)
        assertEquals(28f, watcher.fps.value)
        watcher.stop()

        assertNull(watcher.fps.value)
        assertEquals(emptyList<Pair<RunNote, UiText>>(), journal.notes)
    }

    @Test
    fun `pure preview mode polls fps without run journal notes and stops cleanly on detach`() = runTest {
        val journal = RecordingJournal()
        val reader = QueueReader(30f, 29f, 28f)
        val watcher = GameFpsWatcher(reader, journal, backgroundScope, warnLowFps = true)

        watcher.setPreviewActive(true)
        advanceTimeBy(1_001)
        assertEquals(30f, watcher.fps.value)

        // 纯预览态即使持续低于默认低帧阈值也不写自动任务日志
        advanceTimeBy(GameFpsAdvisor.DEFAULT_WINDOW_SIZE * 1_000L)
        assertEquals(emptyList<Pair<RunNote, UiText>>(), journal.notes)

        watcher.setPreviewActive(false)
        assertNull(watcher.fps.value)
        val readsAtDetach = reader.readCount
        advanceTimeBy(3_000)
        assertEquals(readsAtDetach, reader.readCount)
    }

    @Test
    fun `stopping background run keeps polling when preview remains active until preview detaches`() = runTest {
        val reader = QueueReader(30f, 29f, 28f)
        val watcher = GameFpsWatcher(reader, DiscardingRunJournal, backgroundScope, warnLowFps = false)

        watcher.setPreviewActive(true)
        watcher.start(EXECUTION_ID)
        advanceTimeBy(1_001)
        assertEquals(30f, watcher.fps.value)

        // 结束任务后预览仍挂载，应无缝继续轮询不清空帧率
        watcher.stop()
        assertEquals(30f, watcher.fps.value)
        advanceTimeBy(1_000)
        assertEquals(29f, watcher.fps.value)

        // 离开预览后立刻停协程并清空
        watcher.setPreviewActive(false)
        assertNull(watcher.fps.value)
        val readsAfterDetach = reader.readCount
        advanceTimeBy(2_000)
        assertEquals(readsAfterDetach, reader.readCount)
    }

    @Test
    fun `parseGameFpsSourceFromVirtualDisplayInfo parses task_fps frame_count and degrades safely`() {
        assertEquals(
            GameFpsSourceKind.TASK_FPS,
            parseGameFpsSourceFromVirtualDisplayInfo("""{"displayId":5,"fpsSource":"task_fps"}"""),
        )
        assertEquals(
            GameFpsSourceKind.FRAME_COUNT,
            parseGameFpsSourceFromVirtualDisplayInfo("""{"displayId":5,"fpsSource":"frame_count"}"""),
        )
        assertEquals(
            GameFpsSourceKind.UNKNOWN,
            parseGameFpsSourceFromVirtualDisplayInfo("""{"displayId":5,"fpsSource":"none"}"""),
        )
        assertEquals(
            GameFpsSourceKind.UNKNOWN,
            parseGameFpsSourceFromVirtualDisplayInfo("""{"displayId":5}"""),
        )
        assertEquals(GameFpsSourceKind.UNKNOWN, parseGameFpsSourceFromVirtualDisplayInfo("not-json"))
        assertEquals(GameFpsSourceKind.UNKNOWN, parseGameFpsSourceFromVirtualDisplayInfo(null))
    }

    @Test
    fun `watcher probes fps source once per valid stream and triggers manual low fps hint only in pure preview`() =
        runTest {
            var currentFps: Float? = 15f
            var sourceReadCount = 0
            val reader = object : GameFpsReader {
                override suspend fun readGameFps(): Float? = currentFps
                override suspend fun readGameFpsSource(): GameFpsSourceKind {
                    sourceReadCount++
                    return GameFpsSourceKind.TASK_FPS
                }
            }
            val watcher = GameFpsWatcher(reader, DiscardingRunJournal, backgroundScope, warnLowFps = false)

            watcher.setPreviewActive(true)
            // 连续 4 拍 <= 18 FPS 尚未达 5 拍门槛；但首拍后已识别出真实采样源且不重复查询
            repeat(4) { advanceTimeBy(1_000) }
            advanceTimeBy(1)
            assertEquals(15f, watcher.fps.value)
            assertEquals(GameFpsSourceKind.TASK_FPS, watcher.fpsSource.value)
            assertEquals(1, sourceReadCount)
            assertEquals(false, watcher.manualLowFpsHint.value)

            // 第 5 拍持续低帧 -> 触发轻量主屏手操提示（绝不篡改真实 15f 帧率）
            advanceTimeBy(1_000)
            assertEquals(15f, watcher.fps.value)
            assertEquals(true, watcher.manualLowFpsHint.value)
            assertEquals(1, sourceReadCount)

            // 画面静止（0 FPS）不误清也不误增
            currentFps = 0f
            advanceTimeBy(1_000)
            assertEquals(true, watcher.manualLowFpsHint.value)

            // 恢复 30 FPS 连续 2 拍自动撤回提示
            currentFps = 30f
            advanceTimeBy(1_000)
            assertEquals(true, watcher.manualLowFpsHint.value)
            advanceTimeBy(1_000)
            assertEquals(false, watcher.manualLowFpsHint.value)

            // 再次持续低帧后一旦启动自动任务，立刻清空纯手操低帧提示
            currentFps = 15f
            repeat(5) { advanceTimeBy(1_000) }
            assertEquals(true, watcher.manualLowFpsHint.value)
            watcher.start(EXECUTION_ID)
            assertEquals(false, watcher.manualLowFpsHint.value)

            // 停任务并断开预览后归零全部状态
            watcher.stop()
            watcher.setPreviewActive(false)
            assertNull(watcher.fps.value)
            assertEquals(GameFpsSourceKind.UNKNOWN, watcher.fpsSource.value)
            assertEquals(false, watcher.manualLowFpsHint.value)
        }

    @Test
    fun `watcher forwards positive run fps samples to callback without leaking preview or zero samples`() =
        runTest {
            var currentFps: Float? = 30.5f
            val received = mutableListOf<Pair<String, Float>>()
            val reader = object : GameFpsReader {
                override suspend fun readGameFps(): Float? = currentFps
            }
            val watcher = GameFpsWatcher(
                reader = reader,
                journal = DiscardingRunJournal,
                scope = backgroundScope,
                warnLowFps = false,
                onRunFpsSample = { execId, fps -> received += execId to fps },
            )

            // 纯手动预览态不向运行指标回调写入
            watcher.setPreviewActive(true)
            advanceTimeBy(1_000)
            advanceTimeBy(1)
            assertTrue(received.isEmpty())

            // 自动任务运行期仅上报正有限帧率，静止画面 0f 与 null 不写入
            watcher.start(EXECUTION_ID)
            advanceTimeBy(1_000)
            runCurrent()
            currentFps = 0f
            advanceTimeBy(1_000)
            runCurrent()
            currentFps = null
            advanceTimeBy(1_000)
            runCurrent()
            currentFps = 29.75f
            advanceTimeBy(1_000)
            runCurrent()
            watcher.stop()
            watcher.setPreviewActive(false)

            assertEquals(listOf(EXECUTION_ID to 30.5f, EXECUTION_ID to 29.75f), received)
        }
}
