package com.aliothmoon.maafw.benchmark

import io.github.huanxin886.petitmeow.core.json.AppJson
import java.io.File
import java.util.Locale
import kotlinx.coroutines.CancellationException
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.doubleOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonObject

/** 鱼塘双模型合并 P50 参考评级枚举（对齐 C++ `petit::BenchmarkGrade`）。 */
enum class OnnxBenchmarkGrade(val wire: String) {
    EXCELLENT("excellent"),
    GOOD("good"),
    FAIR("fair"),
    SLOW("slow"),
    UNKNOWN("unknown"),
    ;

    companion object {
        fun fromWire(raw: String?): OnnxBenchmarkGrade {
            val normalized = raw?.trim()?.lowercase(Locale.ROOT).orEmpty()
            return entries.firstOrNull { it.wire == normalized } ?: UNKNOWN
        }

        fun fromCombinedP50(
            combinedP50Ms: Double,
            thresholds: OnnxBenchmarkThresholds = OnnxBenchmarkThresholds(),
        ): OnnxBenchmarkGrade {
            if (!combinedP50Ms.isFinite() || combinedP50Ms < 0.0) return SLOW
            return when {
                combinedP50Ms <= thresholds.excellentMs -> EXCELLENT
                combinedP50Ms <= thresholds.goodMs -> GOOD
                combinedP50Ms <= thresholds.fairMs -> FAIR
                else -> SLOW
            }
        }
    }
}

/** 合并 P50 评级参考阈值（ms，对应 `ModelBenchmarkReport::thresholds_ms`）。 */
data class OnnxBenchmarkThresholds(
    val excellentMs: Double = 40.0,
    val goodMs: Double = 75.0,
    val fairMs: Double = 120.0,
)

/** 单个 ONNX 模型的推理测速明细（对应 `petit::ModelBenchmarkMetrics` + `model_key`）。 */
data class OnnxModelBenchmarkItem(
    val modelKey: String,
    val ok: Boolean,
    val loadMs: Double,
    val meanMs: Double,
    val p50Ms: Double,
    val p95Ms: Double,
    val p99Ms: Double,
    val minMs: Double,
    val maxMs: Double,
    val requestedBackend: String,
    val actualBackend: String,
    val executionProvider: String,
    val fallbackToCpu: Boolean,
    val fallbackReason: String,
    val errorCode: String,
)

/** 多模型 ONNX 推理测速汇总报告（对齐 C++ `ModelBenchmarkReport` schema_version=1）。 */
data class OnnxBenchmarkReport(
    val schemaVersion: Int,
    val tool: String,
    val iterations: Int,
    val warmup: Int,
    val models: List<OnnxModelBenchmarkItem>,
    val combinedP50Ms: Double?,
    val grade: OnnxBenchmarkGrade,
    val gradeZh: String,
    val thresholds: OnnxBenchmarkThresholds,
    val topLevelErrorCode: String = "",
    val topLevelError: String = "",
) {
    val hasModels: Boolean get() = models.isNotEmpty()
    val succeededCount: Int get() = models.count { it.ok }
    val failedCount: Int get() = models.count { !it.ok }
    val isSuccess: Boolean get() = topLevelErrorCode.isBlank() && models.isNotEmpty() && succeededCount > 0
}

/** ONNX 测速调用结果密封类型：显式区分成功、Native 符号缺失优雅降级与运行失败。 */
sealed interface OnnxBenchmarkCallResult {
    data class Success(
        val report: OnnxBenchmarkReport,
        val rawJson: String,
    ) : OnnxBenchmarkCallResult

    data class Unavailable(val reason: String) : OnnxBenchmarkCallResult

    data class Failure(
        val errorCode: String,
        val message: String,
        val rawJson: String = "",
    ) : OnnxBenchmarkCallResult
}

/**
 * ONNX 模型推理基准测速 JNI 桥接与 schema v1 报告解析器。
 *
 * 与 `app/src/main/native/bridge_benchmark.cpp`（编入 `libbridge.so`）严格对齐：
 * `Java_com_aliothmoon_maafw_benchmark_OnnxBenchmarkBridge_nativeRunOnnxBenchmark(
 *     JNIEnv*, jclass, jstring modelsDir, jint threads, jint warmup, jint runs)`
 */
object OnnxBenchmarkBridge {

    const val NATIVE_LIB_NAME: String = "bridge"
    const val SUPPORTED_SCHEMA_VERSION: Int = 1
    const val DEFAULT_THREADS: Int = 2
    const val MIN_THREADS: Int = 1
    const val MAX_THREADS: Int = 16
    const val DEFAULT_WARMUP: Int = 3
    const val MIN_WARMUP: Int = 0
    const val MAX_WARMUP: Int = 20
    const val DEFAULT_RUNS: Int = 20
    const val MIN_RUNS: Int = 1
    const val MAX_RUNS: Int = 200

    private val json = AppJson.Lenient

    /** `libbridge.so` 是否加载成功（单测/无原生库环境下安全降级为 false）。 */
    @Volatile
    var isNativeLibraryLoaded: Boolean = false
        private set

    init {
        isNativeLibraryLoaded = try {
            System.loadLibrary(NATIVE_LIB_NAME)
            true
        } catch (_: UnsatisfiedLinkError) {
            false
        } catch (_: SecurityException) {
            false
        }
    }

    /**
     * 调用 C++ ONNX 推理基准测试并返回 `ModelBenchmarkReport` JSON 字符串。
     * 注意：必须在后台线程调用，严禁阻塞 Android 主线程。
     */
    @JvmStatic
    external fun nativeRunOnnxBenchmark(
        modelsDir: String,
        threads: Int,
        warmup: Int,
        runs: Int,
    ): String

    /**
     * 安全执行 ONNX 模型测速并解析结构化报告：
     * - 自动校验并夹紧线程/预热/迭代参数；
     * - 捕获 `UnsatisfiedLinkError`（如旧版 `.so` 未导出该 JNI 符号或纯 JVM 环境）返回 [OnnxBenchmarkCallResult.Unavailable]；
     * - 绝不吞掉协程 [CancellationException]。
     */
    fun runBenchmark(
        modelsDir: String,
        threads: Int = DEFAULT_THREADS,
        warmup: Int = DEFAULT_WARMUP,
        runs: Int = DEFAULT_RUNS,
        invoker: ((modelsDir: String, threads: Int, warmup: Int, runs: Int) -> String)? = null,
    ): OnnxBenchmarkCallResult {
        val trimmedDir = modelsDir.trim()
        if (trimmedDir.isEmpty()) {
            return OnnxBenchmarkCallResult.Failure(
                errorCode = "MODELS_DIR_EMPTY",
                message = "Models directory path is empty",
            )
        }
        val safeThreads = threads.coerceIn(MIN_THREADS, MAX_THREADS)
        val safeWarmup = warmup.coerceIn(MIN_WARMUP, MAX_WARMUP)
        val safeRuns = runs.coerceIn(MIN_RUNS, MAX_RUNS)

        val rawJson = try {
            if (invoker != null) {
                invoker(trimmedDir, safeThreads, safeWarmup, safeRuns)
            } else {
                if (!isNativeLibraryLoaded) {
                    return OnnxBenchmarkCallResult.Unavailable("Native library lib$NATIVE_LIB_NAME.so is not loaded")
                }
                nativeRunOnnxBenchmark(trimmedDir, safeThreads, safeWarmup, safeRuns)
            }
        } catch (e: CancellationException) {
            throw e
        } catch (e: UnsatisfiedLinkError) {
            return OnnxBenchmarkCallResult.Unavailable(
                e.message?.takeIf { it.isNotBlank() } ?: "JNI symbol nativeRunOnnxBenchmark is unavailable",
            )
        } catch (e: Throwable) {
            return OnnxBenchmarkCallResult.Failure(
                errorCode = "NATIVE_CALL_EXCEPTION",
                message = e.message?.takeIf { it.isNotBlank() } ?: e.javaClass.simpleName,
            )
        }

        val parsed = parseReportJson(rawJson)
        val report = parsed.getOrElse { err ->
            return OnnxBenchmarkCallResult.Failure(
                errorCode = "INVALID_BENCHMARK_JSON",
                message = err.message ?: "Failed to parse ONNX benchmark JSON",
                rawJson = rawJson,
            )
        }
        if (report.topLevelErrorCode.isNotBlank() && report.models.isEmpty()) {
            return OnnxBenchmarkCallResult.Failure(
                errorCode = report.topLevelErrorCode,
                message = report.topLevelError.ifBlank { report.topLevelErrorCode },
                rawJson = rawJson,
            )
        }
        return OnnxBenchmarkCallResult.Success(report = report, rawJson = rawJson)
    }

    /**
     * 解析 `ModelBenchmarkReport` JSON（兼容 schema_version=1 标准报告及顶层 `ok`/`error_code`/`error` 诊断响应）。
     */
    fun parseReportJson(rawJson: String): Result<OnnxBenchmarkReport> {
        val trimmed = rawJson.trim()
        if (trimmed.isEmpty()) {
            return Result.failure(IllegalArgumentException("Empty benchmark JSON response"))
        }
        return try {
            val element = json.parseToJsonElement(trimmed)
            val root = element as? JsonObject
                ?: return Result.failure(IllegalArgumentException("Benchmark response root must be a JSON object"))

            val schemaVersion = root.intField("schema_version") ?: SUPPORTED_SCHEMA_VERSION
            val tool = root.stringField("tool").ifBlank { "petit.benchmark" }
            val iterations = (root.intField("iterations") ?: 0).coerceAtLeast(0)
            val warmup = (root.intField("warmup") ?: 0).coerceAtLeast(0)

            val topOk = root.booleanField("ok")
            val topErrorCode = root.stringField("error_code").ifBlank {
                if (topOk == false) "BENCHMARK_FAILED" else ""
            }
            val topError = root.stringField("error").ifBlank {
                root.stringField("message")
            }

            val thresholdsObj = root["thresholds_ms"] as? JsonObject
            val thresholds = OnnxBenchmarkThresholds(
                excellentMs = thresholdsObj?.finiteDoubleField("excellent") ?: 40.0,
                goodMs = thresholdsObj?.finiteDoubleField("good") ?: 75.0,
                fairMs = thresholdsObj?.finiteDoubleField("fair") ?: 120.0,
            )

            val modelsArray = root["models"] as? JsonArray
            val models = modelsArray?.mapNotNull { itemEl ->
                val obj = itemEl as? JsonObject ?: return@mapNotNull null
                parseModelItem(obj)
            }.orEmpty()

            if (modelsArray == null && topErrorCode.isBlank() && topOk != false) {
                return Result.failure(IllegalArgumentException("Missing 'models' array in benchmark report"))
            }

            val combinedP50 = root.finiteDoubleField("combined_p50_ms")
            val parsedGrade = OnnxBenchmarkGrade.fromWire(root.stringField("grade"))
            val effectiveGrade = when {
                parsedGrade != OnnxBenchmarkGrade.UNKNOWN -> parsedGrade
                combinedP50 != null -> OnnxBenchmarkGrade.fromCombinedP50(combinedP50, thresholds)
                else -> OnnxBenchmarkGrade.UNKNOWN
            }
            val gradeZh = root.stringField("grade_zh")

            Result.success(
                OnnxBenchmarkReport(
                    schemaVersion = schemaVersion,
                    tool = tool,
                    iterations = iterations,
                    warmup = warmup,
                    models = models,
                    combinedP50Ms = combinedP50,
                    grade = effectiveGrade,
                    gradeZh = gradeZh,
                    thresholds = thresholds,
                    topLevelErrorCode = topErrorCode,
                    topLevelError = topError,
                ),
            )
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Result.failure(e)
        }
    }

    /** 推导本地 ONNX 模型目录：优先 `<piRoot>/model-hotfix/model`（含 `.onnx` 时），否则 `<piRoot>/resource/model`。 */
    fun resolveDefaultModelsDir(piRoot: File): File {
        val candidates = listOf(
            File(piRoot, "model-hotfix/model"),
            File(piRoot, "resource/model"),
            File(piRoot, "model"),
        )
        for (dir in candidates) {
            if (dir.isDirectory && countOnnxFiles(dir) > 0) {
                return dir
            }
        }
        return File(piRoot, "resource/model")
    }

    /** 统计目录树下 `.onnx` 模型文件数量（用于测速前展示就绪状态）。 */
    fun countOnnxFiles(dir: File): Int {
        if (!dir.isDirectory) return 0
        return runCatching {
            dir.walkTopDown()
                .maxDepth(4)
                .count { it.isFile && it.name.endsWith(".onnx", ignoreCase = true) }
        }.getOrDefault(0)
    }

    private fun parseModelItem(obj: JsonObject): OnnxModelBenchmarkItem {
        val errorCode = obj.stringField("error_code")
        val okField = obj.booleanField("ok")
        val ok = okField ?: errorCode.isBlank()
        val key = obj.stringField("model_key").ifBlank {
            obj.stringField("model").ifBlank { "unknown" }
        }
        return OnnxModelBenchmarkItem(
            modelKey = key,
            ok = ok,
            loadMs = (obj.finiteDoubleField("load_ms") ?: 0.0).coerceAtLeast(0.0),
            meanMs = (obj.finiteDoubleField("mean_ms") ?: 0.0).coerceAtLeast(0.0),
            p50Ms = (obj.finiteDoubleField("p50_ms") ?: 0.0).coerceAtLeast(0.0),
            p95Ms = (obj.finiteDoubleField("p95_ms") ?: 0.0).coerceAtLeast(0.0),
            p99Ms = (obj.finiteDoubleField("p99_ms") ?: 0.0).coerceAtLeast(0.0),
            minMs = (obj.finiteDoubleField("min_ms") ?: 0.0).coerceAtLeast(0.0),
            maxMs = (obj.finiteDoubleField("max_ms") ?: 0.0).coerceAtLeast(0.0),
            requestedBackend = obj.stringField("requested_backend"),
            actualBackend = obj.stringField("actual_backend"),
            executionProvider = obj.stringField("execution_provider"),
            fallbackToCpu = obj.booleanField("fallback_to_cpu") ?: false,
            fallbackReason = obj.stringField("fallback_reason"),
            errorCode = errorCode,
        )
    }

    private fun JsonObject.stringField(key: String): String =
        (this[key] as? JsonPrimitive)?.contentOrNull?.trim().orEmpty()

    private fun JsonObject.intField(key: String): Int? =
        (this[key] as? JsonPrimitive)?.intOrNull

    private fun JsonObject.booleanField(key: String): Boolean? =
        (this[key] as? JsonPrimitive)?.booleanOrNull

    private fun JsonObject.finiteDoubleField(key: String): Double? =
        (this[key] as? JsonPrimitive)?.doubleOrNull?.takeIf { it.isFinite() }
}
