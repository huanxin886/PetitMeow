package com.aliothmoon.maafw.maa

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.runner.InferenceEp
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class MaaResourceInferenceConfigTest {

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
}
