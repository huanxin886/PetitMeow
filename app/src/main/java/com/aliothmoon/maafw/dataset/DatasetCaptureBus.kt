package com.aliothmoon.maafw.dataset

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.runner.PetitShot
import com.aliothmoon.maafw.runner.isPetitShotLine
import com.aliothmoon.maafw.runner.parsePetitShotLine
import java.io.File
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.launch
import timber.log.Timber

/**
 * agent 采集请求的进程级入口
 *
 * 之所以是进程单例而不是注入对象：`@@PETIT:SHOT@@` 行的消费点在 [com.aliothmoon.maafw.runner.RunLogComposer]，
 * 那一层按分层拿不到 Context / Repository；`@@PETIT:METRIC@@` 走 [com.aliothmoon.maafw.runner.LiveRunMetricsBus]
 * 也是同一个理由。
 *
 * 采样走单消费者队列而不是每条一个新协程：鱼影一类事件会连续命中，逐条 launch 会在节流生效前
 * 先创建上千个协程；队列满了直接丢——采集是旁路，绝不能反压执行链。
 */
object DatasetCaptureBus {
    private data class Session(
        val runId: String,
        val store: DatasetCaptureStore,
        val saveCurrentFrame: suspend (String) -> Boolean,
    )

    private data class Job(val session: Session, val shot: PetitShot)

    private val scope = CoroutineScope(SupervisorJob() + MaaDispatchers.IO)
    private val queue = Channel<Job>(capacity = QUEUE_CAPACITY)

    @Volatile
    private var session: Session? = null

    @Volatile
    private var rootDir: File? = null

    /** 由 [com.aliothmoon.maafw.telemetry.TelemetryController] 注册：把一批压缩样本交给遥测通道，仅真实上报成功时返回 true */
    @Volatile
    var uploader: (suspend (String, List<DatasetCaptureStore.UploadSample>) -> Boolean)? = null

    init {
        scope.launch {
            for (job in queue) {
                val file = runCatching {
                    job.session.store.capture(
                        runId = job.session.runId,
                        shot = job.shot,
                        saveCurrentFrame = job.session.saveCurrentFrame,
                    )
                }.getOrElse {
                    Timber.w(it, "DatasetCapture: capture failed")
                    null
                }
                if (file != null) {
                    Timber.d("DatasetCapture: kept %s", file.name)
                }
            }
        }
    }

    /** Application 启动时调一次；未配置时 [begin] 直接跳过，采集静默不生效 */
    fun configure(filesDir: File) {
        rootDir = File(filesDir, DATASET_DIR).apply { mkdirs() }
    }

    /**
     * 一轮开始：先清掉上一轮**已导出**的残留（用户拿走了就不再占盘），再做容量兜底
     *
     * 未导出的数据一律保留——用户还没拿走的东西不能替他删。
     */
    fun begin(runId: String, saveCurrentFrame: suspend (String) -> Boolean) {
        val dir = rootDir ?: return
        val store = DatasetCaptureStore(dir)
        runCatching { store.cleanupExported() }
            .onSuccess { if (it > 0) Timber.i("DatasetCapture: cleaned %d exported dirs", it) }
        runCatching { store.sweepQuota() }
        store.resetRun(runId)
        session = Session(runId, store, saveCurrentFrame)
    }

    fun end() {
        val current = session ?: return
        session = null
        val sink = uploader ?: return
        // 上传在独立协程：finalize 要等收尾钩子落完，不能被网络拖住
        scope.launch {
            val samples = runCatching { current.store.collectForUpload(current.runId) }
                .getOrElse {
                    Timber.w(it, "DatasetCapture: collect for upload failed")
                    return@launch
                }
            if (samples.isEmpty()) return@launch
            runCatching { sink(current.runId, samples) }
                .onSuccess { uploaded ->
                    // 仅遥测实际开启且全部批次发送成功时才打 .exported，避免离线采集态下一轮误删本地样本
                    if (uploaded) {
                        current.store.markExported(current.runId)
                        Timber.i("DatasetCapture: uploaded %d samples (%s)", samples.size, current.runId)
                    }
                }
                .onFailure { Timber.w(it, "DatasetCapture: upload failed") }
        }
    }

    /** 当前轮的统计；未开始采集时返回 null */
    fun stats(): DatasetCaptureStore.CaptureStats? =
        session?.let { it.store.stats(it.runId) }

    /**
     * 在 agent stdout 回调里同步调用
     *
     * @return true 表示这行是采集协议，调用方不要再当普通日志渲染
     */
    fun onShotLine(line: String): Boolean {
        if (!isPetitShotLine(line)) return false
        val current = session ?: return true
        val shot = parsePetitShotLine(line) ?: return true
        queue.trySend(Job(current, shot))
        return true
    }

    private const val QUEUE_CAPACITY = 64
    private const val DATASET_DIR = "datasets"
}
