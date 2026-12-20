package com.aliothmoon.maafw.maa

import android.content.Context
import com.sun.jna.Callback
import com.sun.jna.Library
import com.sun.jna.Native
import com.sun.jna.Pointer
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import java.util.concurrent.atomic.AtomicBoolean

/**
 * 进程内直连版 Petit C++ Agent（libpetit_agent_inproc.so）JNA 绑定。
 *
 * 通过 `MaaResourceRegisterCustomAction` 直接把 32 个自定义 Action 注册到当前进程的
 * `MaaResource*` 上，完全绕开 `MaaAgentClientCreateTcp`（127.0.0.1 ZeroMQ 回环），
 * 在 Shizuku / Root / 无障碍三种后端下实现零 TCP 回环、零跨进程帧序列化。
 */
internal interface PetitInProcAgentLibrary : Library {
    fun interface PetitAgentLogCallback : Callback {
        fun invoke(line: String?, fromStderr: Int, userData: Pointer?)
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

    fun petit_agent_inproc_action_count(): Int

    fun petit_agent_inproc_set_audio_active(active: Int)

    fun petit_agent_inproc_feed_audio_pcm16(samples: ShortArray, sampleCount: Int, sampleRateHz: Int)
}

internal object PetitInProcAgentLoader {
    @Volatile
    var loadError: Throwable? = null
        private set

    val library: PetitInProcAgentLibrary? by lazy {
        runCatching {
            Native.load("petit_agent_inproc", PetitInProcAgentLibrary::class.java)
        }.onFailure { err ->
            loadError = err
        }.getOrNull()
    }
}

/**
 * 管理单个进程内 Agent 注册会话的生命周期与回调强引用。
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
    private val audioCapture: FishingAudioCapture? = null,
) : AutoCloseable {

    private val closed = AtomicBoolean(false)

    fun isAlive(): Boolean = !closed.get() && handle != null

    fun requestStop() {
        val h = handle
        if (!closed.get() && h != null) {
            runCatching { lib.petit_agent_inproc_request_stop(h) }
        }
    }

    fun resetStop() {
        val h = handle
        if (!closed.get() && h != null) {
            runCatching { lib.petit_agent_inproc_reset_stop(h) }
        }
    }

    override fun close() {
        if (!closed.compareAndSet(false, true)) return
        runCatching { audioCapture?.close() }
        val h = handle
        handle = null
        if (h != null) {
            runCatching { lib.petit_agent_inproc_unregister(h) }
        }
    }

    companion object {
        const val PETIT_AGENT_BASENAME = "libpetit_agent.so"
        const val INPROC_EXECUTABLE_TAG = "inproc:libpetit_agent_inproc.so"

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
            val audioCapture = runCatching {
                FishingAudioCapture(
                    lib = lib,
                    appContext = context,
                    targetPackage = targetPackage,
                ).also { it.start() }
            }.getOrNull()
            return PetitInProcAgentSession(
                executable = INPROC_EXECUTABLE_TAG,
                lib = lib,
                handle = handle,
                logCallbackRef = callback,
                audioCapture = audioCapture,
            )
        }
    }
}
