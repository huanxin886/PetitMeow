package com.aliothmoon.maafw.dataset

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.runner.PetitShot
import com.aliothmoon.maafw.runner.isPetitShotLine
import com.aliothmoon.maafw.runner.parsePetitShotLine
import java.io.File
import java.util.concurrent.atomic.AtomicLong
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.launch
import timber.log.Timber

/**
 * 运行期 12 类脱敏截图采集与单帧轻量连续直传的进程级协调总线。
 *
 * 与遥测二级优化开关严格联动：
 * - 默认关闭（[consentProvider] 返回 `false`），未同时同意主遥测与二级开关时绝不截帧、不落盘、不上传；
 * - 采样走有界单消费者队列（容量 64），避免高频事件反压执行链；
 * - 每采集 1 帧在内存内完成 UID 涂黑、等比缩放（最长边 `<= 960px`）与强压缩（`<= 112 KiB`）后，
 *   立即交付 [frameUploader] 经独立通道 3（`POST /ingest/v1/optimize-images`）平滑连续直传，
 *   不再攒到轮末打包上传大 ZIP；同时保留已涂黑压缩帧供用户显式 [DatasetExport] 本地导出；
 * - 用户关闭或撤回授权时，[revokeAndClearQueue] 立即停采、触发 [onRevoke] 取消在途直传请求并清空待传缓存。
 */
object DatasetCaptureBus {
    private data class Session(
        val runId: String,
        val generation: Long,
        val store: DatasetCaptureStore,
        val saveCurrentFrame: suspend (String) -> Boolean,
    )

    private sealed interface Command {
        data class Capture(val session: Session, val shot: PetitShot) : Command
        data class End(val session: Session) : Command
    }

    private val generation = AtomicLong(0L)
    private var scope: CoroutineScope = CoroutineScope(SupervisorJob() + MaaDispatchers.IO)
    private var ioDispatcher: CoroutineDispatcher = MaaDispatchers.IO
    private var queue: Channel<Command> = Channel(capacity = QUEUE_CAPACITY)
    private var consumerJob: Job? = null

    @Volatile
    private var session: Session? = null

    @Volatile
    private var rootDir: File? = null

    /** 由 [com.aliothmoon.maafw.telemetry.TelemetryController] 注册：主遥测与二级开关均开启时返回 true */
    @Volatile
    var consentProvider: () -> Boolean = { false }

    /** 由 [com.aliothmoon.maafw.telemetry.TelemetryController] 注册：将单帧已涂黑强压缩样本送入连续轻量上传队列 */
    @Volatile
    var frameUploader: ((DatasetCaptureStore.CapturedFrame) -> Boolean)? = null

    /** 由 [com.aliothmoon.maafw.telemetry.TelemetryController] 注册：撤回授权时同步取消单图上传队列与在途 OkHttp 请求 */
    @Volatile
    var onRevoke: (() -> Unit)? = null

    /** 动态密钥快照，用于采集元信息与可选请求头脱敏 */
    @Volatile
    var secretsProvider: suspend () -> Collection<String> = { emptyList() }

    /** 生产环境使用默认工厂；单测可覆写以注入纯 JVM 测试 store */
    @Volatile
    internal var storeFactory: (File) -> DatasetCaptureStore = { dir -> DatasetCaptureStore(dir) }

    init {
        startConsumer()
    }

    private fun startConsumer() {
        consumerJob?.cancel()
        val channel = queue
        consumerJob = scope.launch(ioDispatcher) {
            for (cmd in channel) {
                when (cmd) {
                    is Command.Capture -> handleCapture(cmd)
                    is Command.End -> handleEnd(cmd)
                }
            }
        }
    }

    private suspend fun handleCapture(cmd: Command.Capture) {
        if (!isSessionAuthorized(cmd.session)) return
        val dynamicSecrets = runCatching { secretsProvider() }.getOrDefault(emptyList())
        if (!isSessionAuthorized(cmd.session)) return
        val frame = runCatching {
            cmd.session.store.captureFrame(
                runId = cmd.session.runId,
                shot = cmd.shot,
                saveCurrentFrame = { path ->
                    if (!isSessionAuthorized(cmd.session)) false else cmd.session.saveCurrentFrame(path)
                },
                dynamicSecrets = dynamicSecrets,
            )
        }.getOrElse {
            if (it is CancellationException) throw it
            Timber.w(it, "DatasetCapture: capture failed")
            null
        } ?: return

        // 截帧过程中若刚好被撤回，立刻清掉刚刚落盘的文件且绝不入队上传
        if (!isSessionAuthorized(cmd.session)) {
            runCatching { frame.file.delete() }
            return
        }
        val queued = runCatching { frameUploader?.invoke(frame) == true }.getOrDefault(false)
        Timber.d(
            "DatasetCapture: kept %s (%s, %s, %d bytes, streamed=%s)",
            frame.file.name,
            cmd.shot.event,
            frame.contentType,
            frame.imageBytes.size,
            queued,
        )
    }

    private fun handleEnd(cmd: Command.End) {
        if (!isSessionAuthorized(cmd.session)) return
        // 单帧已在采集时实时流式直传，轮末仅执行磁盘 FIFO 配额兜底
        runCatching { cmd.session.store.sweepQuota() }
    }

    private fun isSessionAuthorized(target: Session): Boolean =
        target.generation == generation.get() && consentProvider()

    /** Application 启动时调一次；未配置时 [begin] 直接跳过，采集静默不生效 */
    fun configure(filesDir: File) {
        rootDir = File(filesDir, DATASET_DIR).apply { mkdirs() }
    }

    /**
     * 一轮开始：仅当主遥测 + 二级优化开关均已同意时激活本轮采集会话。
     * 启动前回收已导出目录、清除异常残留瞬时文件并执行 128 MiB 配额兜底。
     */
    fun begin(runId: String, saveCurrentFrame: suspend (String) -> Boolean) {
        if (!consentProvider()) {
            session = null
            return
        }
        val dir = rootDir ?: return
        val store = storeFactory(dir)
        runCatching { store.cleanupExported() }
            .onSuccess { if (it > 0) Timber.i("DatasetCapture: cleaned %d exported dirs", it) }
        runCatching { store.sweepQuota() }
        store.resetRun(runId)
        session = Session(
            runId = runId,
            generation = generation.get(),
            store = store,
            saveCurrentFrame = saveCurrentFrame,
        )
    }

    /** 一轮结束：通过单消费者队列保证已入队截帧处理完后再收尾配额 */
    fun end() {
        val current = session ?: return
        session = null
        if (!isSessionAuthorized(current)) return
        val cmd = Command.End(current)
        if (!queue.trySend(cmd).isSuccess) {
            scope.launch { queue.send(cmd) }
        }
    }

    /**
     * 关闭或撤回二级开关 / 主遥测开关时立即调用：
     * 1) 递增代际号并清空活跃 session，后续所有截帧行立刻失效；
     * 2) 排空内存待采队列并通知上传器立即取消在途请求与清空上传队列；
     * 3) 清理本机缓存样本目录与异常残留瞬时文件，保证撤回后零残留、零补发。
     */
    fun revokeAndClearQueue() {
        generation.incrementAndGet()
        session = null
        while (queue.tryReceive().isSuccess) {
            // drain queued commands immediately
        }
        runCatching { onRevoke?.invoke() }
            .onFailure { Timber.w(it, "DatasetCapture: revoke uploader hook failed") }
        val dir = rootDir ?: return
        runCatching { storeFactory(dir).clearAllPending() }
            .onFailure { Timber.w(it, "DatasetCapture: revoke cleanup failed") }
    }

    /** 当前轮的统计；未开始采集时返回 null */
    fun stats(): DatasetCaptureStore.CaptureStats? =
        session?.let { it.store.stats(it.runId) }

    /**
     * 在 agent stdout 回调里同步调用。
     * @return true 表示这行是采集协议，调用方不要再当普通日志渲染
     */
    fun onShotLine(line: String): Boolean {
        if (!isPetitShotLine(line)) return false
        val current = session ?: return true
        if (!isSessionAuthorized(current)) {
            session = null
            return true
        }
        val shot = parsePetitShotLine(line) ?: return true
        queue.trySend(Command.Capture(current, shot))
        return true
    }

    /** 单测专用重置：注入测试目录、调度器与 store 工厂，确保用例间零串扰 */
    internal fun resetForTest(
        testRootDir: File?,
        testScope: CoroutineScope,
        testDispatcher: CoroutineDispatcher,
        testStoreFactory: (File) -> DatasetCaptureStore = { dir -> DatasetCaptureStore(dir) },
    ) {
        generation.incrementAndGet()
        session = null
        consumerJob?.cancel()
        queue.close()
        queue = Channel(capacity = QUEUE_CAPACITY)
        scope = testScope
        ioDispatcher = testDispatcher
        rootDir = testRootDir
        storeFactory = testStoreFactory
        consentProvider = { false }
        frameUploader = null
        onRevoke = null
        secretsProvider = { emptyList() }
        startConsumer()
    }

    private const val QUEUE_CAPACITY = 64
    private const val DATASET_DIR = "datasets"
}
