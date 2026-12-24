package com.aliothmoon.maafw.remote.internal

import android.os.Binder
import android.os.Build
import android.os.IBinder
import android.os.Parcel
import android.os.SystemClock
import com.aliothmoon.maafw.bridge.NativeBridgeLib
import com.aliothmoon.maafw.third.Ln
import com.aliothmoon.maafw.third.wrappers.ServiceManager
import java.lang.reflect.Proxy
import kotlin.concurrent.thread

/**
 * 后台虚拟屏上的目标游戏实时帧率
 *
 * Android 13+ 优先用 SurfaceFlinger 的 task present-to-present FPS；旧系统或注册失败时，
 * 按 libbridge 收到的合成帧计数做差。虚拟屏预览上只有目标游戏，两种口径都可用。
 */
object GameFpsMonitor {

    private const val TAG = "GameFpsMonitor"
    const val UNKNOWN = -1f
    const val FALLBACK_API_BELOW_33 = "api_below_33"
    const val FALLBACK_TASK_NOT_FOUND = "task_not_found"
    const val FALLBACK_REGISTER_TASK_FPS_FAILED = "register_task_fps_failed"

    /** 帧率真实采样口径，避免将 SurfaceFlinger 任务提交帧率与 AImageReader 采集帧率混为一谈 */
    enum class SourceKind(val wire: String) {
        NONE("none"),
        TASK_FPS("task_fps"),
        FRAME_COUNT("frame_count"),
    }

    /** 只读实时采样快照，供结构化诊断与预览角标透明展示，绝不修改或伪造帧率数值 */
    data class FpsSnapshot(
        val fps: Float,
        val sourceKind: SourceKind,
        val sourceDetail: String,
        val targetPackage: String?,
        val fallbackReason: String?,
    )

    internal data class SourceSelection(
        val source: Source,
        val fallbackReason: String?,
    )

    /** SurfaceFlinger 只在合成时派发；静止画面超过该时长视为 0 FPS */
    private const val TASK_FPS_STALE_MS = 2_000L
    private const val FRAME_COUNT_INTERVAL_MS = 1_000L

    @Volatile
    private var source: Source? = null

    @Volatile
    private var targetPackage: String? = null

    @Volatile
    private var lastFallbackReason: String? = null

    @JvmStatic
    @Synchronized
    fun start(packageName: String) {
        stop()
        val selection = selectAndStartSource(
            packageName = packageName,
            sdkInt = Build.VERSION.SDK_INT,
            findTaskId = ActivityUtils::findTaskId,
            createTaskSource = ::TaskFpsSource,
            createFrameCountSource = ::FrameCountSource,
        )
        source = selection.source
        targetPackage = packageName
        lastFallbackReason = selection.fallbackReason
        Ln.i(
            "$TAG: start kind=${selection.source.kind.wire} source=${selection.source.name} pkg=$packageName" +
                (selection.fallbackReason?.let { " fallback=$it" } ?: ""),
        )
    }

    /** 游戏不是由框架拉起时，看门狗确认它在虚拟屏上后从这里补启动 */
    @JvmStatic
    @Synchronized
    fun ensureStarted(packageName: String) {
        if (source == null) start(packageName)
    }

    @JvmStatic
    @Synchronized
    fun stop() {
        source?.let {
            it.stop()
            Ln.i("$TAG: stop kind=${it.kind.wire} source=${it.name}")
        }
        source = null
        targetPackage = null
        lastFallbackReason = null
    }

    @JvmStatic
    fun currentFps(): Float = source?.currentFps() ?: UNKNOWN

    @JvmStatic
    fun currentSourceKind(): SourceKind = source?.kind ?: SourceKind.NONE

    @JvmStatic
    fun currentSourceName(): String = source?.name ?: SourceKind.NONE.wire

    @JvmStatic
    fun currentSnapshot(): FpsSnapshot {
        val current = source
        return FpsSnapshot(
            fps = current?.currentFps() ?: UNKNOWN,
            sourceKind = current?.kind ?: SourceKind.NONE,
            sourceDetail = current?.name ?: SourceKind.NONE.wire,
            targetPackage = targetPackage,
            fallbackReason = lastFallbackReason,
        )
    }

    /** 纯策略选择与回退路径，供 JVM 单测覆盖 TaskFps 与 FrameCount 切换边界 */
    internal fun selectAndStartSource(
        packageName: String,
        sdkInt: Int,
        findTaskId: (String) -> Int?,
        createTaskSource: (Int) -> Source,
        createFrameCountSource: () -> Source,
        logWarn: (String) -> Unit = Ln::w,
    ): SourceSelection {
        if (sdkInt < Build.VERSION_CODES.TIRAMISU) {
            return SourceSelection(
                source = createFrameCountSource().also { it.start() },
                fallbackReason = FALLBACK_API_BELOW_33,
            )
        }
        val taskId = findTaskId(packageName)
        if (taskId == null) {
            logWarn("$TAG: no task for $packageName, fall back to frame count")
            return SourceSelection(
                source = createFrameCountSource().also { it.start() },
                fallbackReason = FALLBACK_TASK_NOT_FOUND,
            )
        }
        val taskSource = createTaskSource(taskId)
        if (taskSource.start()) {
            return SourceSelection(source = taskSource, fallbackReason = null)
        }
        return SourceSelection(
            source = createFrameCountSource().also { it.start() },
            fallbackReason = FALLBACK_REGISTER_TASK_FPS_FAILED,
        )
    }

    internal interface Source {
        val kind: SourceKind
        val name: String

        /** 失败返回 false，调用方换下一种来源 */
        fun start(): Boolean
        fun stop()
        fun currentFps(): Float
    }

    /** ITaskFpsCallback 只有一个 oneway onFpsReported(float)，手工 Binder 比引入隐藏类副本轻 */
    private class TaskFpsSource(private val taskId: Int) : Source {

        override val kind = SourceKind.TASK_FPS
        override val name = "TaskFps(task=$taskId)"

        @Volatile
        private var fps = 0f

        @Volatile
        private var lastReportMs = 0L

        private val binder = object : Binder() {
            init {
                attachInterface(null, DESCRIPTOR)
            }

            override fun onTransact(code: Int, data: Parcel, reply: Parcel?, flags: Int): Boolean {
                if (code != TRANSACTION_ON_FPS_REPORTED) return super.onTransact(code, data, reply, flags)
                data.enforceInterface(DESCRIPTOR)
                fps = data.readFloat()
                lastReportMs = SystemClock.elapsedRealtime()
                return true
            }
        }

        private val callback: Any? = runCatching {
            val iface = Class.forName("android.window.ITaskFpsCallback")
            Proxy.newProxyInstance(iface.classLoader, arrayOf(iface)) { proxy, method, args ->
                when (method.name) {
                    "asBinder" -> binder
                    "hashCode" -> System.identityHashCode(proxy)
                    "equals" -> proxy === args[0]
                    "toString" -> name
                    else -> null
                }
            }
        }.getOrNull()

        override fun start(): Boolean {
            val cb = callback ?: return false
            val ok = ServiceManager.getWindowManager().registerTaskFpsCallback(taskId, cb)
            if (ok) lastReportMs = SystemClock.elapsedRealtime()
            else Ln.w("$TAG: registerTaskFpsCallback failed, fall back to frame count")
            return ok
        }

        override fun stop() {
            callback?.let { ServiceManager.getWindowManager().unregisterTaskFpsCallback(it) }
        }

        override fun currentFps(): Float =
            if (SystemClock.elapsedRealtime() - lastReportMs > TASK_FPS_STALE_MS) 0f else fps

        private companion object {
            const val DESCRIPTOR = "android.window.ITaskFpsCallback"
            const val TRANSACTION_ON_FPS_REPORTED = IBinder.FIRST_CALL_TRANSACTION
        }
    }

    private class FrameCountSource : Source {

        override val kind = SourceKind.FRAME_COUNT
        override val name = "FrameCount"

        @Volatile
        private var fps = 0f

        @Volatile
        private var running = false
        private var worker: Thread? = null

        override fun start(): Boolean {
            running = true
            worker = thread(start = false, isDaemon = true, name = "game-fps-sampler") {
                val estimator = FrameCountFpsEstimator()
                PrivilegedCoroutineGuard.runGuardedStep("GameFpsMonitor.initSample") {
                    estimator.sample(NativeBridgeLib.getFrameCount(), System.nanoTime())
                }
                while (running) {
                    try {
                        Thread.sleep(FRAME_COUNT_INTERVAL_MS)
                    } catch (_: InterruptedException) {
                        break
                    }
                    PrivilegedCoroutineGuard.runGuardedStep("GameFpsMonitor.sample") {
                        estimator.sample(NativeBridgeLib.getFrameCount(), System.nanoTime())?.let { fps = it }
                    }
                }
            }.apply {
                uncaughtExceptionHandler =
                    PrivilegedCoroutineGuard.workerThreadExceptionHandler("GameFpsMonitor.sampler")
                start()
            }
            return true
        }

        override fun stop() {
            running = false
            worker?.interrupt()
            worker = null
        }

        override fun currentFps(): Float = fps
    }
}
