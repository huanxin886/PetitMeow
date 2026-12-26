package com.aliothmoon.maafw.accessibility

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.graphics.Bitmap
import android.graphics.PixelFormat
import android.hardware.display.DisplayManager
import android.hardware.display.VirtualDisplay
import android.media.Image
import android.media.ImageReader
import android.media.projection.MediaProjection
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.SystemClock
import android.util.DisplayMetrics
import android.view.Display
import android.view.Surface
import android.view.WindowManager
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import timber.log.Timber
import java.io.ByteArrayOutputStream
import java.io.File
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference

/**
 * 托管 MediaProjection + VirtualDisplay + ImageReader 截屏会话。
 *
 * 兼容 Android 14–16 约束：
 * - [MediaProjection] 只能在带 FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION 的前台服务启动后创建。
 * - 先经 [storeConsent] 暂存系统授权弹窗返回的 (resultCode, data)，待 FGS 就绪后调用 [startCapture]。
 * - 注册 [MediaProjection.Callback.onStop] 响应系统回收或用户停止投屏，立刻释放资源并清除可用态。
 * - 每帧 RGBA_8888 仅惰性向 native [CustomControllerNative] 交接最新帧引用（及时 close 被覆盖旧 Image），
 *   由 `CbScreencap` 真正消费时才执行 NEON 转 BGR24；同时按需保留最新位图快照供校准页抓拍。
 */
object ScreenCaptureSession {

    data class ConsentToken(val resultCode: Int, val data: Intent)

    data class RawFrame(
        val width: Int,
        val height: Int,
        val bgr24: ByteArray,
        /** 单调采集时间戳（ms，基准为 [SystemClock.elapsedRealtime]） */
        val timestampMs: Long,
    )

    private class CachedBgrFrame(
        val frame: RawFrame,
        val seq: Long,
    )

    /** 轻量帧句柄抽象，便于纯 JVM 单测注入伪帧而无需 ByteBuddy 代理 Android `Image`。 */
    internal interface AcquiredFrameHandle : AutoCloseable {
        val width: Int
        val height: Int
        val buffer: java.nio.ByteBuffer?
        val rowStride: Int
        val pixelStride: Int
    }

    private class AndroidImageFrameHandle(private val image: Image) : AcquiredFrameHandle {
        private val firstPlane: Image.Plane? = image.planes.firstOrNull()
        override val width: Int get() = image.width
        override val height: Int get() = image.height
        override val buffer: java.nio.ByteBuffer? get() = firstPlane?.buffer
        override val rowStride: Int get() = firstPlane?.rowStride ?: 0
        override val pixelStride: Int get() = firstPlane?.pixelStride ?: 0
        override fun close() = image.close()
    }

    internal interface CaptureDisplayHandle {
        fun release()

        /**
         * Android 14+ 禁止对同一 MediaProjection 二次调用 createVirtualDisplay：
         * 真实 VirtualDisplay 通过 resize + setSurface 原地复用唯一实例；
         * 返回 false 仅表示测试桩未实现原地能力，走旧释放重建分支。
         */
        fun resize(width: Int, height: Int, densityDpi: Int): Boolean = false

        fun setSurface(surface: Surface?): Boolean = false
    }

    internal interface CaptureReaderHandle {
        val surface: Surface?
        fun clearListener()
        fun setListener(handler: Handler?, onAvailable: () -> Unit)
        fun close()
    }

    internal interface CaptureProjectionHandle {
        val rawProjection: MediaProjection?
        fun createVirtualDisplay(
            width: Int,
            height: Int,
            densityDpi: Int,
            surface: Surface?,
            handler: Handler?,
        ): CaptureDisplayHandle?
        fun unregisterAndStop(callback: MediaProjection.Callback)
    }

    internal interface CaptureThreadHandle {
        fun quitSafely()
    }

    private val lock = Any()
    /**
     * 轻量提交锁：仅保护帧时间戳/缓存引用与会话代次的原子更新，绝不包裹像素转换或 Android IPC。
     * 锁顺序严格为 `lock -> frameCommitLock` 与 `lock -> heldImageLock`，杜绝 `stopCapture` / 旋转重建后的迟到帧写回与 UAF。
     */
    private val frameCommitLock = Any()
    private val heldImageLock = Any()
    private var heldNativeImage: AutoCloseable? = null
    private val pendingConsent = AtomicReference<ConsentToken?>(null)
    private val latestBgrFrame = AtomicReference<CachedBgrFrame?>(null)
    private val bgrFrameSeq = AtomicLong(0L)
    private val captureGeneration = AtomicLong(0L)
    private val defaultClockMs: () -> Long = { SystemClock.elapsedRealtime() }
    internal var imageReaderFactory: (Int, Int, Int, Int) -> ImageReader = ImageReader::newInstance
    internal var captureReaderFactory: ((Int, Int, Int, Int) -> CaptureReaderHandle)? = null
    internal var nativeFramePusher: (java.nio.ByteBuffer, Int, Int, Int, Int) -> Boolean =
        { buffer, width, height, rowStride, pixelStride ->
            if (CustomControllerNative.loaded && buffer.isDirect) {
                CustomControllerNative.pushRgbaFrame(buffer, width, height, rowStride, pixelStride)
            } else {
                false
            }
        }
    internal var nativeFrameClearer: () -> Unit = CustomControllerNative::clearFrame

    /** 首帧到达时刻（单调时钟 elapsedRealtime）；与 BGR 副本解耦，只用来回答「capture 是否已出帧」 */
    @Volatile private var lastFrameAtMs = NO_FRAME_TIMESTAMP

    /**
     * 是否保留 Kotlin 侧 BGR 副本
     *
     * 默认关：1080p 一帧就是 `ByteArray(7.78 MB)` + 259 万次逐像素循环，无障碍模式下
     * 是每秒上百 MB 的垃圾。native 侧 NEON 转的 BGR 照常喂给 MaaFramework，不受影响。
     *
     * 但**不能永久关着**：校准抓拍（`CalibrationCapturer`）与 MCP/AI 截屏
     * （`AndroidCapabilityPlatform.saveRawDisplayFrame`）都靠 [latestBitmap] 取帧。
     * 所以抓拍入口会按引用计数临时开启并等一帧（[freshBgrFrame]），退出后自动归还计数，
     * 避免并发抓拍交错覆盖开关导致导出永久卡在开启态。
     */
    @Volatile private var explicitBgrExportEnabled = false
    private val bgrExportWaiters = AtomicInteger(0)

    private var mediaProjection: CaptureProjectionHandle? = null
    private var virtualDisplay: CaptureDisplayHandle? = null
    private var imageReader: CaptureReaderHandle? = null
    private var captureThread: CaptureThreadHandle? = null
    private var captureHandler: Handler? = null
    private var captureWidth: Int = 0
    private var captureHeight: Int = 0
    private var captureDensityDpi: Int = 0
    private var rotationWatcher: DisplayRotationWatcher? = null
    private var hasCaptureRunner: Boolean = false

    private val _hasConsent = MutableStateFlow(false)
    val hasConsent: StateFlow<Boolean> = _hasConsent.asStateFlow()

    private val _hasActiveProjection = MutableStateFlow(false)
    val hasActiveProjection: StateFlow<Boolean> = _hasActiveProjection.asStateFlow()

    private val _capturing = MutableStateFlow(false)
    val capturing: StateFlow<Boolean> = _capturing.asStateFlow()

    private val projectionCallback = object : MediaProjection.Callback() {
        override fun onStop() {
            Timber.i("MediaProjection stopped by system or user")
            stopCapture(clearConsent = true)
        }
    }

    /** 构造系统屏幕录制授权 Intent */
    fun createConsentIntent(context: Context): Intent {
        val manager = context.getSystemService(Context.MEDIA_PROJECTION_SERVICE) as MediaProjectionManager
        return manager.createScreenCaptureIntent()
    }

    /** 保存用户刚刚授予的 MediaProjection 令牌（Android 14+ 令牌单次有效） */
    fun storeConsent(resultCode: Int, data: Intent?) {
        if (resultCode != Activity.RESULT_OK || data == null) {
            Timber.w("MediaProjection consent rejected resultCode=%d", resultCode)
            return
        }
        synchronized(lock) {
            pendingConsent.set(ConsentToken(resultCode, Intent(data)))
            _hasConsent.value = true
        }
    }

    /** 当前是否已持有有效 MediaProjection 实例或待消费令牌 */
    fun hasPermission(): Boolean = synchronized(lock) {
        mediaProjection != null || pendingConsent.get() != null
    }

    /** 当前是否已持有活跃的 MediaProjection 实例（供 FGS 待机保活，防止 Android 14+ 停 FGS 吊销令牌） */
    fun hasActiveProjection(): Boolean = synchronized(lock) { mediaProjection != null }

    /** 是否需要在 RunForegroundService 启动时声明 FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION */
    fun needsMediaProjectionFgs(): Boolean = hasPermission()

    /** 返回当前活跃的 MediaProjection（供钓鱼碰钩声 AudioPlaybackCapture 复用），未启动时返回 null */
    internal fun activeMediaProjection(): MediaProjection? = synchronized(lock) { mediaProjection?.rawProjection }

    fun currentSize(): Pair<Int, Int>? = synchronized(lock) {
        if (captureWidth > 0 && captureHeight > 0) captureWidth to captureHeight else null
    }

    /**
     * 在已持有 mediaProjection FGS 的前提下启动 VirtualDisplay + ImageReader。
     * 若已在采集中且分辨率一致则直接复用。
     */
    fun startCapture(context: Context): Boolean {
        val appContext = context.applicationContext
        val (width, height, densityDpi) = readDisplayMetrics(appContext)
        return startCaptureWithMetrics(appContext, width, height, densityDpi)
    }

    internal fun startCaptureWithMetrics(
        appContext: Context,
        width: Int,
        height: Int,
        densityDpi: Int,
    ): Boolean {
        synchronized(lock) {
            if (mediaProjection != null) {
                if (virtualDisplay != null &&
                    imageReader != null &&
                    captureWidth == width &&
                    captureHeight == height &&
                    (captureDensityDpi == 0 || captureDensityDpi == densityDpi)
                ) {
                    _capturing.value = true
                    _hasConsent.value = true
                    _hasActiveProjection.value = true
                    captureHandler?.let { handler ->
                        if (rotationWatcher == null) {
                            attachRotationWatcherLocked(appContext, handler)
                        }
                    }
                    return true
                }
                // 复用已授权的活跃 MediaProjection（含单轮停采后恢复与屏幕旋转尺寸变更），免 Android 14+ 二次令牌
                rebuildVirtualDisplayLocked(width, height, densityDpi)
                val ok = virtualDisplay != null && imageReader != null
                if (ok) {
                    _capturing.value = true
                    _hasConsent.value = true
                    _hasActiveProjection.value = true
                    if (rotationWatcher == null) {
                        captureHandler?.let { attachRotationWatcherLocked(appContext, it) }
                    }
                } else {
                    // 恢复/重建失败与首启失败走同一套完整清理，释放 MediaProjection、旋转监听与旧帧状态
                    releaseLocked(clearConsent = true)
                }
                return ok
            }

            val token = pendingConsent.getAndSet(null)
            if (token == null) {
                _hasConsent.value = false
                _hasActiveProjection.value = false
                Timber.w("startCapture called without MediaProjection consent token")
                return false
            }

            val manager = appContext.getSystemService(Context.MEDIA_PROJECTION_SERVICE) as MediaProjectionManager
            val projection = runCatching {
                manager.getMediaProjection(token.resultCode, token.data)
            }.onFailure {
                Timber.e(it, "getMediaProjection failed (ensure mediaProjection FGS is active)")
            }.getOrNull() ?: run {
                _hasConsent.value = false
                _hasActiveProjection.value = false
                return false
            }

            val thread = HandlerThread("petit-mediaprojection").apply { start() }
            val handler = Handler(thread.looper)
            captureThread = wrapThread(thread)
            captureHandler = handler
            hasCaptureRunner = true
            mediaProjection = wrapProjection(projection)
            projection.registerCallback(projectionCallback, handler)

            rebuildVirtualDisplayLocked(width, height, densityDpi)
            val ok = virtualDisplay != null && imageReader != null
            _capturing.value = ok
            _hasConsent.value = ok
            _hasActiveProjection.value = ok
            if (ok) {
                attachRotationWatcherLocked(appContext, handler)
            } else {
                releaseLocked(clearConsent = true)
            }
            return ok
        }
    }

    private fun rebuildVirtualDisplayLocked(width: Int, height: Int, densityDpi: Int) {
        val sessionGen = synchronized(frameCommitLock) {
            latestBgrFrame.set(null)
            lastFrameAtMs = NO_FRAME_TIMESTAMP
            captureGeneration.incrementAndGet()
        }
        // 必须先清 native 惰性指针并关闭已持有的 Image，再切换/关闭旧 ImageReader，防止 UAF 与缓冲池句柄泄漏
        clearHeldNativeImage()
        val existingDisplay = virtualDisplay
        if (existingDisplay != null && imageReader != null) {
            runCatching { existingDisplay.setSurface(null) }
        }
        runCatching { imageReader?.clearListener() }
        runCatching { imageReader?.close() }
        imageReader = null

        val projection = mediaProjection ?: return
        if (!hasCaptureRunner) return
        val handler = captureHandler
        val reader = runCatching {
            captureReaderFactory?.invoke(width, height, PixelFormat.RGBA_8888, MAX_IMAGES)
                ?: wrapImageReader(
                    imageReaderFactory(width, height, PixelFormat.RGBA_8888, MAX_IMAGES),
                    sessionGen,
                )
        }.onFailure {
            Timber.e(it, "ImageReader.newInstance failed (%dx%d)", width, height)
        }.getOrNull() ?: return
        reader.setListener(handler) {}

        if (existingDisplay != null) {
            val needsResize = captureWidth != width ||
                captureHeight != height ||
                (captureDensityDpi != 0 && captureDensityDpi != densityDpi)
            var inPlaceSupported = true
            val inPlaceOk = try {
                val resized = if (needsResize) existingDisplay.resize(width, height, densityDpi) else true
                if (!resized) {
                    inPlaceSupported = false
                    false
                } else {
                    val attached = existingDisplay.setSurface(reader.surface)
                    if (!attached) {
                        inPlaceSupported = false
                        false
                    } else {
                        true
                    }
                }
            } catch (t: Throwable) {
                Timber.e(t, "VirtualDisplay in-place resize/setSurface failed (%dx%d)", width, height)
                false
            }
            if (inPlaceOk) {
                imageReader = reader
                captureWidth = width
                captureHeight = height
                captureDensityDpi = densityDpi
                Timber.i("ScreenCaptureSession resumed/resized in-place: %dx%d dpi=%d", width, height, densityDpi)
                return
            }
            if (inPlaceSupported) {
                // 真机 VirtualDisplay 抛异常（如投影已被系统回收）：严禁对同一投影二次 createVirtualDisplay，交由外层完整清理
                runCatching { reader.clearListener() }
                runCatching { reader.close() }
                runCatching { existingDisplay.release() }
                virtualDisplay = null
                return
            }
            // 测试桩未实现 resize/setSurface（返回 false）时回退释放重建路径
            runCatching { existingDisplay.release() }
            virtualDisplay = null
        }

        val display = runCatching {
            projection.createVirtualDisplay(width, height, densityDpi, reader.surface, handler)
        }.onFailure {
            Timber.e(it, "createVirtualDisplay failed (%dx%d)", width, height)
        }.getOrNull()

        if (display != null) {
            imageReader = reader
            virtualDisplay = display
            captureWidth = width
            captureHeight = height
            captureDensityDpi = densityDpi
            Timber.i("ScreenCaptureSession started: %dx%d dpi=%d", width, height, densityDpi)
        } else {
            runCatching { reader.clearListener() }
            runCatching { reader.close() }
        }
    }

    /** 在 capturing 生命周期内于现有 captureHandler 上注册主屏旋转监听，避免竖转横截帧与触摸错位 */
    private fun attachRotationWatcherLocked(appContext: Context, handler: Handler) {
        runCatching { rotationWatcher?.stop() }
        rotationWatcher = null
        val displayManager = appContext.getSystemService(Context.DISPLAY_SERVICE) as? DisplayManager ?: return
        var pendingRunnable: Runnable? = null
        val watcher = DisplayRotationWatcher(
            registerListener = { listener -> displayManager.registerDisplayListener(listener, handler) },
            unregisterListener = { listener -> displayManager.unregisterDisplayListener(listener) },
            scheduleDebounced = { delayMs, action ->
                pendingRunnable?.let(handler::removeCallbacks)
                val runnable = Runnable { action() }
                pendingRunnable = runnable
                handler.postDelayed(runnable, delayMs)
            },
            cancelScheduled = {
                pendingRunnable?.let(handler::removeCallbacks)
                pendingRunnable = null
            },
            readMetrics = { runCatching { readDisplayMetrics(appContext) }.getOrNull() },
            currentSize = ::currentSize,
            onSizeChanged = { w, h, dpi -> handleDisplaySizeChanged(w, h, dpi) },
            debounceMs = DISPLAY_CHANGE_DEBOUNCE_MS,
        )
        runCatching {
            watcher.start()
            rotationWatcher = watcher
        }.onFailure {
            Timber.w(it, "Failed to register DisplayListener for ScreenCaptureSession")
        }
    }

    internal fun handleDisplaySizeChanged(width: Int, height: Int, densityDpi: Int) {
        synchronized(lock) {
            if (mediaProjection == null || !hasCaptureRunner || !_capturing.value) return
            if (captureWidth == width && captureHeight == height) return
            Timber.i(
                "ScreenCaptureSession display size changed: %dx%d -> %dx%d dpi=%d",
                captureWidth,
                captureHeight,
                width,
                height,
                densityDpi,
            )
            rebuildVirtualDisplayLocked(width, height, densityDpi)
            if (virtualDisplay == null || imageReader == null) {
                // 旋转重建失败必须彻底释放旧会话并停止旋转监听，避免残留有效权限假象或悬空监听
                releaseLocked(clearConsent = true)
            }
        }
    }

    private fun onImageAvailable(reader: ImageReader, sessionGen: Long) {
        val acquired = try {
            reader.acquireLatestImage() ?: return
        } catch (t: Throwable) {
            Timber.w(t, "Error acquiring MediaProjection frame")
            return
        }
        processAcquiredImage(acquired, sessionGen)
    }

    /**
     * 惰性持有最新 [Image]：向 native 仅登记 DirectByteBuffer 指针（零 60fps 盲转码），
     * 并立即 close 被替换的旧 Image 防止 ImageReader 缓冲池耗尽。
     */
    internal fun processAcquiredImage(
        acquired: Image,
        sessionGen: Long,
        clockMs: () -> Long = defaultClockMs,
    ) = processAcquiredFrame(AndroidImageFrameHandle(acquired), sessionGen, clockMs)

    internal fun processAcquiredFrame(
        acquired: AcquiredFrameHandle,
        sessionGen: Long,
        clockMs: () -> Long = defaultClockMs,
    ) {
        var imageToClose: AutoCloseable? = acquired
        try {
            if (captureGeneration.get() != sessionGen) return
            val buffer = acquired.buffer ?: return
            val width = acquired.width
            val height = acquired.height
            val rowStride = acquired.rowStride
            val pixelStride = acquired.pixelStride
            if (width <= 0 || height <= 0 || rowStride <= 0 || pixelStride < 3) return

            // Kotlin 侧按需抓拍导出仅在显式开启时执行；此时 acquired 尚未交给 heldNativeImage，独占访问安全
            recordAvailableFrame(
                width = width,
                height = height,
                clockMs = clockMs,
                shouldCommit = { captureGeneration.get() == sessionGen },
            ) {
                rgbaBufferToBgr24(buffer, width, height, rowStride, pixelStride)
            }

            synchronized(heldImageLock) {
                if (captureGeneration.get() == sessionGen &&
                    nativeFramePusher(buffer, width, height, rowStride, pixelStride)
                ) {
                    val previous = heldNativeImage
                    heldNativeImage = acquired
                    imageToClose = previous
                }
            }
        } catch (t: Throwable) {
            Timber.w(t, "Error reading MediaProjection frame")
        } finally {
            runCatching { imageToClose?.close() }
        }
    }

    /** 先经 native mutex 清空惰性 RGBA 指针（等待任何在途 CbScreencap 结束），再在锁外关闭持有的 Image。 */
    private fun clearHeldNativeImage() {
        val oldImage = synchronized(heldImageLock) {
            runCatching { nativeFrameClearer() }
            val previous = heldNativeImage
            heldNativeImage = null
            previous
        }
        runCatching { oldImage?.close() }
    }

    /**
     * 记录一帧已到达的单调时间戳，并在 BGR 导出激活时原子发布带递增序号的缓存帧。
     * 与 [freshBgrFrame] 共享同一单调时钟域（默认 [SystemClock.elapsedRealtime]），避免与墙上时钟混用。
     */
    internal fun recordAvailableFrame(
        width: Int,
        height: Int,
        clockMs: () -> Long = defaultClockMs,
        shouldCommit: () -> Boolean = { true },
        bgrSupplier: () -> ByteArray,
    ) {
        val frameAtMs = clockMs()
        // 像素转换在提交锁外执行，避免阻塞 stopCapture / 旋转重建
        val bgr = if (shouldExportBgr()) bgrSupplier() else null
        synchronized(frameCommitLock) {
            if (!shouldCommit()) return
            lastFrameAtMs = frameAtMs
            if (bgr != null && shouldExportBgr()) {
                val seq = bgrFrameSeq.incrementAndGet()
                latestBgrFrame.set(CachedBgrFrame(RawFrame(width, height, bgr, frameAtMs), seq))
            }
        }
    }

    /**
     * 暂停或彻底释放截屏会话：
     * - `clearConsent = false`（单轮任务结束/用户点击停止）：仅解绑输出 Surface、关闭 ImageReader 并暂停推帧，
     *   保留活跃的 [MediaProjection]（及 Android 14+ 唯一 [VirtualDisplay]）与授权态，下轮启动免二次授权；
     * - `clearConsent = true`（系统 `onStop()` 回收、切换非无障碍后端或 App 退出）：彻底 `mediaProjection.stop()` 并清空授权。
     */
    fun stopCapture(clearConsent: Boolean = false) {
        synchronized(lock) {
            releaseLocked(clearConsent)
        }
    }

    private fun releaseLocked(clearConsent: Boolean) {
        // 先推进会话代次并清空帧状态，阻断在途 onImageAvailable 迟到帧写回
        synchronized(frameCommitLock) {
            captureGeneration.incrementAndGet()
            latestBgrFrame.set(null)
            lastFrameAtMs = NO_FRAME_TIMESTAMP
        }
        // 在关闭 ImageReader 前先撤销 native 惰性指针并关闭持有的最新 Image，防止 UAF 与缓冲泄漏
        clearHeldNativeImage()
        // 再注销 DisplayListener 并取消防抖回调，杜绝 stopCapture 后迟到旋转重建与监听器泄漏
        runCatching { rotationWatcher?.stop() }
        rotationWatcher = null

        val keepProjection = !clearConsent && mediaProjection != null
        if (keepProjection) {
            var pauseFailed = false
            val currentDisplay = virtualDisplay
            if (currentDisplay != null) {
                val detached = try {
                    currentDisplay.setSurface(null)
                } catch (t: Throwable) {
                    Timber.w(t, "ScreenCaptureSession: setSurface(null) failed on pause; tearing down projection")
                    pauseFailed = true
                    false
                }
                if (!detached && !pauseFailed) {
                    runCatching { currentDisplay.release() }
                    virtualDisplay = null
                    captureWidth = 0
                    captureHeight = 0
                    captureDensityDpi = 0
                }
            }
            runCatching { imageReader?.clearListener() }
            runCatching { imageReader?.close() }
            imageReader = null
            if (!pauseFailed) {
                _capturing.value = false
                _hasActiveProjection.value = true
                _hasConsent.value = true
                return
            }
        }

        runCatching { virtualDisplay?.release() }
        virtualDisplay = null
        runCatching { imageReader?.clearListener() }
        runCatching { imageReader?.close() }
        imageReader = null
        runCatching { mediaProjection?.unregisterAndStop(projectionCallback) }
        mediaProjection = null
        runCatching { captureThread?.quitSafely() }
        captureThread = null
        captureHandler = null
        hasCaptureRunner = false
        captureWidth = 0
        captureHeight = 0
        captureDensityDpi = 0
        if (clearConsent) {
            pendingConsent.set(null)
        }
        _capturing.value = false
        _hasActiveProjection.value = false
        _hasConsent.value = pendingConsent.get() != null
    }

    /** 是否已经有帧到达；不依赖 BGR 副本，默认路径零转换时也能正确回答 */
    fun hasFrame(): Boolean = lastFrameAtMs != NO_FRAME_TIMESTAMP

    /** 开启/关闭 Kotlin 侧 BGR 副本；关闭时清掉旧帧，避免调用方拿到过期数据 */
    fun setBgrExportEnabled(enabled: Boolean) {
        synchronized(frameCommitLock) {
            explicitBgrExportEnabled = enabled
            if (!enabled) latestBgrFrame.set(null)
        }
    }

    /** 获取最新 BGR24 帧（线程安全快照）；未开启 BGR 副本时为 null */
    fun latestFrame(): RawFrame? = latestBgrFrame.get()?.frame

    /** 将最新帧转为 Bitmap（调用方负责 recycle） */
    fun latestBitmap(): Bitmap? {
        val frame = freshBgrFrame() ?: return null
        return bgr24ToBitmap(frame.bgr24, frame.width, frame.height)
    }

    private fun shouldExportBgr(): Boolean =
        explicitBgrExportEnabled || bgrExportWaiters.get() > 0

    internal fun isBgrExportActive(): Boolean = shouldExportBgr()

    internal fun installActiveSessionForTest(
        projection: MediaProjection,
        display: VirtualDisplay,
        reader: ImageReader,
        handler: Handler,
        thread: HandlerThread? = null,
        watcher: DisplayRotationWatcher? = null,
        width: Int,
        height: Int,
    ) {
        installActiveHandlesForTest(
            projection = wrapProjection(projection),
            display = wrapDisplay(display),
            reader = wrapImageReader(reader, captureGeneration.get()),
            handler = handler,
            thread = thread?.let(::wrapThread),
            watcher = watcher,
            width = width,
            height = height,
        )
    }

    internal fun installActiveHandlesForTest(
        projection: CaptureProjectionHandle,
        display: CaptureDisplayHandle,
        reader: CaptureReaderHandle,
        handler: Handler? = null,
        thread: CaptureThreadHandle? = null,
        watcher: DisplayRotationWatcher? = null,
        width: Int,
        height: Int,
    ) {
        synchronized(lock) {
            mediaProjection = projection
            virtualDisplay = display
            imageReader = reader
            captureHandler = handler
            hasCaptureRunner = true
            captureThread = thread
            rotationWatcher = watcher
            captureWidth = width
            captureHeight = height
            captureDensityDpi = 0
            _capturing.value = true
            _hasActiveProjection.value = true
            _hasConsent.value = true
        }
    }

    internal fun simulateSystemProjectionStopForTest() {
        projectionCallback.onStop()
    }

    private fun wrapDisplay(display: VirtualDisplay): CaptureDisplayHandle = object : CaptureDisplayHandle {
        override fun release() = display.release()
        override fun resize(width: Int, height: Int, densityDpi: Int): Boolean {
            display.resize(width, height, densityDpi)
            return true
        }

        override fun setSurface(surface: Surface?): Boolean {
            display.setSurface(surface)
            return true
        }
    }

    private fun wrapImageReader(reader: ImageReader, sessionGen: Long): CaptureReaderHandle =
        object : CaptureReaderHandle {
            override val surface: Surface? get() = reader.surface
            override fun clearListener() = reader.setOnImageAvailableListener(null, null)
            override fun setListener(handler: Handler?, onAvailable: () -> Unit) {
                reader.setOnImageAvailableListener({ r -> onImageAvailable(r, sessionGen) }, handler)
            }
            override fun close() = reader.close()
        }

    private fun wrapProjection(projection: MediaProjection): CaptureProjectionHandle =
        object : CaptureProjectionHandle {
            override val rawProjection: MediaProjection = projection
            override fun createVirtualDisplay(
                width: Int,
                height: Int,
                densityDpi: Int,
                surface: Surface?,
                handler: Handler?,
            ): CaptureDisplayHandle? = projection.createVirtualDisplay(
                "PetitMeowCapture",
                width,
                height,
                densityDpi,
                DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR,
                surface,
                null,
                handler,
            )?.let(::wrapDisplay)

            override fun unregisterAndStop(callback: MediaProjection.Callback) {
                runCatching { projection.unregisterCallback(callback) }
                projection.stop()
            }
        }

    private fun wrapThread(thread: HandlerThread): CaptureThreadHandle = object : CaptureThreadHandle {
        override fun quitSafely() {
            thread.quitSafely()
        }
    }

    internal fun currentCaptureGenerationForTest(): Long = captureGeneration.get()

    internal fun resetFrameStateForTest() {
        synchronized(lock) {
            imageReaderFactory = ImageReader::newInstance
            captureReaderFactory = null
            releaseLocked(clearConsent = true)
            nativeFramePusher = { buffer, width, height, rowStride, pixelStride ->
                if (CustomControllerNative.loaded && buffer.isDirect) {
                    CustomControllerNative.pushRgbaFrame(buffer, width, height, rowStride, pixelStride)
                } else {
                    false
                }
            }
            nativeFrameClearer = CustomControllerNative::clearFrame
        }
        synchronized(frameCommitLock) {
            captureGeneration.incrementAndGet()
            latestBgrFrame.set(null)
            lastFrameAtMs = NO_FRAME_TIMESTAMP
            explicitBgrExportEnabled = false
            bgrExportWaiters.set(0)
            bgrFrameSeq.set(0L)
        }
    }

    private fun isFrameFresh(frame: RawFrame, nowMs: Long, maxAgeMs: Long): Boolean {
        val ageMs = nowMs - frame.timestampMs
        return ageMs in 0L..maxAgeMs
    }

    /**
     * 取一帧可用的 BGR 副本
     *
     * 默认路径不保留副本，所以这里按需临时打开转换、等一帧到达再恢复。
     * 只在抓拍入口调，且调用方都在后台线程（`Dispatchers.IO` 或校准流程），可以短暂阻塞。
     * 缓存帧超过 [maxAgeMs] 或时间戳早于/越过单调时钟基线就当过期，绝不把旧缓存当作新帧返回。
     */
    internal fun freshBgrFrame(
        timeoutMs: Long = FRAME_WAIT_TIMEOUT_MS,
        maxAgeMs: Long = CACHED_FRAME_MAX_AGE_MS,
        clockMs: () -> Long = defaultClockMs,
        sleepMs: (Long) -> Unit = { Thread.sleep(it) },
    ): RawFrame? {
        val safeMaxAgeMs = maxAgeMs.coerceAtLeast(0L)
        val safeTimeoutMs = timeoutMs.coerceAtLeast(0L)
        // 先 acquire 帧引用再读单调时钟，确保 happens-before 下刚发布的同源帧不会算出负 ageMs
        val cached = latestBgrFrame.get()
        val startMs = clockMs()
        if (cached != null && isFrameFresh(cached.frame, startMs, safeMaxAgeMs)) {
            return cached.frame
        }

        val staleFrame = cached?.frame
        val staleSeq = cached?.seq ?: 0L
        bgrExportWaiters.incrementAndGet()
        try {
            while (true) {
                val candidate = latestBgrFrame.get()
                val now = clockMs()
                if (candidate != null &&
                    candidate.frame !== staleFrame &&
                    candidate.seq > staleSeq &&
                    isFrameFresh(candidate.frame, now, safeMaxAgeMs)
                ) {
                    return candidate.frame
                }
                val elapsedMs = (now - startMs).coerceAtLeast(0L)
                val remainingMs = safeTimeoutMs - elapsedMs
                if (remainingMs <= 0L) return null
                try {
                    sleepMs(minOf(FRAME_POLL_MS, remainingMs))
                } catch (_: InterruptedException) {
                    Thread.currentThread().interrupt()
                    return null
                }
            }
        } finally {
            // 只释放本次按需导出引用，不清缓存：本次已取出的 RawFrame 不受影响，短时间内仍可命中刚这一帧
            bgrExportWaiters.decrementAndGet()
        }
    }

    /** 单帧保存为 PNG 文件 */
    fun captureToPng(outputFile: File): Boolean {
        val bitmap = latestBitmap() ?: return false
        return try {
            outputFile.parentFile?.mkdirs()
            outputFile.outputStream().use { out ->
                bitmap.compress(Bitmap.CompressFormat.PNG, 100, out)
            }
        } catch (t: Throwable) {
            Timber.w(t, "Failed to write PNG frame to %s", outputFile.absolutePath)
            false
        } finally {
            bitmap.recycle()
        }
    }

    /** 单帧编码为 JPEG 字节 */
    fun captureToJpegBytes(quality: Int = 90): ByteArray? {
        val bitmap = latestBitmap() ?: return null
        return try {
            val out = ByteArrayOutputStream()
            bitmap.compress(Bitmap.CompressFormat.JPEG, quality.coerceIn(10, 100), out)
            out.toByteArray()
        } finally {
            bitmap.recycle()
        }
    }

    /** 连拍 [count] 帧（默认 5 帧、300ms 间隔），写入 [outputDir] 并返回成功文件列表 */
    suspend fun captureBurstPng(
        outputDir: File,
        count: Int = 5,
        intervalMs: Long = 300L,
    ): List<File> {
        outputDir.mkdirs()
        val files = mutableListOf<File>()
        val stamp = System.currentTimeMillis()
        for (i in 0 until count) {
            val file = File(outputDir, "frame_${stamp}_${i + 1}.png")
            if (captureToPng(file)) {
                files += file
            }
            if (i + 1 < count) {
                delay(intervalMs)
            }
        }
        return files
    }

    private fun readDisplayMetrics(context: Context): Triple<Int, Int, Int> {
        val wm = context.getSystemService(Context.WINDOW_SERVICE) as WindowManager
        val densityDpi = context.resources.displayMetrics.densityDpi.coerceAtLeast(160)
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            val bounds = wm.currentWindowMetrics.bounds
            Triple(bounds.width().coerceAtLeast(1), bounds.height().coerceAtLeast(1), densityDpi)
        } else {
            val metrics = DisplayMetrics()
            @Suppress("DEPRECATION")
            wm.defaultDisplay.getRealMetrics(metrics)
            Triple(metrics.widthPixels.coerceAtLeast(1), metrics.heightPixels.coerceAtLeast(1), densityDpi)
        }
    }

    internal fun rgbaBufferToBgr24(
        buffer: java.nio.ByteBuffer,
        width: Int,
        height: Int,
        rowStride: Int,
        pixelStride: Int,
    ): ByteArray {
        val dup = buffer.duplicate().apply { rewind() }
        val rowBytes = ByteArray(rowStride)
        val out = ByteArray(width * height * 3)
        var dst = 0
        for (y in 0 until height) {
            val remaining = dup.remaining()
            if (remaining <= 0) break
            val toRead = minOf(rowStride, remaining)
            dup.get(rowBytes, 0, toRead)
            var src = 0
            for (x in 0 until width) {
                if (src + 2 >= toRead) break
                out[dst] = rowBytes[src + 2]
                out[dst + 1] = rowBytes[src + 1]
                out[dst + 2] = rowBytes[src]
                src += pixelStride
                dst += 3
            }
        }
        return out
    }

    internal fun bgr24ToBitmap(bgr: ByteArray, width: Int, height: Int): Bitmap {
        val pixels = IntArray(width * height)
        var src = 0
        for (i in pixels.indices) {
            val b = bgr[src].toInt() and 0xFF
            val g = bgr[src + 1].toInt() and 0xFF
            val r = bgr[src + 2].toInt() and 0xFF
            pixels[i] = (0xFF shl 24) or (r shl 16) or (g shl 8) or b
            src += 3
        }
        return Bitmap.createBitmap(pixels, width, height, Bitmap.Config.ARGB_8888)
    }

    // 1 槽由 native 惰性引用持有 + 1 槽供 onImageAvailable 抓取 + 2 槽余量给 SurfaceFlinger，防缓冲池耗尽
    private const val MAX_IMAGES = 4
    private const val NO_FRAME_TIMESTAMP = -1L

    /** 抓拍等一期帧的上限：虚拟显示静止时推帧会变慢，500ms 足够一次正常回调 */
    internal const val FRAME_WAIT_TIMEOUT_MS = 500L

    /** 等待时的轮询间隔，约一帧时间 */
    internal const val FRAME_POLL_MS = 16L

    /** 缓存帧的最大可用时差：超过就当没有，宁可现等一帧也不给过期画面 */
    internal const val CACHED_FRAME_MAX_AGE_MS = 500L

    /** 旋转过渡期防抖窗口：合并系统短时间内连续派发的 onDisplayChanged */
    internal const val DISPLAY_CHANGE_DEBOUNCE_MS = 120L
}

/**
 * 主屏旋转/尺寸变更监听器（无障碍竖转横镜像重建）：
 * - 仅监听 [Display.DEFAULT_DISPLAY]，忽略镜像 VirtualDisplay 自身变更防止自激；
 * - 通过防抖合并旋转过渡动画期的高频回调；
 * - [start] 与 [stop] 成对注册/注销，停止后彻底阻断迟到防抖回调并防止监听器泄漏。
 */
internal class DisplayRotationWatcher(
    private val registerListener: (DisplayManager.DisplayListener) -> Unit,
    private val unregisterListener: (DisplayManager.DisplayListener) -> Unit,
    private val scheduleDebounced: (delayMs: Long, action: () -> Unit) -> Unit,
    private val cancelScheduled: () -> Unit,
    private val readMetrics: () -> Triple<Int, Int, Int>?,
    private val currentSize: () -> Pair<Int, Int>?,
    private val onSizeChanged: (width: Int, height: Int, densityDpi: Int) -> Unit,
    private val debounceMs: Long = ScreenCaptureSession.DISPLAY_CHANGE_DEBOUNCE_MS,
) {
    private val stateLock = Any()
    private var activeListener: DisplayManager.DisplayListener? = null
    private var stopped = false

    fun start() {
        val listener = object : DisplayManager.DisplayListener {
            override fun onDisplayAdded(displayId: Int) = Unit
            override fun onDisplayRemoved(displayId: Int) = Unit
            override fun onDisplayChanged(displayId: Int) {
                if (displayId != Display.DEFAULT_DISPLAY) return
                synchronized(stateLock) {
                    if (stopped || activeListener == null) return
                    cancelScheduled()
                    scheduleDebounced(debounceMs) { checkAndNotify() }
                }
            }
        }
        synchronized(stateLock) {
            if (stopped || activeListener != null) return
            activeListener = listener
            try {
                registerListener(listener)
            } catch (t: Throwable) {
                activeListener = null
                throw t
            }
        }
    }

    fun stop() {
        val listener = synchronized(stateLock) {
            stopped = true
            cancelScheduled()
            val old = activeListener
            activeListener = null
            old
        }
        if (listener != null) {
            runCatching { unregisterListener(listener) }
        }
    }

    private fun checkAndNotify() {
        val stillActive = synchronized(stateLock) { !stopped && activeListener != null }
        if (!stillActive) return
        val (width, height, densityDpi) = readMetrics() ?: return
        if (width <= 0 || height <= 0) return
        val current = currentSize()
        if (current != null && current.first == width && current.second == height) return
        onSizeChanged(width, height, densityDpi)
    }
}
