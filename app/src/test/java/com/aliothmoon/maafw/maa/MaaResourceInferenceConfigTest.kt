package com.aliothmoon.maafw.maa

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.runner.InferenceEp
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference

class MaaResourceInferenceConfigTest {

    @Before
    fun setUp() {
        MaaResourceInferenceConfig.resetOpenMpPinForTest()
    }

    @After
    fun tearDown() {
        MaaResourceInferenceConfig.resetOpenMpPinForTest()
    }

    @Test
    fun `default build uses onnx backend and keeps Android ORT default on CPU EP`() {
        assertEquals(MaaResourceInferenceConfig.BACKEND_ONNX, BuildConfig.MAFW_INFERENCE_BACKEND)
        assertFalse(MaaResourceInferenceConfig.isNcnnBackend)
        assertEquals(listOf(InferenceEp.AUTO, InferenceEp.NCNN, InferenceEp.CPU), InferenceEp.SELECTABLE_OPTIONS)
        assertEquals("auto", InferenceEp.AUTO.wire)
        assertEquals("ncnn", InferenceEp.NCNN.wire)
        assertEquals("cpu", InferenceEp.CPU.wire)
        assertEquals(InferenceEp.AUTO, InferenceEp.fromWire("xnnpack"))
        assertEquals(InferenceEp.NCNN, InferenceEp.fromWire("ncnn"))
    }

    @Test
    fun `onnx backend does not override MaaResource options`() {
        val calls = mutableListOf<Pair<Int, Int>>()

        val ok = MaaResourceInferenceConfig.configure(MaaResourceInferenceConfig.BACKEND_ONNX) { key, value ->
            calls += key to value
            true
        }

        assertTrue(ok)
        assertTrue(calls.isEmpty())
    }

    @Test
    fun `ncnn backend configures NCNN execution provider and CPU device`() {
        val calls = mutableListOf<Pair<Int, Int>>()

        val ok = MaaResourceInferenceConfig.configure(MaaResourceInferenceConfig.BACKEND_NCNN) { key, value ->
            calls += key to value
            true
        }

        assertTrue(ok)
        assertEquals(
            listOf(
                MaaResOption.INFERENCE_EXECUTION_PROVIDER to MaaInferenceExecutionProvider.NCNN,
                MaaResOption.INFERENCE_DEVICE to MaaInferenceDevice.CPU,
            ),
            calls,
        )
    }

    @Test
    fun `ncnn backend returns false when MaaResourceSetOption rejects`() {
        val ok = MaaResourceInferenceConfig.configure(MaaResourceInferenceConfig.BACKEND_NCNN) { _, _ -> false }
        assertFalse(ok)
    }

    @Test
    fun `onnx backend still pins OpenMP on dedicated daemon thread before returning and stays idempotent`() {
        val callerThread = Thread.currentThread()
        val pinThreadRef = AtomicReference<Thread?>()
        val calls = AtomicInteger(0)
        val warns = mutableListOf<String>()

        val first = MaaResourceInferenceConfig.pinOpenMpRuntime(
            backend = MaaResourceInferenceConfig.BACKEND_ONNX,
            onWarn = { warns += it },
            pinAction = {
                calls.incrementAndGet()
                pinThreadRef.set(Thread.currentThread())
            },
        )
        // pinOpenMpRuntime 返回前回调必须已完成，且在独立守护线程上执行并持续存活
        val pinThread = pinThreadRef.get()
        assertTrue(first)
        assertEquals(1, calls.get())
        assertTrue(warns.isEmpty())
        assertNotEquals(callerThread, pinThread)
        assertEquals(MaaResourceInferenceConfig.OPENMP_PIN_THREAD_NAME, pinThread?.name)
        assertTrue("OpenMP pin thread must be daemon", pinThread?.isDaemon == true)
        assertTrue("OpenMP pin thread must remain alive after pin returns", pinThread?.isAlive == true)

        // 多次调用（无论 onnx 或 ncnn）幂等仅执行一次
        assertTrue(
            MaaResourceInferenceConfig.pinOpenMpRuntime(
                backend = MaaResourceInferenceConfig.BACKEND_ONNX,
                onWarn = { warns += it },
                pinAction = { calls.incrementAndGet() },
            ),
        )
        assertTrue(
            MaaResourceInferenceConfig.pinOpenMpRuntime(
                backend = MaaResourceInferenceConfig.BACKEND_NCNN,
                onWarn = { warns += it },
                pinAction = { calls.incrementAndGet() },
            ),
        )
        assertEquals(1, calls.get())
        assertTrue(warns.isEmpty())
    }

    @Test
    fun `ncnn backend pins OpenMP on dedicated daemon thread`() {
        val calls = AtomicInteger(0)
        val isDaemonRef = AtomicReference<Boolean>(false)

        val ok = MaaResourceInferenceConfig.pinOpenMpRuntime(
            backend = MaaResourceInferenceConfig.BACKEND_NCNN,
            pinAction = {
                calls.incrementAndGet()
                isDaemonRef.set(Thread.currentThread().isDaemon)
            },
        )

        assertTrue(ok)
        assertEquals(1, calls.get())
        assertTrue(isDaemonRef.get())
    }

    @Test
    fun `missing libncnn suppresses warning on onnx build but warns on ncnn build`() {
        val onnxWarns = mutableListOf<String>()
        val onnxOk = MaaResourceInferenceConfig.pinOpenMpRuntime(
            backend = MaaResourceInferenceConfig.BACKEND_ONNX,
            onWarn = { onnxWarns += it },
            pinAction = { throw UnsatisfiedLinkError("Unable to load library 'ncnn'") },
        )
        assertFalse(onnxOk)
        assertTrue("onnx build must not spam onWarn when libncnn is absent, got $onnxWarns", onnxWarns.isEmpty())

        val ncnnWarns = mutableListOf<String>()
        val ncnnOk = MaaResourceInferenceConfig.pinOpenMpRuntime(
            backend = MaaResourceInferenceConfig.BACKEND_NCNN,
            onWarn = { ncnnWarns += it },
            pinAction = { throw UnsatisfiedLinkError("Unable to load library 'ncnn'") },
        )
        assertFalse(ncnnOk)
        assertEquals(1, ncnnWarns.size)
        assertTrue(ncnnWarns[0].contains("failed to pin the OpenMP runtime"))
    }
}
