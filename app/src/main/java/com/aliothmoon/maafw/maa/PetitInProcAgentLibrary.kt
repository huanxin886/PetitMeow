package com.aliothmoon.maafw.maa

import android.content.Context
import com.aliothmoon.maafw.BuildConfig
import com.sun.jna.Callback
import com.sun.jna.Library
import com.sun.jna.Native
import com.sun.jna.Pointer
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
import java.io.File
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.locks.ReentrantReadWriteLock
import kotlin.concurrent.read
import kotlin.concurrent.write

/**
 * 进程内直连版 Petit C++ Agent（libpetit_agent_inproc.so）JNA 绑定。
 *
 * 通过 `MaaResourceRegisterCustomAction` 直接把自定义 Action 注册到当前进程的
 * `MaaResource*` 上，完全绕开 `MaaAgentClientCreateTcp`（127.0.0.1 ZeroMQ 回环），
 * 在 Shizuku / Root / 无障碍三种后端下实现零 TCP 回环、零跨进程帧序列化。
 */
internal interface PetitInProcAgentLibrary : Library {
    fun interface PetitAgentLogCallback : Callback {
        fun invoke(line: String?, fromStderr: Int, userData: Pointer?)
    }

    fun interface PetitAgentAudioDemandCallback : Callback {
        fun invoke(demanded: Int, userData: Pointer?)
    }

    fun petit_agent_inproc_register(
        maaResource: Pointer,
        workingDir: String,
        envJson: String?,
        logCb: PetitAgentLogCallback?,
        userData: Pointer?,
    ): Pointer?

    fun petit_agent_inproc_unregister(handle: Pointer)

    fun petit_agent_inproc_request_stop(handle: Pointer)

    fun petit_agent_inproc_reset_stop(handle: Pointer)

    fun petit_agent_inproc_update_run_env(handle: Pointer, envJson: String?)

    fun petit_agent_inproc_action_count(): Int

    fun petit_agent_inproc_set_audio_active(active: Int)

    fun petit_agent_inproc_feed_audio_pcm16(samples: ShortArray, sampleCount: Int, sampleRateHz: Int)

    fun petit_agent_inproc_set_audio_demand_callback(
        cb: PetitAgentAudioDemandCallback?,
        userData: Pointer?,
    )

    fun petit_agent_inproc_disarm_knock_audio()

    fun petit_agent_inproc_is_knock_audio_armed(): Int
}

internal data class ResolvedInProcLibrary(
    val lib: PetitInProcAgentLibrary,
    val sourceTag: String,
    val executableLabel: String,
)

internal object PetitInProcAgentLoader {
    private const val HOT_DIR_PATH = "/data/local/tmp/petit_hot"
    private const val HOT_MANIFEST_NAME = "manifest.txt"
    private val HOT_SO_FILENAME_REGEX = Regex("^[A-Za-z0-9._-]+\\.so$")
    private const val MIN_HOT_SO_BYTES = 64L * 1024L

    @Volatile
    var loadError: Throwable? = null
        private set

    private val lock = Any()
    @Volatile
    private var cachedHotTag: String? = null
    @Volatile
    private var cachedHotLib: PetitInProcAgentLibrary? = null

    val library: PetitInProcAgentLibrary? by lazy {
        runCatching {
            Native.load("petit_agent_inproc", PetitInProcAgentLibrary::class.java)
        }.onFailure { err ->
            loadError = err
        }.getOrNull()
    }

    /**
     * 解析本轮运行使用的进程内 Agent 库：
     * - Release 变体（`BuildConfig.DEBUG == false`）严格仅返回 APK 内置库，零磁盘访问、零热载暴露面；
     * - Debug 变体若检测到 `/data/local/tmp/petit_hot/manifest.txt` 指向有效无 SONAME 版本化 `.so`，
     *   自动按文件指纹热加载新版 `.so`，免重打 APK 与免重启游戏；加载失败时无缝回退内置库。
     */
    fun resolveForRun(): ResolvedInProcLibrary? {
        if (BuildConfig.DEBUG) {
            tryResolveDebugHotLibrary()?.let { return it }
        }
        val builtIn = library ?: return null
        return ResolvedInProcLibrary(
            lib = builtIn,
            sourceTag = "builtin",
            executableLabel = PetitInProcAgentSession.INPROC_EXECUTABLE_TAG,
        )
    }

    private fun tryResolveDebugHotLibrary(): ResolvedInProcLibrary? {
        val manifest = File(HOT_DIR_PATH, HOT_MANIFEST_NAME)
        if (!manifest.isFile || !manifest.canRead()) return null
        val entryName = runCatching {
            manifest.readLines()
                .asSequence()
                .map { it.trim() }
                .firstOrNull { it.isNotEmpty() && !it.startsWith("#") }
        }.getOrNull() ?: return null
        if (!HOT_SO_FILENAME_REGEX.matches(entryName)) return null
        val soFile = File(HOT_DIR_PATH, entryName)
        if (!soFile.isFile || !soFile.canRead() || soFile.length() < MIN_HOT_SO_BYTES) return null

        val tag = "hot:${soFile.name}:${soFile.length()}:${soFile.lastModified()}"
        val label = "inproc:hot:${soFile.name}"
        synchronized(lock) {
            if (cachedHotTag == tag && cachedHotLib != null) {
                return ResolvedInProcLibrary(cachedHotLib!!, tag, label)
            }
            // 确保 C++ 运行时共享库已在进程命名空间就绪，避免首次先载入热补丁 .so 时找不到 libc++_shared.so
            runCatching { System.loadLibrary("c++_shared") }
            val loaded = runCatching {
                Native.load(soFile.absolutePath, PetitInProcAgentLibrary::class.java)
            }.onFailure { err ->
                loadError = err
            }.getOrNull() ?: return null
            cachedHotTag = tag
            cachedHotLib = loaded
            return ResolvedInProcLibrary(loaded, tag, label)
        }
    }
}

/** 音频采集启停受控句柄（供真实 [FishingAudioCapture] 与纯 JVM 单测桩共用）。 */
internal interface AudioCaptureController : AutoCloseable {
    fun start(): Boolean
    fun stop()
    override fun close() = stop()
}

private class FishingAudioCaptureController(
    private val capture: FishingAudioCapture,
) : AudioCaptureController {
    override fun start(): Boolean = capture.start()
    override fun stop() = capture.stop()
    override fun close() = capture.close()
}

/**
 * 管理单个进程内 Agent 注册会话的生命周期与回调强引用。
 *
 * 音频采集采用严格按需启停：
 * - [register] 阶段绝不无条件启动 48kHz [AudioRecord]（非钓鱼任务与空闲 TTL 期间零录音唤醒）；
 * - 仅当任务调度器调用 [setTaskAudioDemand] 标记当前任务需要音频，或 C++ `ActionAudioDemandScope`
 *   通过 [PetitInProcAgentLibrary.PetitAgentAudioDemandCallback] 通知进入音频动作时才启动录音，
 *   退出后立即停止并解除 C++ `AudioKnockGate` 上膛态。
 *
 * 必须在 `MaaResourceDestroy(resource)` 之前调用 [close]，且在 [MaaTaskerDestroy] 之后调用，
 * 确保注销时无正在执行的 Action 回调且 `MaaResource*` 仍有效。
 */
internal class PetitInProcAgentSession private constructor(
    val executable: String,
    private val lib: PetitInProcAgentLibrary,
    private var handle: Pointer?,
    @Suppress("unused")
    private val logCallbackRef: PetitInProcAgentLibrary.PetitAgentLogCallback,
    private val audioCaptureFactory: () -> AudioCaptureController?,
    private val runAudioToggleAsync: ((() -> Unit) -> Unit)? = null,
) : AutoCloseable {

    private val closed = AtomicBoolean(false)
    /** 保护原生 session 句柄：读锁包住并发 stop/reset/env 刷新，写锁包住 close 置空与 unregister，彻底消除 TOCTOU UAF。 */
    private val handleLock = ReentrantReadWriteLock()
    @Volatile
    private var updateRunEnvSupported = true
    private val audioLock = Any()
    private var taskAudioDemanded = false
    private var nativeAudioDemanded = false
    private var audioActive = false
    private var audioController: AudioCaptureController? = null
    private var audioToggleExecutor: ExecutorService? = null

    @Suppress("unused")
    private var audioDemandCallbackRef: PetitInProcAgentLibrary.PetitAgentAudioDemandCallback? = null

    private fun attachAudioDemandCallback() {
        val cb = PetitInProcAgentLibrary.PetitAgentAudioDemandCallback { demanded, _ ->
            // C++ 动作线程内绝不阻塞等待 AudioManager Binder，转异步单线程串行启停
            val want = demanded != 0
            dispatchAudioToggle {
                setNativeAudioDemand(want)
            }
        }
        audioDemandCallbackRef = cb
        runCatching { lib.petit_agent_inproc_set_audio_demand_callback(cb, null) }
    }

    private fun dispatchAudioToggle(action: () -> Unit) {
        val customDispatcher = runAudioToggleAsync
        if (customDispatcher != null) {
            customDispatcher(action)
            return
        }
        val executor = synchronized(audioLock) {
            if (closed.get()) return
            audioToggleExecutor ?: Executors.newSingleThreadExecutor { r ->
                Thread(r, "PetitAudioDemand").apply { isDaemon = true }
            }.also { audioToggleExecutor = it }
        }
        runCatching { executor.execute(action) }
    }

    fun isAlive(): Boolean = handleLock.read { !closed.get() && handle != null }

    internal fun isAudioCaptureActiveForTest(): Boolean = synchronized(audioLock) { audioActive }

    /** 由任务执行器在音频任务起止时同步声明/撤销音频采集需求。 */
    fun setTaskAudioDemand(needed: Boolean) {
        synchronized(audioLock) {
            if (closed.get()) return
            taskAudioDemanded = needed
            reconcileAudioLocked()
        }
    }

    private fun setNativeAudioDemand(needed: Boolean) {
        synchronized(audioLock) {
            if (closed.get()) return
            nativeAudioDemanded = needed
            reconcileAudioLocked()
        }
    }

    private fun reconcileAudioLocked() {
        val shouldRun = !closed.get() && (taskAudioDemanded || nativeAudioDemanded)
        if (shouldRun == audioActive) return
        if (shouldRun) {
            val ctrl = audioController ?: runCatching { audioCaptureFactory() }.getOrNull()?.also {
                audioController = it
            }
            audioActive = ctrl != null && runCatching { ctrl.start() }.getOrDefault(false)
        } else {
            audioActive = false
            runCatching { audioController?.stop() }
            runCatching { lib.petit_agent_inproc_disarm_knock_audio() }
        }
    }

    fun requestStop() {
        handleLock.read {
            val h = handle
            if (!closed.get() && h != null) {
                runCatching { lib.petit_agent_inproc_request_stop(h) }
            }
        }
    }

    fun resetStop() {
        handleLock.read {
            val h = handle
            if (!closed.get() && h != null) {
                runCatching { lib.petit_agent_inproc_reset_stop(h) }
            }
        }
    }

    /**
     * 热复用存活进程内会话时轻量刷新每轮必变的追踪环境变量（`PETIT_RUN_ID` / `PETIT_TRACE_ID` / `PETIT_SPAN_ID`）。
     * 若宿主仍挂载旧版 `libpetit_agent_inproc.so` 未导出该符号，捕获 [UnsatisfiedLinkError] 后静默降级绝不崩溃。
     */
    fun updateRunEnv(runEnv: Map<String, String>) {
        if (!updateRunEnvSupported) return
        val envJson = encodeEnvJson(runEnv)
        handleLock.read {
            val h = handle
            if (!closed.get() && h != null) {
                try {
                    lib.petit_agent_inproc_update_run_env(h, envJson)
                } catch (_: UnsatisfiedLinkError) {
                    updateRunEnvSupported = false
                } catch (_: Throwable) {
                    // 非致命：保持热复用路径畅通，C++ 侧仍会从 active_task.json 读取最新 execution_id
                }
            }
        }
    }

    override fun close() {
        if (!closed.compareAndSet(false, true)) return
        runCatching { lib.petit_agent_inproc_set_audio_demand_callback(null, null) }
        audioDemandCallbackRef = null
        val (ctrl, exec) = synchronized(audioLock) {
            taskAudioDemanded = false
            nativeAudioDemanded = false
            audioActive = false
            val c = audioController
            audioController = null
            val e = audioToggleExecutor
            audioToggleExecutor = null
            c to e
        }
        runCatching { exec?.shutdownNow() }
        runCatching { ctrl?.close() }
        runCatching { lib.petit_agent_inproc_disarm_knock_audio() }
        handleLock.write {
            val h = handle
            handle = null
            if (h != null) {
                runCatching { lib.petit_agent_inproc_unregister(h) }
            }
        }
    }

    companion object {
        const val PETIT_AGENT_BASENAME = "libpetit_agent.so"
        const val INPROC_EXECUTABLE_TAG = "inproc:libpetit_agent_inproc.so"

        private val FISHING_AUDIO_ACTIONS = setOf(
            "PetitFixedFishing",
            "PetitCoastalFishing",
            "PetitRiverFishing",
            "PetitInlandLakeFishing",
            "PetitSixPondFishing",
            "PetitBazaarBridgeFishing",
            "PetitAutoReel",
        )

        private val RHYTHM_AUDIO_ACTIONS = setOf(
            "PetitAutoRhythm",
            "PetitRhythmChallenge",
        )

        private const val ASSIST_AUDIO_ACTION = "PetitExplorationAssist"

        /**
         * 判断指定任务是否可能消费游戏音频（钓鱼碰钩/咬钩声、节拍挑战音轨或探索辅助自动收杆/节拍）。
         * 非音频任务（砍树、种花、烹饪、进游、卖鱼等）一律返回 false，确保零 AudioRecord 唤醒。
         */
        fun isAudioTask(
            taskName: String,
            entry: String,
            pipelineOverrides: List<JsonObject> = emptyList(),
        ): Boolean {
            val action = when {
                entry in FISHING_AUDIO_ACTIONS || entry in RHYTHM_AUDIO_ACTIONS || entry == ASSIST_AUDIO_ACTION -> entry
                taskName in FISHING_AUDIO_ACTIONS || taskName in RHYTHM_AUDIO_ACTIONS || taskName == ASSIST_AUDIO_ACTION -> taskName
                else -> return false
            }
            if (pipelineOverrides.isEmpty()) return true

            var useKnockAudio: Boolean? = null
            var autoReelUseKnockAudio: Boolean? = null
            var enableAutoReel: Boolean? = null
            var enableRhythm: Boolean? = null
            var enableRhythmAudio: Boolean? = null

            for (root in pipelineOverrides) {
                val paramObj = findActionCustomParam(root, action) ?: continue
                paramObj["use_knock_audio"]?.jsonPrimitive?.booleanOrNull?.let { useKnockAudio = it }
                paramObj["auto_reel_use_knock_audio"]?.jsonPrimitive?.booleanOrNull?.let { autoReelUseKnockAudio = it }
                paramObj["enable_auto_reel"]?.jsonPrimitive?.booleanOrNull?.let { enableAutoReel = it }
                paramObj["enable_rhythm"]?.jsonPrimitive?.booleanOrNull?.let { enableRhythm = it }
                paramObj["enable_rhythm_audio"]?.jsonPrimitive?.booleanOrNull?.let { enableRhythmAudio = it }
            }

            return when {
                action in FISHING_AUDIO_ACTIONS -> useKnockAudio ?: true
                action in RHYTHM_AUDIO_ACTIONS -> enableRhythmAudio ?: true
                action == ASSIST_AUDIO_ACTION -> {
                    // 对齐 C++ ExplorationAssistConfig 默认值：enable_auto_reel / enable_rhythm 默认均为 true
                    val reelOn = enableAutoReel ?: true
                    val reelAudio = autoReelUseKnockAudio ?: useKnockAudio ?: true
                    val rhythmOn = enableRhythm ?: true
                    val rhythmAudio = enableRhythmAudio ?: true
                    (reelOn && reelAudio) || (rhythmOn && rhythmAudio)
                }
                else -> false
            }
        }

        private fun findActionCustomParam(root: JsonObject, action: String): JsonObject? {
            val node = root[action] as? JsonObject ?: return null
            return node["custom_action_param"] as? JsonObject
        }

        /**
         * 仅当 PI 声明的 agent 为内置 Petit C++ Agent（无 `--probe` 等 CLI 参数）时才走进程内直连；
         * 第三方外部脚本/解释器 agent 保持走 `MaaAgentClient` 子进程路径。
         */
        fun isPetitAgentExecutable(childExec: String, childArgs: List<String>): Boolean {
            if (childArgs.isNotEmpty()) return false
            val trimmed = childExec.trim()
            if (trimmed.isEmpty()) return false
            val baseName = trimmed.substringAfterLast('/').substringAfterLast('\\')
            return baseName == PETIT_AGENT_BASENAME || baseName == "petit_agent"
        }

        fun encodeEnvJson(piEnv: Map<String, String>): String = buildJsonObject {
            for ((k, v) in piEnv) {
                put(k, v)
            }
        }.toString()

        fun register(
            lib: PetitInProcAgentLibrary,
            resource: Pointer,
            workingDir: String,
            piEnv: Map<String, String>,
            onOutputLine: (line: String, fromStderr: Boolean) -> Unit,
            context: Context? = null,
            targetPackage: String? = null,
            audioCaptureFactory: (() -> AudioCaptureController?)? = null,
            runAudioToggleAsync: ((() -> Unit) -> Unit)? = null,
            executableLabel: String = INPROC_EXECUTABLE_TAG,
        ): PetitInProcAgentSession? {
            val callback = PetitInProcAgentLibrary.PetitAgentLogCallback { line, fromStderr, _ ->
                if (!line.isNullOrEmpty()) {
                    runCatching { onOutputLine(line, fromStderr != 0) }
                }
            }
            val envJson = encodeEnvJson(piEnv)
            val handle = runCatching {
                lib.petit_agent_inproc_register(resource, workingDir, envJson, callback, null)
            }.getOrNull() ?: return null
            val effectiveFactory: () -> AudioCaptureController? = audioCaptureFactory ?: {
                FishingAudioCaptureController(
                    FishingAudioCapture(
                        lib = lib,
                        appContext = context,
                        targetPackage = targetPackage,
                    ),
                )
            }
            return PetitInProcAgentSession(
                executable = executableLabel,
                lib = lib,
                handle = handle,
                logCallbackRef = callback,
                audioCaptureFactory = effectiveFactory,
                runAudioToggleAsync = runAudioToggleAsync,
            ).also {
                it.attachAudioDemandCallback()
            }
        }
    }
}
