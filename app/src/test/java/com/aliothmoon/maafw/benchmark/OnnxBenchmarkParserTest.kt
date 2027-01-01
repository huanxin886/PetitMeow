package com.aliothmoon.maafw.benchmark

import java.io.File
import java.nio.file.Files
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * ONNX 模型测速 JNI 契约与 schema v1 JSON 报告解析/优雅降级单测。
 */
class OnnxBenchmarkParserTest {

    @Test
    fun `parses valid schema v1 benchmark report with multiple models and fallback info`() {
        val rawJson = """
            {
              "schema_version": 1,
              "tool": "petit.benchmark",
              "iterations": 20,
              "warmup": 3,
              "models": [
                {
                  "model_key": "fish_det_v7_int8",
                  "ok": true,
                  "load_ms": 18.42,
                  "mean_ms": 21.15,
                  "p50_ms": 20.5,
                  "p95_ms": 24.8,
                  "p99_ms": 26.1,
                  "min_ms": 19.2,
                  "max_ms": 27.0,
                  "requested_backend": "xnnpack",
                  "actual_backend": "xnnpack",
                  "execution_provider": "XnnpackExecutionProvider",
                  "fallback_to_cpu": false,
                  "fallback_reason": "",
                  "error_code": ""
                },
                {
                  "model_key": "coastal_seg_int8",
                  "ok": true,
                  "load_ms": 12.1,
                  "mean_ms": 15.6,
                  "p50_ms": 14.9,
                  "p95_ms": 18.2,
                  "p99_ms": 19.0,
                  "min_ms": 13.4,
                  "max_ms": 19.5,
                  "requested_backend": "xnnpack",
                  "actual_backend": "cpu",
                  "execution_provider": "CPUExecutionProvider",
                  "fallback_to_cpu": true,
                  "fallback_reason": "dynamic_shape_unsupported",
                  "error_code": ""
                },
                {
                  "model_key": "missing_model",
                  "ok": false,
                  "error_code": "MODEL_MISSING"
                }
              ],
              "thresholds_ms": {
                "excellent": 40.0,
                "good": 75.0,
                "fair": 120.0
              },
              "combined_p50_ms": 35.4,
              "grade": "excellent",
              "grade_zh": "优秀"
            }
        """.trimIndent()

        val result = OnnxBenchmarkBridge.runBenchmark(
            modelsDir = "/data/local/models",
            threads = 4,
            warmup = 3,
            runs = 20,
            invoker = { _, _, _, _ -> rawJson },
        )

        assertTrue(result is OnnxBenchmarkCallResult.Success)
        val report = (result as OnnxBenchmarkCallResult.Success).report
        assertEquals(1, report.schemaVersion)
        assertEquals(20, report.iterations)
        assertEquals(3, report.warmup)
        assertEquals(3, report.models.size)
        assertEquals(2, report.succeededCount)
        assertEquals(1, report.failedCount)
        assertTrue(report.isSuccess)
        assertEquals(35.4, report.combinedP50Ms!!, 1e-6)
        assertEquals(OnnxBenchmarkGrade.EXCELLENT, report.grade)

        val second = report.models[1]
        assertEquals("coastal_seg_int8", second.modelKey)
        assertTrue(second.fallbackToCpu)
        assertEquals("dynamic_shape_unsupported", second.fallbackReason)

        val third = report.models[2]
        assertFalse(third.ok)
        assertEquals("MODEL_MISSING", third.errorCode)
    }

    @Test
    fun `derives grade from combined_p50_ms when grade field omitted and handles top-level errors`() {
        val noGradeJson = """
            {
              "schema_version": 1,
              "iterations": 10,
              "warmup": 2,
              "models": [
                { "model_key": "m1", "ok": true, "p50_ms": 82.0 }
              ],
              "combined_p50_ms": 82.0
            }
        """.trimIndent()
        val parsed = OnnxBenchmarkBridge.parseReportJson(noGradeJson).getOrThrow()
        assertEquals(OnnxBenchmarkGrade.FAIR, parsed.grade)
        assertEquals(OnnxBenchmarkGrade.GOOD, OnnxBenchmarkGrade.fromCombinedP50(60.0))
        assertEquals(OnnxBenchmarkGrade.SLOW, OnnxBenchmarkGrade.fromCombinedP50(150.0))

        val errorJson = """{"ok": false, "error_code": "ORT_UNAVAILABLE", "error": "ONNX Runtime not loaded"}"""
        val errRes = OnnxBenchmarkBridge.runBenchmark(
            modelsDir = "/tmp/models",
            invoker = { _, _, _, _ -> errorJson },
        )
        assertTrue(errRes is OnnxBenchmarkCallResult.Failure)
        val failure = errRes as OnnxBenchmarkCallResult.Failure
        assertEquals("ORT_UNAVAILABLE", failure.errorCode)
        assertEquals("ONNX Runtime not loaded", failure.message)
    }

    @Test
    fun `gracefully degrades on UnsatisfiedLinkError invalid json and clamps parameters`() {
        var capturedArgs: List<Int>? = null
        val unavail = OnnxBenchmarkBridge.runBenchmark(
            modelsDir = "/tmp/models",
            threads = 99,
            warmup = -5,
            runs = 999,
            invoker = { _, t, w, r ->
                capturedArgs = listOf(t, w, r)
                throw UnsatisfiedLinkError("symbol missing")
            },
        )
        assertTrue(unavail is OnnxBenchmarkCallResult.Unavailable)
        assertEquals(
            listOf(OnnxBenchmarkBridge.MAX_THREADS, OnnxBenchmarkBridge.MIN_WARMUP, OnnxBenchmarkBridge.MAX_RUNS),
            capturedArgs,
        )

        val badJson = OnnxBenchmarkBridge.runBenchmark(
            modelsDir = "/tmp/models",
            invoker = { _, _, _, _ -> "not-json" },
        )
        assertTrue(badJson is OnnxBenchmarkCallResult.Failure)
        assertEquals("INVALID_BENCHMARK_JSON", (badJson as OnnxBenchmarkCallResult.Failure).errorCode)

        val emptyDir = OnnxBenchmarkBridge.runBenchmark(modelsDir = "   ")
        assertTrue(emptyDir is OnnxBenchmarkCallResult.Failure)
        assertEquals("MODELS_DIR_EMPTY", (emptyDir as OnnxBenchmarkCallResult.Failure).errorCode)
    }

    @Test
    fun `resolveDefaultModelsDir prefers model-hotfix when onnx exists and counts files`() {
        val piRoot = Files.createTempDirectory("onnx_bench_pi").toFile()
        try {
            val resourceModelDir = File(piRoot, "resource/model").apply { mkdirs() }
            File(resourceModelDir, "fish.onnx").writeBytes(byteArrayOf(1, 2, 3))
            assertEquals(resourceModelDir, OnnxBenchmarkBridge.resolveDefaultModelsDir(piRoot))
            assertEquals(1, OnnxBenchmarkBridge.countOnnxFiles(resourceModelDir))

            val hotfixModelDir = File(piRoot, "model-hotfix/model").apply { mkdirs() }
            File(hotfixModelDir, "fish_v7.onnx").writeBytes(byteArrayOf(4, 5, 6))
            assertEquals(hotfixModelDir, OnnxBenchmarkBridge.resolveDefaultModelsDir(piRoot))
            assertNotNull(OnnxBenchmarkBridge.parseReportJson("""{"schema_version":1,"models":[]}""").getOrNull())
        } finally {
            piRoot.deleteRecursively()
        }
    }
}
