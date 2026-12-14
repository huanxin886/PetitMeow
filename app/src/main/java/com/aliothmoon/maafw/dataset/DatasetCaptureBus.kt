package com.aliothmoon.maafw.dataset

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.runner.PetitShot
import com.aliothmoon.maafw.runner.isPetitShotLine
import com.aliothmoon.maafw.runner.parsePetitShotLine
import java.io.File
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import timber.log.Timber

/**
 * 运行期 6 类脱敏截图采集与轮末压缩打包上传的进程级协调总线。
 *
 * 与遥测二级优化开关严格联动：
 * - 默认关闭（[consentProvider] 返回 `false`），未同时同意主遥测与二级开关时绝不截帧、不落盘、不上传；
 * - 采样走有界单消费者队列（容量 64），避免高频事件反压执行链；
 * - 轮末在后台 IO 线程自动压缩打包为单轮 ZIP（含脱敏 `manifest.json`，0 UID/Token/IP）并有界重试上传；
 * - 用户关闭或撤回授权时，[revokeAndClearQueue] 立即停采、取消在途打包/上传协程并清空待传队列。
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
    private val activeUploadJob = AtomicReference<Job?>(null)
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

    /** 由 [com.aliothmoon.maafw.telemetry.TelemetryController] 注册：把单轮脱敏 ZIP 交给受控遥测通道 */
    @Volatile
    var uploader: (suspend (DatasetCaptureStore.RuntimeCaptureZipBundle) -> Boolean)? = null

    /** 动态密钥快照，用于采集元信息 JSON 脱敏 */
    @Volatile
    var secretsProvider: suspend () -> Collection<String> = { emptyList() }

    /** 生产环境使用默认工厂；单测可覆写以注入无 Android Bitmap 依赖的测试 store */
    @Volatile
    internal var storeFactory: (File) -> DatasetCaptureStore = { dir -> DatasetCaptureStore(dir) }

    @Volatile
    internal var maxUploadAttempts: Int = DEFAULT_MAX_UPLOAD_ATTEMPTS

    @Volatile
    internal var retryBackoffMs: Long = DEFAULT_RETRY_BACKOFF_MS

    init {
        startConsumer()
    }

    private fun startConsumer() {
        consumerJob?.cancel()
        val channel = queue
        consumerJob = scope.launch {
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
        val file = runCatching {
            cmd.session.store.capture(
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
        }
        // 截帧过程中若刚好被撤回，立刻清掉刚刚落盘的文件，杜绝竞态留存
        if (file != null && !isSessionAuthorized(cmd.session)) {
            runCatching { file.delete() }
            return
        }
        if (file != null) {
            Timber.d("DatasetCapture: kept %s (%s)", file.name, cmd.shot.event)
        }
    }

    private fun handleEnd(cmd: Command.End) {
        if (!isSessionAuthorized(cmd.session)) return
        val sink = uploader ?: return
        val job = scope.launch(ioDispatcher) {
            uploadRunWithBoundedRetries(cmd.session, sink)
        }
        activeUploadJob.getAndSet(job)?.cancel()
        job.invokeOnCompletion {
            activeUploadJob.compareAndSet(job, null)
        }
    }

    private suspend fun uploadRunWithBoundedRetries(
        ended: Session,
        sink: suspend (DatasetCaptureStore.RuntimeCaptureZipBundle) -> Boolean,
    ) {
        if (!isSessionAuthorized(ended)) return
        if (ended.store.isUploadSettled(ended.runId)) return

        val dynamicSecrets = runCatching { secretsProvider() }.getOrDefault(emptyList())
        if (!isSessionAuthorized(ended)) return

        val bundle = runCatching {
            ended.store.packRunToZip(
                runId = ended.runId,
                dynamicSecrets = dynamicSecrets,
                ioDispatcher = ioDispatcher,
            )
        }.getOrElse {
            if (it is CancellationException) throw it
            Timber.w(it, "DatasetCapture: packRunToZip failed for %s", ended.runId)
            return
        } ?: return

        val attempts = maxUploadAttempts.coerceAtLeast(1)
        var uploaded = false
        for (attempt in 1..attempts) {
            if (!isSessionAuthorized(ended)) return
            val ok = try {
                sink(bundle)
            } catch (ce: CancellationException) {
                throw ce
            } catch (t: Throwable) {
                Timber.w(t, "DatasetCapture: upload attempt %d/%d failed (%s)", attempt, attempts, ended.runId)
                false
            }
            if (ok) {
                uploaded = true
                break
            }
            if (attempt < attempts && retryBackoffMs > 0L) {
                delay(retryBackoffMs)
            }
        }

        if (!isSessionAuthorized(ended)) return
        if (uploaded) {
            ended.store.markExported(ended.runId)
            Timber.i(
                "DatasetCapture: uploaded zip %s (%d frames, %d bytes)",
                bundle.filename,
                bundle.frameCount,
                bundle.zipBytes.size,
            )
        } else {
            // 达重试上限即结算，严禁无限重试；受 128 MiB FIFO 配额约束
            ended.store.markUploadSettled(ended.runId)
            Timber.w("DatasetCapture: upload retries exhausted (%s), settled locally", ended.runId)
        }
        runCatching { ended.store.sweepQuota() }
    }

    private fun isSessionAuthorized(target: Session): Boolean =
        target.generation == generation.get() && consentProvider()
    /** Application 启动时调一次；未配置时 [begin] 直接跳过，采集静默不生效 */
    fun configure(filesDir: File) {
        rootDir = File(filesDir, DATASET_DIR).apply { mkdirs() }
    }

    /**
     * 一轮开始：仅当主遥测 + 二级优化开关均已同意时激活本轮采集会话。
     * 启动前回收已上传/导出目录、清除异常残留原图并执行 128 MiB 配额兜底。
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

    /** 一轮结束：通过单消费者队列保证已入队截帧写完后再触发 ZIP 打包与受控上传 */
    fun end() {
        val current = session ?: return
        session = null
        if (!isSessionAuthorized(current)) return
        // U04: 始终经单消费者队列排在已入队截帧之后再打包上传，避免队列满时抢跑并发读取未落盘帧
        val cmd = Command.End(current)
        if (!queue.trySend(cmd).isSuccess) {
            scope.launch { queue.send(cmd) }
        }
    }

    /**
     * 关闭或撤回二级开关 / 主遥测开关时立即调用：
     * 1) 递增代际号并清空活跃 session，后续所有截帧行立刻失效；
     * 2) 排空内存待采队列并取消在途打包/上传协程；
     * 3) 清理本机暂存原图与待传队列目录，保证撤回后零残留、零补发。
     */
    fun revokeAndClearQueue() {
        generation.incrementAndGet()
        session = null
        while (queue.tryReceive().isSuccess) {
            // drain queued commands immediately
        }
        activeUploadJob.getAndSet(null)?.cancel()
        val dir = rootDir ?: return
        runCatching { storeFactory(dir).clearAllPending() }
            .onFailure { Timber.w(it, "DatasetCapture: revoke cleanup failed") }
    }

    /** 当前轮的统计；未开始采集时返回 null */
    fun stats(): DatasetCaptureStore.CaptureStats? =
        session?.let { it.store.stats(it.runId) }

    /** 活跃上传协程是否在运行（便于单测断言撤回后立即取消） */
    internal fun hasActiveUpload(): Boolean = activeUploadJob.get()?.isActive == true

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
        testMaxUploadAttempts: Int = DEFAULT_MAX_UPLOAD_ATTEMPTS,
        testRetryBackoffMs: Long = 0L,
    ) {
        generation.incrementAndGet()
        session = null
        activeUploadJob.getAndSet(null)?.cancel()
        consumerJob?.cancel()
        queue.close()
        queue = Channel(capacity = QUEUE_CAPACITY)
        scope = testScope
        ioDispatcher = testDispatcher
        rootDir = testRootDir
        storeFactory = testStoreFactory
        maxUploadAttempts = testMaxUploadAttempts
        retryBackoffMs = testRetryBackoffMs
        consentProvider = { false }
        uploader = null
        secretsProvider = { emptyList() }
        startConsumer()
    }

    private const val QUEUE_CAPACITY = 64
    private const val DATASET_DIR = "datasets"
    private const val DEFAULT_MAX_UPLOAD_ATTEMPTS = 2
    private const val DEFAULT_RETRY_BACKOFF_MS = 2_000L
}
