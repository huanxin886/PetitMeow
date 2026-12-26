package com.aliothmoon.maafw.runner

import android.content.Context
import android.content.pm.ApplicationInfo
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.maa.MaaFrameworkLibrary
import com.aliothmoon.maafw.project.PiInstaller
import com.sun.jna.Pointer
import io.mockk.every
import io.mockk.mockk
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.util.concurrent.CopyOnWriteArrayList

/**
 * 回归验证 KT-05：
 * 1. `LocalAccessibilityRunnerPort._events` 无界按需缓冲，高并发突发事件下不丢 `AgentOutput` / `ExecutionFinished`；
 * 2. `InProcOutputRelay` 保持 `onDirectAgentOutput` 直通，同时把普通 stdout/stderr 行聚合成批并在 `close()` 刷空；
 * 3. `stop()` 仅在 `!failureStopRequested` 时先落盘 `USER_CANCEL` `stop_signal.json` 再调 `MaaTaskerPostStop`；
 *    `stopForFailure()` 先落盘 `BUSINESS_FAILURE` `stop_signal.json` 再调 `MaaTaskerPostStop`，不被迟到的 `stop()` 覆写；
 *    `finalizeWorkerRun()` 结束时清理 `stop_signal.json`。
 */
class LocalAccessibilityStopSignalAndEventsTest {

    @get:Rule
    val temp = TemporaryFolder()

    private fun newPort(): LocalAccessibilityRunnerPort {
        val appInfo = ApplicationInfo().apply {
            sourceDir = "/apk"
            nativeLibraryDir = "/lib"
        }
        val context = mockk<Context>(relaxed = true) {
            every { applicationContext } returns this
            every { applicationInfo } returns appInfo
            every { cacheDir } returns temp.newFolder("cache")
        }
        val installer = mockk<PiInstaller>()
        every { installer.installedDir() } returns temp.newFolder("pi")
        return LocalAccessibilityRunnerPort(
            context = context,
            installer = installer,
            runMode = { RunMode.FOREGROUND },
            debugMode = { false },
            saveOnError = { true },
        ).apply {
            onCancelGestures = {}
            onStopCapture = {}
        }
    }

    private fun samplePlan(configId: String = "cfg-kt05") = RunPlan(
        projectName = "PetitMeow",
        projectVersion = "0.4.3",
        controller = ControllerDefinition(),
        resource = ResourceDefinition("default", listOf("./resource")),
        runConfigurationId = RunConfigurationId(configId),
        tasks = listOf(
            RuntimeTask(
                taskName = "PetitCoastalFishing",
                entry = "PetitCoastalFishing",
                pipelineOverrides = emptyList(),
                label = "Coastal",
                taskInstanceId = "inst-1",
                taskAttempt = 1,
            ),
        ),
        agents = emptyList(),
    )

    @Test
    fun `stop writes USER_CANCEL stop_signal before MaaTaskerPostStop and finalizeWorkerRun clears it`() = runBlocking {
        val port = newPort()
        val resultDir = temp.newFolder("res-user-stop")
        val channel = AgentResultChannel(resultDir)
        val stopSignalFile = File(resultDir, AgentResultChannel.STOP_SIGNAL_FILE)

        var observedSignalAtPostStop: String? = null
        val fakeLib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            every { MaaTaskerPostStop(any()) } answers {
                observedSignalAtPostStop = stopSignalFile.takeIf { it.isFile }?.readText(Charsets.UTF_8)
                1L
            }
        }
        port.libraryProvider = { fakeLib }

        val run = port.tryAcquireRun(samplePlan(), "exec-user-stop")!!
        run.resultChannel.set(channel)
        run.attachTasker(Pointer(0x7001L))

        port.stop()

        assertNotNull("stop_signal.json must be written BEFORE MaaTaskerPostStop", observedSignalAtPostStop)
        val parsed = Json.parseToJsonElement(observedSignalAtPostStop!!).jsonObject
        assertEquals("exec-user-stop", parsed["executionId"]!!.jsonPrimitive.content)
        assertEquals(StopOrigin.USER_CANCEL.name, parsed["stopOrigin"]!!.jsonPrimitive.content)
        assertEquals("TASK_CANCELLED", parsed["errorCode"]!!.jsonPrimitive.content)

        // finalizeWorkerRun 必须清理 stop_signal.json，防止污染下一轮
        port.finalizeWorkerRun(run, ExecutionResult.Cancelled(emptyList())) {}
        assertFalse("stop_signal.json must be cleared on finalizeWorkerRun", stopSignalFile.exists())
    }

    @Test
    fun `stopForFailure writes failure stop_signal before PostStop and late user stop does not overwrite it`() = runBlocking {
        val port = newPort()
        val resultDir = temp.newFolder("res-failure-stop")
        val channel = AgentResultChannel(resultDir)
        val stopSignalFile = File(resultDir, AgentResultChannel.STOP_SIGNAL_FILE)

        val observedSignals = CopyOnWriteArrayList<String?>()
        val fakeLib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            every { MaaTaskerPostStop(any()) } answers {
                observedSignals += stopSignalFile.takeIf { it.isFile }?.readText(Charsets.UTF_8)
                1L
            }
        }
        port.libraryProvider = { fakeLib }

        val run = port.tryAcquireRun(samplePlan(), "exec-fail-stop")!!
        run.resultChannel.set(channel)
        run.attachTasker(Pointer(0x7002L))

        port.stopForFailure(
            expectedExecutionId = "exec-fail-stop",
            errorCode = "CONFIG_ACK_REJECTED",
            reason = "semantic hash mismatch",
            stopOrigin = StopOrigin.BUSINESS_FAILURE,
        )
        assertEquals(1, observedSignals.size)
        val firstSignal = Json.parseToJsonElement(observedSignals.first()!!).jsonObject
        assertEquals("exec-fail-stop", firstSignal["executionId"]!!.jsonPrimitive.content)
        assertEquals(StopOrigin.BUSINESS_FAILURE.name, firstSignal["stopOrigin"]!!.jsonPrimitive.content)
        assertEquals("CONFIG_ACK_REJECTED", firstSignal["errorCode"]!!.jsonPrimitive.content)
        assertEquals("semantic hash mismatch", firstSignal["reason"]!!.jsonPrimitive.content)

        // 迟到的用户 stop() 绝不能把 BUSINESS_FAILURE 覆盖成 USER_CANCEL
        port.stop()
        val afterUserStop = Json.parseToJsonElement(stopSignalFile.readText(Charsets.UTF_8)).jsonObject
        assertEquals(StopOrigin.BUSINESS_FAILURE.name, afterUserStop["stopOrigin"]!!.jsonPrimitive.content)
        assertEquals("CONFIG_ACK_REJECTED", afterUserStop["errorCode"]!!.jsonPrimitive.content)

        port.finalizeWorkerRun(
            run,
            ExecutionResult.CompletedWithFailures(
                taskResults = emptyList(),
                errorCode = "CONFIG_ACK_REJECTED",
                stopOrigin = StopOrigin.BUSINESS_FAILURE,
            ),
        ) {}
        assertFalse(stopSignalFile.exists())
    }

    @Test
    fun `inProcOutputRelay delivers immediate receipt lines synchronously while batching normal stdout and stderr`() {
        val immediateLines = CopyOnWriteArrayList<Pair<String, Boolean>>()
        val batchedChunks = CopyOnWriteArrayList<Pair<String, Boolean>>()

        LocalAccessibilityRunnerPort.InProcOutputRelay(
            onImmediateLine = { line, fromStderr -> immediateLines += line to fromStderr },
            onBatchedOutput = { batch, fromStderr -> batchedChunks += batch to fromStderr },
        ).use { relay ->
            val receiptLine = """@@PETIT:TASK_RESULT@@ {"execution_id":"e1","outcome":"SUCCEEDED"}"""
            relay.accept(receiptLine, false)
            // 直通回执必须同步立即可见，不等待 30ms 批窗口
            assertEquals(1, immediateLines.size)
            assertEquals(receiptLine, immediateLines.single().first)

            for (i in 1..120) {
                relay.accept("stdout-line-$i", false)
            }
            for (i in 1..10) {
                relay.accept("stderr-line-$i", true)
            }
        }

        // close() 刷空后：总行数无丢失，且远少于逐行 131 次投递
        val stdoutLines = batchedChunks.filter { !it.second }.flatMap { it.first.split('\n') }
        val stderrLines = batchedChunks.filter { it.second }.flatMap { it.first.split('\n') }
        assertEquals(121, stdoutLines.size)
        assertEquals(10, stderrLines.size)
        assertTrue("Expected batch aggregation (< 20 chunks), got ${batchedChunks.size}", batchedChunks.size < 20)
    }

    @Test
    fun `events SharedFlow does not drop events beyond 256 when collector lags behind`() = runBlocking {
        val port = newPort()
        val totalToEmit = 400
        val received = CopyOnWriteArrayList<RunnerEventEnvelope>()
        val subscribed = CompletableDeferred<Unit>()
        val allowDrain = CompletableDeferred<Unit>()

        val collector = launch(Dispatchers.Default) {
            port.events.collect { env ->
                // 首条到达后阻塞模拟无障碍后台节流，迫使剩余 399+1 条全部积压在 _events 缓冲中
                if (received.isEmpty()) {
                    allowDrain.await()
                }
                received += env
                if (env.event is RunnerEvent.ExecutionFinished) {
                    throw kotlinx.coroutines.CancellationException("done")
                }
            }
        }
        // 确保 collector 已挂上订阅
        launch(Dispatchers.Default) {
            Thread.sleep(50L)
            subscribed.complete(Unit)
        }
        subscribed.await()

        val run = port.tryAcquireRun(samplePlan(), "exec-burst")!!
        // 通过 InProcOutputRelay + 手动 emit（经真实 events flow）验证超过 256 条不丢消息与 ExecutionFinished
        val emitMethod = LocalAccessibilityRunnerPort::class.java.getDeclaredMethod(
            "emit",
            String::class.java,
            String::class.java,
            RunnerEvent::class.java,
        ).apply { isAccessible = true }

        for (i in 1..totalToEmit) {
            emitMethod.invoke(port, "exec-burst", "Coastal", RunnerEvent.AgentOutput("line-$i", false))
        }
        port.finalizeWorkerRun(run, ExecutionResult.Completed(emptyList())) {}

        allowDrain.complete(Unit)
        collector.join()

        assertEquals(totalToEmit + 1, received.size)
        assertTrue(received.last().event is RunnerEvent.ExecutionFinished)
    }
}
