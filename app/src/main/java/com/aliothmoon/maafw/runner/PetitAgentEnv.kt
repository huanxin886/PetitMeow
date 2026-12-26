package com.aliothmoon.maafw.runner

import android.content.Context
import android.hardware.display.DisplayManager
import android.os.Build
import android.util.DisplayMetrics
import android.view.Display
import android.view.Surface
import android.view.WindowInsets
import android.view.WindowManager
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import io.github.huanxin886.petitmeow.core.logging.TraceContext
import io.github.huanxin886.petitmeow.core.storage.AppStorageRegistry
import java.io.File
import java.util.Locale
import kotlin.math.roundToInt

/**
 * PetitMeow 共享接口契约（v0.1+）：
 * - 启动 `libpetit_agent.so` 时注入的 `PETIT_*` 环境变量（Shizuku / Root / Accessibility 全生效）
 * - `overrides/` 三层资源包追加规则
 * - 前台模式物理像素 `DisplayCutout` 横屏安全区读取与参考短边缩放传递
 */
object PetitAgentEnv {

    const val KEY_BACKEND_MODE = "PETIT_BACKEND_MODE"
    const val KEY_DISPLAY_MODE = "PETIT_DISPLAY_MODE"
    const val KEY_SAFE_INSETS = "PETIT_SAFE_INSETS"
    const val KEY_SAFE_INSETS_REF_SHORT_SIDE = "PETIT_SAFE_INSETS_REF_SHORT_SIDE"
    const val KEY_DISPLAY_DPI = "PETIT_DISPLAY_DPI"
    const val KEY_DISPLAY_SHORT_SIDE = "PETIT_DISPLAY_SHORT_SIDE"
    const val KEY_OVERRIDES_DIR = "PETIT_OVERRIDES_DIR"
    const val KEY_HOTFIX_DIR = "PETIT_HOTFIX_DIR"
    const val KEY_HOTFIX_1080P_DIR = "PETIT_HOTFIX_1080P_DIR"
    const val KEY_MODEL_HOTFIX_DIR = "PETIT_MODEL_HOTFIX_DIR"
    const val KEY_ORT_THREADS = "PETIT_ORT_THREADS"
    const val KEY_ORT_CACHE_DIR = "PETIT_ORT_CACHE_DIR"
    const val KEY_INFERENCE_EP = "PETIT_INFERENCE_EP"
    const val KEY_CPU_AFFINITY = "PETIT_CPU_AFFINITY"
    const val KEY_NCNN_FP16 = "PETIT_NCNN_FP16"
    const val KEY_EXPERIMENTAL_MOBILE_MODELS = "PETIT_EXPERIMENTAL_MOBILE_MODELS"
    const val KEY_MODEL_PRECISION_COASTAL_SEG = "PETIT_MODEL_PRECISION_COASTAL_SEG"
    const val KEY_MODEL_PRECISION_FISH_DET = "PETIT_MODEL_PRECISION_FISH_DET"
    const val KEY_MODEL_PRECISION_RETICLE_CLS = "PETIT_MODEL_PRECISION_RETICLE_CLS"
    const val KEY_MODEL_PRECISION_INLAND_SEG = "PETIT_MODEL_PRECISION_INLAND_SEG"
    const val KEY_MODEL_PRECISION_BEACH_SEG = "PETIT_MODEL_PRECISION_BEACH_SEG"
    const val KEY_MODEL_PRECISION_BEACHCOMBING_DET = "PETIT_MODEL_PRECISION_BEACHCOMBING_DET"
    const val KEY_MODEL_PRECISION_BEACHCOMBING_DET_CROP = "PETIT_MODEL_PRECISION_BEACHCOMBING_DET_CROP"
    const val KEY_MODEL_PRECISION_CHOP_TILE_SEG = "PETIT_MODEL_PRECISION_CHOP_TILE_SEG"
    const val KEY_MODEL_PRECISION_CHOP_VIEWGEN_SEG = "PETIT_MODEL_PRECISION_CHOP_VIEWGEN_SEG"
    const val KEY_ACCOUNT_SALT_FILE = "PETIT_ACCOUNT_SALT_FILE"
    const val KEY_MULTI_ACCOUNT_STATS = "PETIT_MULTI_ACCOUNT_STATS"
    const val KEY_FISH_DET_LUT = "PETIT_FISH_DET_LUT"
    const val KEY_FISH_DET_LUT_MODE = "PETIT_FISH_DET_LUT_MODE"
    const val KEY_FISH_DET_LUT_DARK_LUMA_THRESHOLD = "PETIT_FISH_DET_LUT_DARK_LUMA_THRESHOLD"
    const val KEY_FISH_DET_LUT_GAMMA_MIN = "PETIT_FISH_DET_LUT_GAMMA_MIN"
    const val KEY_FISH_DET_LUT_WB = "PETIT_FISH_DET_LUT_WB"
    const val KEY_FISH_DET_LUT_GAIN_MAX = "PETIT_FISH_DET_LUT_GAIN_MAX"
    const val KEY_FISH_DET_LUT_UPDATE_INTERVAL = "PETIT_FISH_DET_LUT_UPDATE_INTERVAL"
    const val KEY_LOG_LEVEL = "PETIT_LOG_LEVEL"
    const val KEY_TRACE_ID = "PETIT_TRACE_ID"
    const val KEY_SPAN_ID = "PETIT_SPAN_ID"
    const val KEY_RUN_ID = "PETIT_RUN_ID"
    /** 全模型统一视觉遥测采图开关：仅当主遥测与二级「帮助我们优化」开关均开启时注入 `"1"`，默认不注入（严格关闭）。 */
    const val KEY_VISION_TELEMETRY_CAPTURE = "PETIT_VISION_TELEMETRY_CAPTURE"
    /** Shizuku/Root 特权侧动态解析的游戏地图缓存目录候选列表（以 `|` 分隔，避免与 Windows 盘符 `:` 冲突）。 */
    const val KEY_BPP_CACHE_ROOT = "PETIT_BPP_CACHE_ROOT"
    /** Shizuku/Root 特权侧动态解析的目标游戏客户端包名。 */
    const val KEY_GAME_PACKAGE = "PETIT_GAME_PACKAGE"
    /** Shizuku/Root 特权侧动态解析的目标游戏所在 Android 用户空间 ID（非负整数，如 0 或分身 999）。 */
    const val KEY_GAME_USER_ID = "PETIT_GAME_USER_ID"

    const val LOG_LEVEL_DEBUG = "debug"
    const val LOG_LEVEL_INFO = "info"

    private const val MAX_ENV_RUN_ID_LENGTH = 128

    private const val MIN_VALID_DISPLAY_DPI = 80
    private const val MAX_VALID_DISPLAY_DPI = 1200
    private const val MIN_VALID_DISPLAY_SHORT_SIDE = 360
    private const val MAX_VALID_DISPLAY_SHORT_SIDE = 4320

    const val OVERRIDES_DIR_NAME = AppStorageRegistry.DIR_PI_OVERRIDES
    const val HOTFIX_DIR_NAME = AppStorageRegistry.DIR_PI_HOTFIX
    const val MODEL_HOTFIX_DIR_NAME = AppStorageRegistry.DIR_PI_MODEL_HOTFIX
    const val RUNTIME_DIR_NAME = "runtime"
    const val ORT_OPT_CACHE_DIR_NAME = "ort_opt_cache"
    const val ACCOUNT_SALT_FILE_NAME = AppStorageRegistry.FILE_ACCOUNT_SALT

    data class SafeInsets(
        val left: Int = 0,
        val top: Int = 0,
        val right: Int = 0,
        val bottom: Int = 0,
        /** 读取该安全区时对应的物理屏幕短边像素；0 表示调用方已对齐目标帧坐标系，无需再缩放。 */
        val refShortSide: Int = 0,
    ) {
        fun format(): String = "$left,$top,$right,$bottom"

        /**
         * 将安全区像素从 [refShortSide] 等比缩放到 [frameHeight]（帧短边高度），
         * 避免物理 1264p 安全区直接扣在 720p 帧上造成双重偏移。
         */
        fun scaleToFrameHeight(frameHeight: Int): SafeInsets {
            if (refShortSide <= 0 || frameHeight <= 0 || refShortSide == frameHeight) {
                return this
            }
            val ratio = frameHeight.toDouble() / refShortSide.toDouble()
            fun scaleEdge(value: Int): Int =
                if (value <= 0) 0 else (value * ratio).roundToInt().coerceAtLeast(0)
            return SafeInsets(
                left = scaleEdge(left),
                top = scaleEdge(top),
                right = scaleEdge(right),
                bottom = scaleEdge(bottom),
                refShortSide = frameHeight,
            )
        }

        companion object {
            val ZERO = SafeInsets(0, 0, 0, 0, 0)
        }
    }

    fun backendModeValue(backend: RemoteBackend): String = when (backend) {
        RemoteBackend.SHIZUKU -> "shizuku"
        RemoteBackend.ROOT -> "root"
        RemoteBackend.ACCESSIBILITY -> "accessibility"
    }

    fun displayModeValue(runMode: RunMode, backend: RemoteBackend): String =
        if (backend == RemoteBackend.ACCESSIBILITY || runMode == RunMode.FOREGROUND) {
            "foreground"
        } else {
            "virtual"
        }

    /** 与 App「调试模式」联动的跨端 C++ 运行期日志级别：开启调试传 `"debug"`，关闭传 `"info"`。 */
    fun logLevelValue(debugMode: Boolean): String =
        if (debugMode) LOG_LEVEL_DEBUG else LOG_LEVEL_INFO

    internal fun sanitizeRunIdForEnv(runId: String?): String? {
        val raw = runId?.trim()?.takeIf(String::isNotEmpty) ?: return null
        val cleaned = buildString(minOf(raw.length, MAX_ENV_RUN_ID_LENGTH)) {
            for (c in raw) {
                if (length >= MAX_ENV_RUN_ID_LENGTH) break
                if (c >= ' ' && c != '\u007F') append(c)
            }
        }.trim()
        return cleaned.ifEmpty { null }
    }

    fun overridesDir(piRoot: File): File = File(piRoot, OVERRIDES_DIR_NAME)

    fun ortCacheDir(piRoot: File): File = File(File(piRoot, RUNTIME_DIR_NAME), ORT_OPT_CACHE_DIR_NAME)

    fun hotfixDir(piRoot: File): File = File(piRoot, HOTFIX_DIR_NAME)

    fun hotfixResourceDir(piRoot: File): File = File(hotfixDir(piRoot), "resource")

    fun hotfixResource1080pDir(piRoot: File): File = File(hotfixDir(piRoot), "resource_1080p")

    fun modelHotfixDir(piRoot: File): File = File(piRoot, MODEL_HOTFIX_DIR_NAME)

    fun hasEffectiveModelHotfixFiles(piRoot: File): Boolean {
        val modelDir = File(modelHotfixDir(piRoot), "model")
        return modelDir.isDirectory && modelDir.walkTopDown().any { it.isFile }
    }

    fun accountSaltFile(piRoot: File): File = File(piRoot, ACCOUNT_SALT_FILE_NAME)

    /**
     * 将主应用侧本地加盐文件同步复制到 [piRoot]/account_salt.bin，供非镜像与 Shizuku/Root 镜像模式共享同一份本地 salt。
     * 失败时静默返回 false，不阻塞主任务启动。
     */
    fun syncAccountSaltToPiRoot(piRoot: File, sourceSaltFile: File?): Boolean {
        if (sourceSaltFile == null || !sourceSaltFile.isFile) return false
        return runCatching {
            val target = accountSaltFile(piRoot)
            if (sourceSaltFile.canonicalPath == target.canonicalPath) return@runCatching true
            target.parentFile?.mkdirs()
            val bytes = sourceSaltFile.readBytes()
            if (bytes.isEmpty()) return@runCatching false
            if (!target.isFile || !target.readBytes().contentEquals(bytes)) {
                io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
                    .writeBytesAtomic(target = target, bytes = bytes, maintainBackup = false)
                    .ok
            } else {
                true
            }
        }.getOrDefault(false)
    }

    /**
     * 构造 PetitMeow 共享环境变量；前台携带有效 [SafeInsets.refShortSide] 时附带参考短边供 C++ 按帧高缩放，
     * 传入有效 [displayDpi]（80..1200）时透传 `PETIT_DISPLAY_DPI`，传入有效 [displayShortSide]（360..4320）
     * 时透传 `PETIT_DISPLAY_SHORT_SIDE`，供 C++ 在框架 720p 截帧下仍按真实物理短边换算 DPI 补偿灵敏度与速度上限；
     * [inferenceThreads] 非空时注入 `PETIT_ORT_THREADS`；[modelPrecisions] 按模型 ID 映射注入 `PETIT_MODEL_PRECISION_*`；
     * [accountSaltFile] / [multiAccountStatsEnabled] 供 C++ 侧 UID 识别器共享本地加盐文件与多账号开关。
     */
    fun build(
        backend: RemoteBackend,
        runMode: RunMode,
        piRoot: File,
        foregroundSafeInsets: SafeInsets,
        inferenceThreads: Int? = null,
        inferenceEp: InferenceEp? = null,
        aiCpuAffinity: Boolean? = null,
        aiNcnnFp16: Boolean? = null,
        experimentalMobileModels: Boolean? = null,
        modelPrecisions: Map<String, String> = emptyMap(),
        displayDpi: Int = 0,
        displayShortSide: Int? = null,
        accountSaltFile: String? = null,
        multiAccountStatsEnabled: Boolean? = null,
        fishDetLut: FishDetLutConfig? = null,
        debugMode: Boolean? = null,
        traceId: String? = null,
        spanId: String? = null,
        runId: String? = null,
        visionTelemetryCaptureEnabled: Boolean = false,
        probePiRoot: File = piRoot,
    ): Map<String, String> {
        val effectiveDisplay = displayModeValue(runMode, backend)
        val insets = if (effectiveDisplay == "virtual") SafeInsets.ZERO else foregroundSafeInsets
        return buildMap {
            put(KEY_BACKEND_MODE, backendModeValue(backend))
            put(KEY_DISPLAY_MODE, effectiveDisplay)
            put(KEY_SAFE_INSETS, insets.format())
            put(KEY_OVERRIDES_DIR, overridesDir(piRoot).absolutePath)
            put(KEY_ORT_CACHE_DIR, ortCacheDir(piRoot).absolutePath)
            if (hotfixResourceDir(probePiRoot).isDirectory) {
                put(KEY_HOTFIX_DIR, hotfixResourceDir(piRoot).absolutePath)
            }
            if (hotfixResource1080pDir(probePiRoot).isDirectory) {
                put(KEY_HOTFIX_1080P_DIR, hotfixResource1080pDir(piRoot).absolutePath)
            }
            if (modelHotfixDir(probePiRoot).isDirectory) {
                put(KEY_MODEL_HOTFIX_DIR, modelHotfixDir(piRoot).absolutePath)
            }
            if (effectiveDisplay == "foreground" && insets.refShortSide > 0) {
                put(KEY_SAFE_INSETS_REF_SHORT_SIDE, insets.refShortSide.toString())
            }
            if (displayDpi in MIN_VALID_DISPLAY_DPI..MAX_VALID_DISPLAY_DPI) {
                put(KEY_DISPLAY_DPI, displayDpi.toString())
            }
            if (displayShortSide != null && displayShortSide in MIN_VALID_DISPLAY_SHORT_SIDE..MAX_VALID_DISPLAY_SHORT_SIDE) {
                put(KEY_DISPLAY_SHORT_SIDE, displayShortSide.toString())
            }
            if (inferenceThreads != null) {
                put(KEY_ORT_THREADS, inferenceThreads.coerceAtLeast(0).toString())
            }
            if (inferenceEp != null) {
                put(KEY_INFERENCE_EP, inferenceEp.toSelectable().wire)
            }
            if (aiCpuAffinity != null) {
                put(KEY_CPU_AFFINITY, if (aiCpuAffinity) "1" else "0")
            }
            if (aiNcnnFp16 != null) {
                put(KEY_NCNN_FP16, if (aiNcnnFp16) "1" else "0")
            }
            if (experimentalMobileModels != null) {
                put(KEY_EXPERIMENTAL_MOBILE_MODELS, if (experimentalMobileModels) "1" else "0")
            }
            if (modelPrecisions.isNotEmpty()) {
                for (spec in ModelVariantScanner.MANAGED_MODELS) {
                    if (spec.mobileExpOnly || spec.envKey.isBlank()) continue
                    val raw = modelPrecisions[spec.modelId]?.trim()?.lowercase(Locale.ROOT)
                    if (!raw.isNullOrEmpty()) {
                        put(spec.envKey, raw)
                    }
                }
            }
            if (!accountSaltFile.isNullOrBlank()) {
                put(KEY_ACCOUNT_SALT_FILE, accountSaltFile)
            }
            if (multiAccountStatsEnabled != null) {
                put(KEY_MULTI_ACCOUNT_STATS, if (multiAccountStatsEnabled) "1" else "0")
            }
            if (fishDetLut != null && fishDetLut.enabled) {
                put(KEY_FISH_DET_LUT, "1")
                put(KEY_FISH_DET_LUT_MODE, FishDetLutConfig.sanitizeMode(fishDetLut.mode))
                put(
                    KEY_FISH_DET_LUT_DARK_LUMA_THRESHOLD,
                    FishDetLutConfig.formatPctDecimal(
                        FishDetLutConfig.clampDarkLumaThresholdPct(fishDetLut.darkLumaThresholdPct),
                    ),
                )
                put(
                    KEY_FISH_DET_LUT_GAMMA_MIN,
                    FishDetLutConfig.formatPctDecimal(
                        FishDetLutConfig.clampGammaMinPct(fishDetLut.gammaMinPct),
                    ),
                )
                put(KEY_FISH_DET_LUT_WB, if (fishDetLut.wbEnabled) "1" else "0")
                put(
                    KEY_FISH_DET_LUT_GAIN_MAX,
                    FishDetLutConfig.formatPctDecimal(
                        FishDetLutConfig.clampGainMaxPct(fishDetLut.gainMaxPct),
                    ),
                )
                put(
                    KEY_FISH_DET_LUT_UPDATE_INTERVAL,
                    FishDetLutConfig.sanitizeUpdateInterval(fishDetLut.updateInterval).toString(),
                )
            }
            if (debugMode != null) {
                put(KEY_LOG_LEVEL, logLevelValue(debugMode))
            }
            TraceContext.sanitizeTraceId(traceId)?.let { put(KEY_TRACE_ID, it) }
            TraceContext.sanitizeSpanId(spanId)?.let { put(KEY_SPAN_ID, it) }
            sanitizeRunIdForEnv(runId)?.let { put(KEY_RUN_ID, it) }
            if (visionTelemetryCaptureEnabled) {
                put(KEY_VISION_TELEMETRY_CAPTURE, "1")
            }
        }
    }

    /** 读取前台主屏真实 densityDpi（80..1200），不可用时返回 0 由 C++ 端按分辨率兜底。 */
    fun readForegroundDisplayDpi(context: Context): Int = runCatching {
        val dpi = context.resources?.displayMetrics?.densityDpi ?: 0
        if (dpi in MIN_VALID_DISPLAY_DPI..MAX_VALID_DISPLAY_DPI) dpi else 0
    }.getOrDefault(0)

    /** 由任意宽高提取合法物理短边像素（360..4320），宽高非正或越界时返回 null。 */
    internal fun resolveDisplayShortSide(width: Int, height: Int): Int? {
        if (width <= 0 || height <= 0) return null
        val shortSide = minOf(width, height)
        return shortSide.takeIf { it in MIN_VALID_DISPLAY_SHORT_SIDE..MAX_VALID_DISPLAY_SHORT_SIDE }
    }

    /**
     * 读取前台主屏真实物理短边像素（360..4320），不可用时返回 null 由 C++ 端回退 `frame_height`。
     * 优先走 WindowManager 获取完整物理边界（不受导航栏/状态栏裁切），不可用时回退 resources.displayMetrics。
     */
    fun readForegroundDisplayShortSide(context: Context): Int? {
        val fromWm = runCatching {
            val wm = context.getSystemService(Context.WINDOW_SERVICE) as? WindowManager ?: return@runCatching null
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                val bounds = wm.maximumWindowMetrics.bounds
                resolveDisplayShortSide(bounds.width(), bounds.height())
            } else {
                val dm = DisplayMetrics()
                @Suppress("DEPRECATION")
                wm.defaultDisplay.getRealMetrics(dm)
                resolveDisplayShortSide(dm.widthPixels, dm.heightPixels)
            }
        }.getOrNull()
        if (fromWm != null) return fromWm
        return runCatching {
            val dm = context.resources?.displayMetrics ?: return@runCatching null
            resolveDisplayShortSide(dm.widthPixels, dm.heightPixels)
        }.getOrNull()
    }

    /**
     * 将当前窗口的挖孔安全区规范化到横屏游戏坐标系：
     * - 窗口已为横屏（`boundsWidth >= boundsHeight`）：保留原始四边；
     * - 竖屏 App 启动横屏游戏（`boundsWidth < boundsHeight`）：按 [displayRotation] 区分方向，
     *   标准横屏（`ROTATION_90` / 默认）将竖屏顶部挖孔映射到横屏 `left`，
     *   反向横屏（`ROTATION_270`）将竖屏顶部挖孔映射到横屏 `right`，避免左右挖孔颠倒。
     */
    internal fun normalizeCutoutForLandscape(
        rawLeft: Int,
        rawTop: Int,
        rawRight: Int,
        rawBottom: Int,
        boundsWidth: Int,
        boundsHeight: Int,
        displayRotation: Int = Surface.ROTATION_90,
    ): SafeInsets {
        val l = rawLeft.coerceAtLeast(0)
        val t = rawTop.coerceAtLeast(0)
        val r = rawRight.coerceAtLeast(0)
        val b = rawBottom.coerceAtLeast(0)
        val shortSide = minOf(boundsWidth, boundsHeight).coerceAtLeast(0)
        return if (boundsWidth in 1..<boundsHeight) {
            if (displayRotation == Surface.ROTATION_270) {
                SafeInsets(
                    left = b,
                    top = l,
                    right = t,
                    bottom = r,
                    refShortSide = shortSide,
                )
            } else {
                SafeInsets(
                    left = t,
                    top = r,
                    right = b,
                    bottom = l,
                    refShortSide = shortSide,
                )
            }
        } else {
            SafeInsets(
                left = l,
                top = t,
                right = r,
                bottom = b,
                refShortSide = shortSide,
            )
        }
    }

    /**
     * 读取默认主屏当前旋转角；优先通过 DisplayManager（避免 ApplicationContext 在 API 30+ 调 context.display 抛异常），
     * 不可用时回退 WindowManager.defaultDisplay 与 `Surface.ROTATION_90`。
     */
    private fun readDisplayRotation(context: Context, wm: WindowManager): Int {
        val fromDm = runCatching {
            val dm = context.getSystemService(Context.DISPLAY_SERVICE) as? DisplayManager
            dm?.getDisplay(Display.DEFAULT_DISPLAY)?.rotation
        }.getOrNull()
        if (fromDm != null) return fromDm
        return runCatching {
            @Suppress("DEPRECATION")
            wm.defaultDisplay?.rotation
        }.getOrNull() ?: Surface.ROTATION_90
    }

    /**
     * 读取前台主屏安全区物理像素（仅避让 DisplayCutout 挖孔/刘海，并归一化到横屏坐标系与参考短边）。
     * 全屏沉浸式 Unity 游戏不会按系统手势条/导航栏内缩 HUD，绝不混入 `systemGestures()` / `navigationBars()`。
     * API 30+ 从 WindowManager.currentWindowMetrics 读取；API 28-29 回退 0,0,0,0。
     */
    fun readForegroundSafeInsets(context: Context): SafeInsets {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) {
            return SafeInsets.ZERO
        }
        return runCatching {
            val wm = context.getSystemService(Context.WINDOW_SERVICE) as WindowManager
            val metrics = wm.currentWindowMetrics
            val displayRotation = readDisplayRotation(context, wm)
            extractForegroundCutoutInsets(
                windowInsets = metrics.windowInsets,
                boundsWidth = metrics.bounds.width(),
                boundsHeight = metrics.bounds.height(),
                displayRotation = displayRotation,
            )
        }.getOrDefault(SafeInsets.ZERO)
    }

    internal fun extractForegroundCutoutInsets(
        windowInsets: WindowInsets,
        boundsWidth: Int,
        boundsHeight: Int,
        displayRotation: Int = Surface.ROTATION_90,
    ): SafeInsets {
        val cutoutInsets = windowInsets.getInsetsIgnoringVisibility(WindowInsets.Type.displayCutout())
        val cutout = windowInsets.displayCutout
        val left = maxOf(cutoutInsets.left, cutout?.safeInsetLeft ?: 0)
        val top = maxOf(cutoutInsets.top, cutout?.safeInsetTop ?: 0)
        val right = maxOf(cutoutInsets.right, cutout?.safeInsetRight ?: 0)
        val bottom = maxOf(cutoutInsets.bottom, cutout?.safeInsetBottom ?: 0)
        return normalizeCutoutForLandscape(
            rawLeft = left,
            rawTop = top,
            rawRight = right,
            rawBottom = bottom,
            boundsWidth = boundsWidth,
            boundsHeight = boundsHeight,
            displayRotation = displayRotation,
        )
    }

    /**
     * 解析资源包加载列表，按严格低->高优先级依次叠加：
     * `bundled -> [1080p] -> [hotfix/resource] -> [hotfix/resource_1080p（仅当 existingPaths 含 1080p 层）] -> [model-hotfix] -> [overrides]`。
     * 幂等防重复追加，保证用户本地 `overrides/` 始终处于最高优先级。
     */
    fun appendOverridesLayer(piRoot: File, existingPaths: List<String>): List<String> {
        val hotfixBase = hotfixResourceDir(piRoot).takeIf { it.isDirectory }
        val has1080p = has1080pBundleLayer(existingPaths)
        val hotfix1080p = if (has1080p) hotfixResource1080pDir(piRoot).takeIf { it.isDirectory } else null
        val modelHotfix = modelHotfixDir(piRoot).takeIf { hasEffectiveModelHotfixFiles(piRoot) }
        val overrides = findEffectiveOverridesResourceDir(piRoot)

        val candidates = listOfNotNull(hotfixBase, hotfix1080p, modelHotfix, overrides)
        if (candidates.isEmpty()) return existingPaths

        val baseList = existingPaths.toMutableList()
        var extractedOverrides: String? = null
        if (overrides != null && (hotfixBase != null || hotfix1080p != null || modelHotfix != null)) {
            val overridesIdx = baseList.indexOfFirst { sameDirectoryPath(it, overrides) }
            if (overridesIdx >= 0) {
                extractedOverrides = baseList.removeAt(overridesIdx)
            }
        }

        val layersToAppend = listOfNotNull(hotfixBase, hotfix1080p, modelHotfix)
        for (layer in layersToAppend) {
            if (baseList.none { sameDirectoryPath(it, layer) }) {
                baseList += layer.absolutePath
            }
        }

        if (overrides != null) {
            val existingOverride = extractedOverrides ?: overrides.absolutePath
            if (baseList.none { sameDirectoryPath(it, overrides) }) {
                baseList += existingOverride
            }
        }

        return if (baseList == existingPaths) existingPaths else baseList
    }

    internal fun has1080pBundleLayer(paths: List<String>): Boolean =
        paths.any { raw -> File(raw).name.contains("1080", ignoreCase = true) }

    internal fun sameDirectoryPath(rawPath: String, target: File): Boolean {
        val abs = target.absolutePath
        if (rawPath == abs) return true
        val targetCanon = runCatching { target.canonicalPath }.getOrDefault(abs)
        val rawCanon = runCatching { File(rawPath).canonicalPath }.getOrDefault(rawPath)
        return rawCanon == targetCanon
    }

    fun findEffectiveOverridesResourceDir(piRoot: File): File? {
        val overrides = overridesDir(piRoot)
        if (!overrides.isDirectory) return null
        val nestedResource = File(overrides, "resource")
        if (hasMaaBundleContent(nestedResource)) {
            return nestedResource
        }
        if (hasMaaBundleContent(overrides)) {
            return overrides
        }
        return null
    }

    private fun hasMaaBundleContent(dir: File): Boolean {
        if (!dir.isDirectory) return false
        val knownSubdirs = listOf("pipeline", "image", "model")
        if (knownSubdirs.any { sub ->
                val subDir = File(dir, sub)
                subDir.isDirectory && subDir.walkTopDown().any { it.isFile }
            }
        ) {
            return true
        }
        return File(dir, "default_pipeline.json").isFile
    }
}
