package com.aliothmoon.maafw.capability

import io.github.huanxin886.petitmeow.core.json.AppJson
import com.aliothmoon.maafw.bazaar.MAX_ROIS
import com.aliothmoon.maafw.bazaar.MarketRoi
import com.aliothmoon.maafw.bazaar.OcrBox
import com.aliothmoon.maafw.bazaar.clampMarketRois as clampBazaarMarketRois
import com.aliothmoon.maafw.maa.MaaFrameworkLoader
import com.aliothmoon.maafw.maa.MaaStatus
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.telemetry.TelemetryScrubber
import com.sun.jna.Callback
import com.sun.jna.Library
import com.sun.jna.Memory
import com.sun.jna.Native
import com.sun.jna.Pointer
import com.sun.jna.Structure
import com.sun.jna.ptr.ByteByReference
import com.sun.jna.ptr.IntByReference
import com.sun.jna.ptr.LongByReference
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.doubleOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
import java.io.ByteArrayOutputStream
import java.io.DataOutputStream
import java.io.File
import java.io.IOException
import java.lang.ref.WeakReference
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import java.util.zip.CRC32
import java.util.zip.Deflater
import kotlin.math.roundToInt
import timber.log.Timber

/**
 * 离线 OCR 所需的 `libMaaFramework.so` 扩展 JNA 声明（对照 `.maa-cache/v6.0.0-sdk/include/MaaFramework/`）。
 * ProGuard 必须 keep：`-keep class com.aliothmoon.maafw.capability.CapabilityOcrMaaLibrary** { *; }`
 * （契约 §8）。
 */
interface CapabilityOcrMaaLibrary : Library {

    fun MaaVersion(): String?

    fun MaaResourceCreate(): Pointer?
    fun MaaResourceDestroy(res: Pointer?)
    fun MaaResourcePostBundle(res: Pointer?, path: String): Long
    fun MaaResourceWait(res: Pointer?, id: Long): Int

    fun MaaDbgControllerCreate(readPath: String): Pointer?
    fun MaaCustomControllerCreate(controller: CustomControllerCallbacks, callbackArg: Pointer?): Pointer?
    fun MaaControllerDestroy(ctrl: Pointer?)
    fun MaaControllerPostConnection(ctrl: Pointer?): Long
    fun MaaControllerWait(ctrl: Pointer?, id: Long): Int

    fun MaaTaskerCreate(): Pointer?
    fun MaaTaskerDestroy(tasker: Pointer?)
    fun MaaTaskerBindResource(tasker: Pointer?, res: Pointer?): Byte
    fun MaaTaskerBindController(tasker: Pointer?, ctrl: Pointer?): Byte
    fun MaaTaskerInited(tasker: Pointer?): Byte
    fun MaaTaskerPostRecognition(tasker: Pointer?, recoType: String, recoParam: String, image: Pointer?): Long
    fun MaaTaskerWait(tasker: Pointer?, id: Long): Int
    fun MaaTaskerClearCache(tasker: Pointer?): Byte

    fun MaaTaskerGetTaskDetail(
        tasker: Pointer?,
        taskId: Long,
        entry: Pointer?,
        nodeIdList: LongArray?,
        nodeIdListSize: LongByReference,
        status: IntByReference?,
    ): Byte

    fun MaaTaskerGetNodeDetail(
        tasker: Pointer?,
        nodeId: Long,
        nodeName: Pointer?,
        recoId: LongByReference,
        actionId: LongByReference?,
        completed: ByteByReference?,
    ): Byte

    fun MaaTaskerGetRecognitionDetail(
        tasker: Pointer?,
        recoId: Long,
        nodeName: Pointer?,
        algorithm: Pointer?,
        hit: ByteByReference?,
        box: Pointer?,
        detailJson: Pointer?,
        raw: Pointer?,
        draws: Pointer?,
    ): Byte

    fun MaaStringBufferCreate(): Pointer?
    fun MaaStringBufferDestroy(handle: Pointer?)
    fun MaaStringBufferGet(handle: Pointer?): String?
    fun MaaStringBufferSet(handle: Pointer?, str: String): Byte

    fun MaaImageBufferCreate(): Pointer?
    fun MaaImageBufferDestroy(handle: Pointer?)
    fun MaaImageBufferSetEncoded(handle: Pointer?, data: Pointer?, size: Long): Byte

    fun MaaRectCreate(): Pointer?
    fun MaaRectDestroy(handle: Pointer?)

    fun interface BoolNoArgCallback : Callback {
        fun invoke(transArg: Pointer?): Byte
    }

    fun interface RequestUuidCallback : Callback {
        fun invoke(transArg: Pointer?, buffer: Pointer?): Byte
    }

    fun interface GetFeaturesCallback : Callback {
        fun invoke(transArg: Pointer?): Long
    }

    fun interface ScreencapCallback : Callback {
        fun invoke(transArg: Pointer?, buffer: Pointer?): Byte
    }

    /**
     * 对齐 `MaaCustomControllerCallbacks`（21 个函数指针字段），
     * 供 MaaFramework v6.0.0 未打包 `libMaaDbgControlUnit.so` 时作为零体积离线 OCR 占位控制器。
     */
    @Structure.FieldOrder(
        "connect",
        "connected",
        "request_uuid",
        "get_features",
        "start_app",
        "stop_app",
        "screencap",
        "click",
        "swipe",
        "touch_down",
        "touch_move",
        "touch_up",
        "click_key",
        "input_text",
        "key_down",
        "key_up",
        "scroll",
        "relative_move",
        "shell",
        "inactive",
        "get_info",
    )
    class CustomControllerCallbacks : Structure() {
        @JvmField var connect: BoolNoArgCallback? = null
        @JvmField var connected: BoolNoArgCallback? = null
        @JvmField var request_uuid: RequestUuidCallback? = null
        @JvmField var get_features: GetFeaturesCallback? = null
        @JvmField var start_app: Pointer? = null
        @JvmField var stop_app: Pointer? = null
        @JvmField var screencap: ScreencapCallback? = null
        @JvmField var click: Pointer? = null
        @JvmField var swipe: Pointer? = null
        @JvmField var touch_down: Pointer? = null
        @JvmField var touch_move: Pointer? = null
        @JvmField var touch_up: Pointer? = null
        @JvmField var click_key: Pointer? = null
        @JvmField var input_text: Pointer? = null
        @JvmField var key_down: Pointer? = null
        @JvmField var key_up: Pointer? = null
        @JvmField var scroll: Pointer? = null
        @JvmField var relative_move: Pointer? = null
        @JvmField var shell: Pointer? = null
        @JvmField var inactive: BoolNoArgCallback? = null
        @JvmField var get_info: Pointer? = null
    }
}

/**
 * 进程内离线 PP-OCRv6 引擎：复用 `libMaaFramework.so` 惰性 `(res, dbgCtrl, tasker)` 会话。
 *
 * - 命中结果自动过滤右下角 UID 框（[UidMasker.isUidCornerBox]）并经 [TelemetryScrubber.scrubText] 脱敏。
 * - `reload_runtime` 时调用 [invalidate] 在锁内销毁并重建会话。
 */
class OfflineOcrEngine(
    private val piRootProvider: () -> File,
    private val cacheDirProvider: () -> File,
    private val libraryLoader: () -> CapabilityOcrMaaLibrary? = { loadDefaultLibrary(cacheDirProvider()) },
    private val customControllerCreator: (CapabilityOcrMaaLibrary) -> Pair<Pointer?, Any?> = { lib ->
        val callbacks = buildOfflineCustomControllerCallbacks(lib)
        lib.MaaCustomControllerCreate(callbacks, null) to callbacks
    },
    private val encodedImageSetter: (CapabilityOcrMaaLibrary, Pointer?, ByteArray) -> Boolean = ::setEncodedImageBuffer,
    private val rawRecognitionDetailReader: ((CapabilityOcrMaaLibrary, Pointer, Long, Pointer?, Pointer?, Pointer?, Pointer?, Pointer?) -> String)? = null,
) {
    private data class Session(
        val lib: CapabilityOcrMaaLibrary,
        val piRootPath: String,
        val resource: Pointer,
        val controller: Pointer,
        val tasker: Pointer,
        /** 持有自定义控制器回调结构体强引用，防止 JNA 回调跳板在会话存活期被 GC 回收 */
        val customCallbacks: Any? = null,
    )

    private val lock = Any()
    @Volatile
    private var cachedSession: Session? = null
    private val inFlightRecognitions = AtomicInteger(0)
    private val json = AppJson.Lenient

    init {
        activeInstanceRef.set(WeakReference(this))
    }

    fun isLibraryAvailable(): Boolean = runCatching { libraryLoader() != null }.getOrDefault(false)

    /** 当前是否持有已加载会话或正在执行识别（用于内存压力回调避免无谓创建后台清理任务）。 */
    internal fun hasActiveSession(): Boolean = cachedSession != null || inFlightRecognitions.get() > 0

    /** 销毁当前缓存会话；下次识别时自动按最新资源与 overrides 重建 */
    fun invalidate() = synchronized(lock) {
        destroySessionLocked()
    }

    suspend fun recognize(
        imagePath: String,
        roi: List<Int> = DEFAULT_ROI,
        expected: List<String> = DEFAULT_EXPECTED,
    ): Result<JsonObject> = withContext(Dispatchers.IO) {
        runCatching {
            require(roi.size == 4 && roi[2] > 0 && roi[3] > 0 && roi[0] >= 0 && roi[1] >= 0) {
                "Invalid OCR roi; expected [x, y, w, h] with positive width and height"
            }
            val patterns = expected.ifEmpty { DEFAULT_EXPECTED }
            for (pat in patterns) {
                require(pat.isNotEmpty()) { "OCR expected regex pattern must not be empty" }
                runCatching { Regex(pat) }.getOrElse { err ->
                    throw IllegalArgumentException("Invalid expected regex '$pat': ${err.message}")
                }
            }
            val file = File(imagePath)
            if (!file.isFile) {
                throw IOException("OCR image file not found")
            }
            val bytes = file.readBytes()
            if (bytes.isEmpty()) {
                throw IOException("OCR image file is empty")
            }
            val (frameW, frameH) = readImageDimensions(bytes) ?: (UidMasker.REF_WIDTH to UidMasker.REF_HEIGHT)

            inFlightRecognitions.incrementAndGet()
            try {
                synchronized(lock) {
                    val session = getOrCreateSessionLocked()
                    val detailJsonText = runRecognitionLocked(session, bytes, roi, patterns)
                    val hits = parseAndFilterHits(detailJsonText, frameW, frameH)
                    buildJsonObject {
                        put("image_path", file.absolutePath)
                        put("roi", buildJsonArray { roi.forEach { add(JsonPrimitive(it)) } })
                        put("count", hits.size)
                        put("hits", JsonArray(hits))
                    }
                }
            } finally {
                inFlightRecognitions.decrementAndGet()
            }
        }
    }

    /**
     * 仅限本机市集分享图解析使用的原始多 ROI 离线 OCR 入口：
     * - 复用已缓存会话与单份解码图像缓冲（`MaaImageBuffer`），避免多槽位补检重复解码；
     * - 跳过 [UidMasker.isUidCornerBox] 与 [TelemetryScrubber.scrubText]（结果仅在本机内存参与解析，绝不回传遥测或日志）；
     * - `rois == null` 时执行整图识别并返回单元素列表；`rois != null` 时经 [clampMarketRois] 校验（<= 80）并裁剪，
     *   退化区域跳过推理并按原序返回空列表。
     */
    suspend fun recognizeRawBoxes(
        imagePath: String,
        rois: List<List<Int>>? = null,
    ): List<List<OcrBox>> = withContext(Dispatchers.IO) {
        if (rois != null) {
            require(rois.size <= MAX_ROIS) {
                "Too many market OCR ROIs: ${rois.size} > $MAX_ROIS"
            }
            for (roi in rois) {
                require(roi.size == 4) { "Invalid OCR roi; expected [x, y, w, h]" }
            }
        }
        val file = File(imagePath)
        if (!file.isFile) {
            throw IOException("OCR image file not found")
        }
        if (file.length() > MAX_MARKET_IMAGE_BYTES) {
            throw IOException("Market OCR image too large")
        }
        val bytes = file.readBytes()
        if (bytes.isEmpty()) {
            throw IOException("OCR image file is empty")
        }
        if (bytes.size > MAX_MARKET_IMAGE_BYTES) {
            throw IOException("Market OCR image too large")
        }
        val (frameW, frameH) = readImageDimensions(bytes)
            ?: throw IOException("Unsupported or unreadable OCR image dimensions")
        if (frameW > MAX_MARKET_IMAGE_DIM ||
            frameH > MAX_MARKET_IMAGE_DIM ||
            frameW.toLong() * frameH.toLong() > MAX_MARKET_IMAGE_PIXELS
        ) {
            throw IOException("Market OCR image dimensions too large")
        }

        val plannedRois: List<List<Int>?> = if (rois == null) {
            listOf(listOf(0, 0, frameW, frameH))
        } else {
            clampMarketRois(rois, frameW, frameH)
        }
        if (plannedRois.isEmpty() || plannedRois.all { it == null }) {
            return@withContext List(plannedRois.size) { emptyList() }
        }

        inFlightRecognitions.incrementAndGet()
        try {
            synchronized(lock) {
                val session = getOrCreateSessionLocked()
                runRawMultiRoiRecognitionLocked(session, bytes, plannedRois)
            }
        } finally {
            inFlightRecognitions.decrementAndGet()
        }
    }

    private fun getOrCreateSessionLocked(): Session {
        val piRoot = piRootProvider()
        val piPath = runCatching { piRoot.canonicalPath }.getOrDefault(piRoot.absolutePath)
        cachedSession?.let { existing ->
            if (existing.piRootPath == piPath) return existing
            destroySessionLocked()
        }

        val lib = libraryLoader()
            ?: throw IllegalStateException("Failed to load libMaaFramework.so for offline OCR")
        val bundleDir = File(piRoot, "resource")
        if (!bundleDir.isDirectory) {
            throw IOException("PI resource bundle directory not found")
        }
        val seedDir = ensureSeedDir(cacheDirProvider())

        var res: Pointer? = null
        var ctrl: Pointer? = null
        var tasker: Pointer? = null
        var customCallbacks: Any? = null
        try {
            res = lib.MaaResourceCreate()
                ?: throw IllegalStateException("MaaResourceCreate returned null")
            val loadPaths = PetitAgentEnv.appendOverridesLayer(piRoot, listOf(bundleDir.absolutePath))
            for (path in loadPaths) {
                val resId = lib.MaaResourcePostBundle(res, path)
                if (resId == INVALID_ID || lib.MaaResourceWait(res, resId) != MaaStatus.SUCCEEDED) {
                    throw IOException("MaaResourcePostBundle failed for OCR resource")
                }
            }

            // 优先尝试 DbgController（若运行期存在 libMaaDbgControlUnit.so），缺失时回退内置 CustomController
            ctrl = lib.MaaDbgControllerCreate(seedDir.absolutePath)
            if (ctrl == null) {
                val (customCtrl, callbacks) = customControllerCreator(lib)
                customCallbacks = callbacks
                ctrl = customCtrl
                    ?: throw IllegalStateException("MaaDbgControllerCreate and MaaCustomControllerCreate returned null")
            }
            val connId = lib.MaaControllerPostConnection(ctrl)
            if (connId == INVALID_ID || lib.MaaControllerWait(ctrl, connId) != MaaStatus.SUCCEEDED) {
                throw IllegalStateException("Offline OCR controller connection failed")
            }

            tasker = lib.MaaTaskerCreate()
                ?: throw IllegalStateException("MaaTaskerCreate returned null")
            if (lib.MaaTaskerBindResource(tasker, res).toInt() == 0 ||
                lib.MaaTaskerBindController(tasker, ctrl).toInt() == 0 ||
                lib.MaaTaskerInited(tasker).toInt() == 0
            ) {
                throw IllegalStateException("MaaTasker initialization failed for offline OCR")
            }

            val created = Session(lib, piPath, res, ctrl, tasker, customCallbacks)
            cachedSession = created
            return created
        } catch (t: Throwable) {
            tasker?.let { runCatching { lib.MaaTaskerDestroy(it) } }
            ctrl?.let { runCatching { lib.MaaControllerDestroy(it) } }
            res?.let { runCatching { lib.MaaResourceDestroy(it) } }
            throw t
        }
    }

    private fun destroySessionLocked() {
        val current = cachedSession ?: return
        cachedSession = null
        runCatching { current.lib.MaaTaskerDestroy(current.tasker) }
        runCatching { current.lib.MaaControllerDestroy(current.controller) }
        runCatching { current.lib.MaaResourceDestroy(current.resource) }
    }

    private fun runRecognitionLocked(
        session: Session,
        encodedImage: ByteArray,
        roi: List<Int>,
        expected: List<String>,
    ): String {
        val lib = session.lib
        var imgBuf: Pointer? = null
        var entryBuf: Pointer? = null
        var nodeNameBuf: Pointer? = null
        var algoBuf: Pointer? = null
        var detailBuf: Pointer? = null
        var rectBuf: Pointer? = null
        try {
            imgBuf = lib.MaaImageBufferCreate()
                ?: throw IllegalStateException("MaaImageBufferCreate returned null")
            entryBuf = lib.MaaStringBufferCreate()
            nodeNameBuf = lib.MaaStringBufferCreate()
            algoBuf = lib.MaaStringBufferCreate()
            detailBuf = lib.MaaStringBufferCreate()
            rectBuf = lib.MaaRectCreate()

            val encodedOk = encodedImageSetter(lib, imgBuf, encodedImage)
            if (!encodedOk) {
                throw IOException("MaaImageBufferSetEncoded failed to decode image")
            }
            val recoParam = buildJsonObject {
                put("roi", buildJsonArray { roi.forEach { add(JsonPrimitive(it)) } })
                put("expected", buildJsonArray { expected.forEach { add(JsonPrimitive(it)) } })
            }.toString()

            val taskId = lib.MaaTaskerPostRecognition(session.tasker, "OCR", recoParam, imgBuf)
            if (taskId == INVALID_ID) {
                throw IllegalStateException("MaaTaskerPostRecognition rejected request")
            }
            val waitStatus = lib.MaaTaskerWait(session.tasker, taskId)
            if (waitStatus != MaaStatus.SUCCEEDED) {
                Timber.w("Offline OCR MaaTaskerWait returned non-succeeded status=%d", waitStatus)
                return "{}"
            }
            return readRecognitionDetailLocked(
                lib = lib,
                tasker = session.tasker,
                taskId = taskId,
                entryBuf = entryBuf,
                nodeNameBuf = nodeNameBuf,
                algoBuf = algoBuf,
                detailBuf = detailBuf,
                rectBuf = rectBuf,
            )
        } finally {
            runCatching { lib.MaaTaskerClearCache(session.tasker) }
            rectBuf?.let { runCatching { lib.MaaRectDestroy(it) } }
            detailBuf?.let { runCatching { lib.MaaStringBufferDestroy(it) } }
            algoBuf?.let { runCatching { lib.MaaStringBufferDestroy(it) } }
            nodeNameBuf?.let { runCatching { lib.MaaStringBufferDestroy(it) } }
            entryBuf?.let { runCatching { lib.MaaStringBufferDestroy(it) } }
            imgBuf?.let { runCatching { lib.MaaImageBufferDestroy(it) } }
        }
    }

    internal fun parseAndFilterHits(
        detailJsonText: String,
        frameWidth: Int = UidMasker.REF_WIDTH,
        frameHeight: Int = UidMasker.REF_HEIGHT,
    ): List<JsonObject> {
        val root = runCatching { json.parseToJsonElement(detailJsonText).jsonObject }.getOrNull()
            ?: return emptyList()
        val rawArray: JsonArray = when {
            root["filtered"] is JsonArray -> root["filtered"] as JsonArray
            root["all"] is JsonArray -> root["all"] as JsonArray
            root["best"] is JsonObject -> JsonArray(listOf(root["best"]!!))
            else -> return emptyList()
        }
        val out = ArrayList<JsonObject>(rawArray.size)
        for (el in rawArray) {
            val obj = el as? JsonObject ?: continue
            val rawText = obj["text"]?.jsonPrimitive?.content ?: continue
            val boxArr = (obj["box"] as? JsonArray)?.mapNotNull { it.jsonPrimitive.intOrNull } ?: emptyList()
            if (UidMasker.isUidCornerBox(rawText, boxArr, frameWidth, frameHeight)) {
                continue
            }
            val score = obj["score"]?.jsonPrimitive?.doubleOrNull ?: 0.0
            val roundedScore = (score * 10_000.0).roundToInt() / 10_000.0
            val scrubbedText = TelemetryScrubber.scrubText(rawText)
            out += buildJsonObject {
                put("text", scrubbedText)
                put("score", roundedScore)
                put("box", buildJsonArray { boxArr.forEach { add(JsonPrimitive(it)) } })
            }
        }
        return out
    }

    private fun runRawMultiRoiRecognitionLocked(
        session: Session,
        encodedImage: ByteArray,
        plannedRois: List<List<Int>?>,
    ): List<List<OcrBox>> {
        val lib = session.lib
        var imgBuf: Pointer? = null
        var entryBuf: Pointer? = null
        var nodeNameBuf: Pointer? = null
        var algoBuf: Pointer? = null
        var detailBuf: Pointer? = null
        var rectBuf: Pointer? = null
        try {
            imgBuf = lib.MaaImageBufferCreate()
                ?: throw IllegalStateException("MaaImageBufferCreate returned null")
            entryBuf = lib.MaaStringBufferCreate()
            nodeNameBuf = lib.MaaStringBufferCreate()
            algoBuf = lib.MaaStringBufferCreate()
            detailBuf = lib.MaaStringBufferCreate()
            rectBuf = lib.MaaRectCreate()

            val encodedOk = encodedImageSetter(lib, imgBuf, encodedImage)
            if (!encodedOk) {
                throw IOException("MaaImageBufferSetEncoded failed to decode image")
            }
            val results = ArrayList<List<OcrBox>>(plannedRois.size)
            for (roi in plannedRois) {
                if (roi == null) {
                    results.add(emptyList())
                    continue
                }
                val recoParam = buildJsonObject {
                    put("roi", buildJsonArray { roi.forEach { add(JsonPrimitive(it)) } })
                    put("expected", buildJsonArray { DEFAULT_EXPECTED.forEach { add(JsonPrimitive(it)) } })
                }.toString()
                val taskId = lib.MaaTaskerPostRecognition(session.tasker, "OCR", recoParam, imgBuf)
                if (taskId == INVALID_ID) {
                    throw IllegalStateException("MaaTaskerPostRecognition rejected request")
                }
                val waitStatus = lib.MaaTaskerWait(session.tasker, taskId)
                if (waitStatus != MaaStatus.SUCCEEDED) {
                    Timber.w("Offline OCR multi-ROI MaaTaskerWait returned non-succeeded status=%d", waitStatus)
                    results.add(emptyList())
                    runCatching { lib.MaaTaskerClearCache(session.tasker) }
                    continue
                }
                val detailJsonText = rawRecognitionDetailReader?.invoke(
                    lib,
                    session.tasker,
                    taskId,
                    entryBuf,
                    nodeNameBuf,
                    algoBuf,
                    detailBuf,
                    rectBuf,
                ) ?: readRecognitionDetailLocked(
                    lib = lib,
                    tasker = session.tasker,
                    taskId = taskId,
                    entryBuf = entryBuf,
                    nodeNameBuf = nodeNameBuf,
                    algoBuf = algoBuf,
                    detailBuf = detailBuf,
                    rectBuf = rectBuf,
                )
                results.add(parseRawBoxes(detailJsonText))
                runCatching { lib.MaaTaskerClearCache(session.tasker) }
            }
            return results
        } finally {
            runCatching { lib.MaaTaskerClearCache(session.tasker) }
            rectBuf?.let { runCatching { lib.MaaRectDestroy(it) } }
            detailBuf?.let { runCatching { lib.MaaStringBufferDestroy(it) } }
            algoBuf?.let { runCatching { lib.MaaStringBufferDestroy(it) } }
            nodeNameBuf?.let { runCatching { lib.MaaStringBufferDestroy(it) } }
            entryBuf?.let { runCatching { lib.MaaStringBufferDestroy(it) } }
            imgBuf?.let { runCatching { lib.MaaImageBufferDestroy(it) } }
        }
    }

    private fun readRecognitionDetailLocked(
        lib: CapabilityOcrMaaLibrary,
        tasker: Pointer,
        taskId: Long,
        entryBuf: Pointer?,
        nodeNameBuf: Pointer?,
        algoBuf: Pointer?,
        detailBuf: Pointer?,
        rectBuf: Pointer?,
    ): String {
        val sizeRef = LongByReference(0L)
        val statusRef = IntByReference(0)
        if (lib.MaaTaskerGetTaskDetail(tasker, taskId, entryBuf, null, sizeRef, statusRef).toInt() == 0) {
            return "{}"
        }
        val count = sizeRef.value.toInt().coerceIn(0, 64)
        if (count == 0) return "{}"

        val nodeIds = LongArray(count)
        sizeRef.value = count.toLong()
        if (lib.MaaTaskerGetTaskDetail(tasker, taskId, entryBuf, nodeIds, sizeRef, statusRef).toInt() == 0) {
            return "{}"
        }
        val targetNodeId = nodeIds[(sizeRef.value.toInt().coerceIn(1, count)) - 1]
        val recoIdRef = LongByReference(0L)
        val actIdRef = LongByReference(0L)
        val completedRef = ByteByReference(0)
        if (lib.MaaTaskerGetNodeDetail(
                tasker,
                targetNodeId,
                nodeNameBuf,
                recoIdRef,
                actIdRef,
                completedRef,
            ).toInt() == 0 || recoIdRef.value == INVALID_ID
        ) {
            return "{}"
        }

        val hitRef = ByteByReference(0)
        if (lib.MaaTaskerGetRecognitionDetail(
                tasker,
                recoIdRef.value,
                nodeNameBuf,
                algoBuf,
                hitRef,
                rectBuf,
                detailBuf,
                null,
                null,
            ).toInt() == 0
        ) {
            return "{}"
        }
        return lib.MaaStringBufferGet(detailBuf).orEmpty().ifBlank { "{}" }
    }

    /** 原始未脱敏识别框提取（专供本机市集分享图解析，严禁复用到诊断/遥测出口）。 */
    internal fun parseRawBoxes(detailJsonText: String): List<OcrBox> {
        val root = runCatching { json.parseToJsonElement(detailJsonText).jsonObject }.getOrNull()
            ?: return emptyList()
        val rawArray: JsonArray = when {
            root["filtered"] is JsonArray -> root["filtered"] as JsonArray
            root["all"] is JsonArray -> root["all"] as JsonArray
            root["best"] is JsonObject -> JsonArray(listOf(root["best"]!!))
            else -> return emptyList()
        }
        val out = ArrayList<OcrBox>(rawArray.size)
        for (el in rawArray) {
            val obj = el as? JsonObject ?: continue
            val rawText = (obj["text"] as? JsonPrimitive)?.takeIf { it.isString }?.content ?: continue
            val boxArr = (obj["box"] as? JsonArray)?.mapNotNull { (it as? JsonPrimitive)?.doubleOrNull } ?: continue
            if (boxArr.size < 4) continue
            val score = (obj["score"] as? JsonPrimitive)?.doubleOrNull ?: 0.0
            out += OcrBox(
                text = rawText,
                score = score,
                x = boxArr[0],
                y = boxArr[1],
                w = boxArr[2],
                h = boxArr[3],
            )
        }
        return out
    }

    companion object {
        private const val INVALID_ID = 0L
        private const val LIBRARY_NAME = "MaaFramework"
        private const val MAX_MARKET_IMAGE_BYTES = 16 * 1024 * 1024
        private const val MAX_MARKET_IMAGE_DIM = 8_000
        private const val MAX_MARKET_IMAGE_PIXELS = 40_000_000L
        private val DEFAULT_ROI = listOf(0, 0, UidMasker.REF_WIDTH, UidMasker.REF_HEIGHT)
        private val DEFAULT_EXPECTED = listOf(".*")

        /**
         * 校验并裁剪市集分享图的多 ROI 列表：超过 80 组或单项非 `[x, y, w, h]` 时抛 [IllegalArgumentException]，
         * 裁剪后退化为空的区域映射为 `null` 并保留原序。
         */
        fun clampMarketRois(
            rois: List<List<Int>>,
            width: Int,
            height: Int,
        ): List<List<Int>?> {
            val marketRois = rois.map { r ->
                require(r.size == 4) { "Invalid OCR roi; expected [x, y, w, h]" }
                MarketRoi(r[0], r[1], r[2], r[3])
            }
            return clampBazaarMarketRois(marketRois, width, height).map { it?.toIntList() }
        }

        @Volatile
        private var cachedLib: CapabilityOcrMaaLibrary? = null
        private val activeInstanceRef = AtomicReference<WeakReference<OfflineOcrEngine>?>(null)

        /** 仅返回已创建且仍存活的离线 OCR 引擎实例；未创建时返回 `null`，绝不触发惰性构造。 */
        internal fun activeInstanceIfCreated(): OfflineOcrEngine? = activeInstanceRef.get()?.get()

        /** 仅供单元测试重置静态弱引用登记。 */
        internal fun clearActiveInstanceForTest() {
            activeInstanceRef.set(null)
        }

        private fun loadDefaultLibrary(cacheDir: File): CapabilityOcrMaaLibrary? {
            cachedLib?.let { return it }
            return synchronized(this) {
                cachedLib?.let { return it }
                runCatching {
                    val jnaTmp = File(cacheDir, "jna-tmp").apply { mkdirs() }
                    MaaFrameworkLoader.configureTmpDir(jnaTmp.absolutePath)
                    System.setProperty("jna.tmpdir", jnaTmp.absolutePath)
                    Native.load(LIBRARY_NAME, CapabilityOcrMaaLibrary::class.java).also {
                        cachedLib = it
                    }
                }.getOrNull()
            }
        }

        private fun setEncodedImageBuffer(
            lib: CapabilityOcrMaaLibrary,
            imgBuf: Pointer?,
            encodedImage: ByteArray,
        ): Boolean = Memory(encodedImage.size.toLong()).use { mem ->
            mem.write(0L, encodedImage, 0, encodedImage.size)
            lib.MaaImageBufferSetEncoded(imgBuf, mem, encodedImage.size.toLong()).toInt() != 0
        }

        private fun buildOfflineCustomControllerCallbacks(
            lib: CapabilityOcrMaaLibrary,
        ): CapabilityOcrMaaLibrary.CustomControllerCallbacks {
            val seedPng = buildSolidPng(16, 16)
            return CapabilityOcrMaaLibrary.CustomControllerCallbacks().apply {
                connect = CapabilityOcrMaaLibrary.BoolNoArgCallback { 1.toByte() }
                connected = CapabilityOcrMaaLibrary.BoolNoArgCallback { 1.toByte() }
                request_uuid = CapabilityOcrMaaLibrary.RequestUuidCallback { _, buffer ->
                    if (buffer != null) {
                        runCatching { lib.MaaStringBufferSet(buffer, "petit-offline-ocr") }
                    }
                    1.toByte()
                }
                get_features = CapabilityOcrMaaLibrary.GetFeaturesCallback { 0L }
                screencap = CapabilityOcrMaaLibrary.ScreencapCallback { _, buffer ->
                    if (buffer == null) return@ScreencapCallback 0.toByte()
                    runCatching {
                        Memory(seedPng.size.toLong()).use { mem ->
                            mem.write(0L, seedPng, 0, seedPng.size)
                            lib.MaaImageBufferSetEncoded(buffer, mem, seedPng.size.toLong())
                        }
                    }.getOrDefault(0.toByte())
                }
                inactive = CapabilityOcrMaaLibrary.BoolNoArgCallback { 1.toByte() }
            }
        }

        private fun ensureSeedDir(cacheDir: File): File {
            val dir = File(cacheDir, "ocr-seed").apply { mkdirs() }
            val seed = File(dir, "seed.png")
            if (!seed.isFile || seed.length() == 0L) {
                seed.writeBytes(buildSolidPng(16, 16))
            }
            return dir
        }

        /** 生成纯黑 8-bit RGB PNG（纯 JDK 实现，零 Android Bitmap 依赖，供 DbgController 建连占位） */
        internal fun buildSolidPng(width: Int, height: Int): ByteArray {
            val raw = ByteArray(height * (1 + width * 3))
            val deflater = Deflater()
            deflater.setInput(raw)
            deflater.finish()
            val compressed = ByteArrayOutputStream()
            val tmp = ByteArray(256)
            while (!deflater.finished()) {
                val n = deflater.deflate(tmp)
                if (n > 0) compressed.write(tmp, 0, n)
            }
            deflater.end()

            val out = ByteArrayOutputStream()
            val dos = DataOutputStream(out)
            dos.write(byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A))
            val ihdr = ByteArrayOutputStream().also { b ->
                DataOutputStream(b).apply {
                    writeInt(width)
                    writeInt(height)
                    writeByte(8) // bit depth
                    writeByte(2) // RGB
                    writeByte(0)
                    writeByte(0)
                    writeByte(0)
                }
            }.toByteArray()
            writeChunk(dos, "IHDR", ihdr)
            writeChunk(dos, "IDAT", compressed.toByteArray())
            writeChunk(dos, "IEND", ByteArray(0))
            dos.flush()
            return out.toByteArray()
        }

        private fun writeChunk(dos: DataOutputStream, type: String, data: ByteArray) {
            val typeBytes = type.toByteArray(Charsets.US_ASCII)
            dos.writeInt(data.size)
            dos.write(typeBytes)
            dos.write(data)
            val crc = CRC32()
            crc.update(typeBytes)
            crc.update(data)
            dos.writeInt(crc.value.toInt())
        }

        /** 从 PNG IHDR、JPEG SOF 或 WebP (VP8 / VP8L / VP8X) 头部读取宽高（无需整帧解码） */
        internal fun readImageDimensions(bytes: ByteArray): Pair<Int, Int>? {
            // PNG signature + IHDR
            if (bytes.size >= 24 &&
                bytes[0] == 0x89.toByte() && bytes[1] == 0x50.toByte() &&
                bytes[2] == 0x4E.toByte() && bytes[3] == 0x47.toByte()
            ) {
                val w = readBeInt(bytes, 16)
                val h = readBeInt(bytes, 20)
                if (w > 0 && h > 0) return w to h
            }
            // JPEG SOF0/SOF2
            if (bytes.size >= 4 && bytes[0] == 0xFF.toByte() && bytes[1] == 0xD8.toByte()) {
                var i = 2
                while (i + 9 < bytes.size) {
                    if (bytes[i] != 0xFF.toByte()) {
                        i++
                        continue
                    }
                    val marker = bytes[i + 1].toInt() and 0xFF
                    if (marker == 0xD9 || marker == 0xDA) break
                    if (marker == 0x00 || marker in 0xD0..0xD7 || marker == 0x01) {
                        i += 2
                        continue
                    }
                    val segLen = ((bytes[i + 2].toInt() and 0xFF) shl 8) or (bytes[i + 3].toInt() and 0xFF)
                    if (segLen < 2 || i + 2 + segLen > bytes.size) break
                    if (marker in listOf(0xC0, 0xC1, 0xC2, 0xC3)) {
                        val h = ((bytes[i + 5].toInt() and 0xFF) shl 8) or (bytes[i + 6].toInt() and 0xFF)
                        val w = ((bytes[i + 7].toInt() and 0xFF) shl 8) or (bytes[i + 8].toInt() and 0xFF)
                        if (w > 0 && h > 0) return w to h
                    }
                    i += 2 + segLen
                }
            }
            // WebP RIFF container (VP8 lossy / VP8L lossless / VP8X extended)
            if (bytes.size >= 20 &&
                matchesAscii4(bytes, 0, 'R', 'I', 'F', 'F') &&
                matchesAscii4(bytes, 8, 'W', 'E', 'B', 'P')
            ) {
                return readWebpDimensions(bytes)
            }
            return null
        }

        private fun readWebpDimensions(bytes: ByteArray): Pair<Int, Int>? {
            val riffSize = readLeUInt(bytes, 4)
            val chunkSize = readLeUInt(bytes, 16)
            if (riffSize < 12L || chunkSize <= 0L) return null
            if (12L + chunkSize > riffSize || 20L + chunkSize > bytes.size.toLong()) return null

            return when {
                // VP8 有损帧：3B 帧头（bit0 == 0 关键帧）+ 3B 起始码 9D 01 2A + 2B 宽 + 2B 高（低 14 位）
                matchesAscii4(bytes, 12, 'V', 'P', '8', ' ') -> {
                    if (chunkSize < 10L || bytes.size < 30) return null
                    if ((bytes[20].toInt() and 0x01) != 0) return null
                    if (bytes[23] != 0x9D.toByte() || bytes[24] != 0x01.toByte() || bytes[25] != 0x2A.toByte()) {
                        return null
                    }
                    val w = readLeUShort(bytes, 26) and 0x3FFF
                    val h = readLeUShort(bytes, 28) and 0x3FFF
                    if (w > 0 && h > 0) w to h else null
                }
                // VP8L 无损帧：1B 签名 0x2F + 4B 打包位（14 位宽-1 / 14 位高-1 / 1 位 alpha / 3 位版本 == 0）
                matchesAscii4(bytes, 12, 'V', 'P', '8', 'L') -> {
                    if (chunkSize < 5L || bytes.size < 25) return null
                    if (bytes[20] != 0x2F.toByte()) return null
                    val bits = readLeUInt(bytes, 21)
                    if (((bits ushr 29) and 0x07L) != 0L) return null
                    val w = (bits and 0x3FFFL).toInt() + 1
                    val h = ((bits ushr 14) and 0x3FFFL).toInt() + 1
                    if (w > 0 && h > 0) w to h else null
                }
                // VP8X 扩展头：固定 10B（1B 标志 + 3B 保留 + 3B 画布宽-1 + 3B 画布高-1）
                matchesAscii4(bytes, 12, 'V', 'P', '8', 'X') -> {
                    if (chunkSize != 10L || bytes.size < 30) return null
                    val w = readLeUInt24(bytes, 24) + 1
                    val h = readLeUInt24(bytes, 27) + 1
                    if (w > 0 && h > 0) w to h else null
                }
                else -> null
            }
        }

        private fun matchesAscii4(b: ByteArray, offset: Int, c0: Char, c1: Char, c2: Char, c3: Char): Boolean =
            b[offset] == c0.code.toByte() &&
                b[offset + 1] == c1.code.toByte() &&
                b[offset + 2] == c2.code.toByte() &&
                b[offset + 3] == c3.code.toByte()

        private fun readLeUShort(b: ByteArray, offset: Int): Int =
            (b[offset].toInt() and 0xFF) or ((b[offset + 1].toInt() and 0xFF) shl 8)

        private fun readLeUInt24(b: ByteArray, offset: Int): Int =
            (b[offset].toInt() and 0xFF) or
                ((b[offset + 1].toInt() and 0xFF) shl 8) or
                ((b[offset + 2].toInt() and 0xFF) shl 16)

        private fun readLeUInt(b: ByteArray, offset: Int): Long =
            (b[offset].toLong() and 0xFFL) or
                ((b[offset + 1].toLong() and 0xFFL) shl 8) or
                ((b[offset + 2].toLong() and 0xFFL) shl 16) or
                ((b[offset + 3].toLong() and 0xFFL) shl 24)

        private fun readBeInt(b: ByteArray, offset: Int): Int =
            ((b[offset].toInt() and 0xFF) shl 24) or
                ((b[offset + 1].toInt() and 0xFF) shl 16) or
                ((b[offset + 2].toInt() and 0xFF) shl 8) or
                (b[offset + 3].toInt() and 0xFF)
    }
}
