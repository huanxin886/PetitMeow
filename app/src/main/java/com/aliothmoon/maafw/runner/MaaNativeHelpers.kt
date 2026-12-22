package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.maa.MaaAgentClientLibrary
import com.aliothmoon.maafw.maa.MaaFrameworkLibrary
import com.aliothmoon.maafw.maa.MaaGlobalOption
import com.aliothmoon.maafw.maa.MaaLoggingLevel
import com.aliothmoon.maafw.remote.AgentSession
import com.sun.jna.Memory
import com.sun.jna.Pointer
import java.io.File
import java.util.concurrent.TimeUnit

/** Agent 子进程握手结果。 */
enum class AgentConnectOutcome {
    CONNECTED,
    EXITED_EARLY,
    CANCELLED,
    TIMED_OUT,
}

/**
 * 特权端（[com.aliothmoon.maafw.remote.MaaRunner]）与无障碍端（[LocalAccessibilityRunnerPort]）
 * 共享的 MaaFramework / MaaAgentClient Native 公共辅助。
 */
object MaaNativeHelpers {

    const val DEFAULT_AGENT_CONNECT_POLL_MILLIS: Long = 50L
    const val DEFAULT_MIN_HANDSHAKE_TIMEOUT_MILLIS: Long = 1_000L
    const val DEFAULT_TASKER_STOP_POLL_MILLIS: Long = 20L

    /**
     * 先轮询 [MaaAgentClientLibrary.MaaAgentClientAlive] 等 ZMQ 对端连上，再进阻塞的 `Connect` 走握手。
     *
     * 直接调 `MaaAgentClientConnect(30s)` 会导致 child 启动即退或用户取消时白等满超时；
     * `Alive` 仅为 0ms `ZMQ_POLLOUT` 探针，并在 child 提前退出时显式调用 `session.awaitExitReport()`
     * 确保崩溃 stderr 退出报告完整送达、不被 `session.close()` 截断。
     */
    fun awaitAgentConnect(
        agentLib: MaaAgentClientLibrary,
        client: Pointer,
        session: AgentSession,
        timeoutMillis: Long,
        stopRequested: () -> Boolean,
        pollMillis: Long = DEFAULT_AGENT_CONNECT_POLL_MILLIS,
    ): AgentConnectOutcome {
        val deadline = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(timeoutMillis)
        while (true) {
            if (stopRequested()) return AgentConnectOutcome.CANCELLED
            if (agentLib.MaaAgentClientAlive(client).toInt() != 0) {
                val remainingMs = TimeUnit.NANOSECONDS.toMillis(deadline - System.nanoTime())
                    .coerceAtLeast(DEFAULT_MIN_HANDSHAKE_TIMEOUT_MILLIS)
                agentLib.MaaAgentClientSetTimeout(client, remainingMs)
                return if (agentLib.MaaAgentClientConnect(client).toInt() != 0) {
                    AgentConnectOutcome.CONNECTED
                } else {
                    AgentConnectOutcome.TIMED_OUT
                }
            }
            if (!session.isAlive()) {
                // 兜住「最后一拍刚连上就退出」的极窄窗口；仍未连上则等待退出报告写完，防止 close 截断 stderr
                if (agentLib.MaaAgentClientAlive(client).toInt() != 0) continue
                session.awaitExitReport()
                return AgentConnectOutcome.EXITED_EARLY
            }
            val remainingNs = deadline - System.nanoTime()
            if (remainingNs <= 0L) return AgentConnectOutcome.TIMED_OUT
            val sleepMs = minOf(pollMillis, TimeUnit.NANOSECONDS.toMillis(remainingNs).coerceAtLeast(1L))
            try {
                Thread.sleep(sleepMs)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
                return AgentConnectOutcome.CANCELLED
            }
        }
    }

    /** 读取 MaaAgentClient 分配的 identifier；buffer 由本方法安全销毁。 */
    fun readIdentifier(
        lib: MaaFrameworkLibrary,
        agentLib: MaaAgentClientLibrary,
        client: Pointer,
    ): String? {
        val buffer = lib.MaaStringBufferCreate() ?: return null
        return try {
            if (agentLib.MaaAgentClientIdentifier(client, buffer).toInt() == 0) {
                null
            } else {
                lib.MaaStringBufferGet(buffer)?.takeIf(String::isNotEmpty)
            }
        } finally {
            lib.MaaStringBufferDestroy(buffer)
        }
    }

    /** 将指定控制器当前已编码缓存帧写入 [path]（PNG），安全释放 image buffer。 */
    fun saveCachedImage(
        lib: MaaFrameworkLibrary,
        controller: Pointer,
        path: String,
        onError: (Throwable) -> Unit = {},
    ): Boolean {
        if (path.isBlank()) return false
        val buffer = lib.MaaImageBufferCreate() ?: return false
        return try {
            if (lib.MaaControllerCachedImage(controller, buffer).toInt() == 0) return false
            if (lib.MaaImageBufferIsEmpty(buffer).toInt() != 0) return false
            val size = lib.MaaImageBufferGetEncodedSize(buffer)
            if (size <= 0L) return false
            val data = lib.MaaImageBufferGetEncoded(buffer) ?: return false
            val bytes = data.getByteArray(0, size.toInt())
            File(path).apply { parentFile?.mkdirs() }.writeBytes(bytes)
            true
        } catch (e: Throwable) {
            onError(e)
            false
        } finally {
            runCatching { lib.MaaImageBufferDestroy(buffer) }
        }
    }

    /** 统一应用 MaaFramework 进程级全局选项（LOG_DIR / STDOUT_LEVEL / 可选 DEBUG_MODE / SAVE_ON_ERROR）。 */
    fun applyGlobalOptions(
        lib: MaaFrameworkLibrary,
        logDir: String,
        debug: Boolean,
        saveOnError: Boolean,
        applyDebugModeFlag: Boolean = false,
        onLogDirFailed: (String) -> Unit = {},
    ) {
        if (!setStringOption(lib, MaaGlobalOption.LOG_DIR, logDir)) {
            onLogDirFailed(logDir)
        }
        setIntOption(
            lib,
            MaaGlobalOption.STDOUT_LEVEL,
            if (debug) MaaLoggingLevel.INFO else MaaLoggingLevel.ERROR,
        )
        if (applyDebugModeFlag) {
            setBoolOption(lib, MaaGlobalOption.DEBUG_MODE, debug)
        }
        setBoolOption(lib, MaaGlobalOption.SAVE_ON_ERROR, saveOnError)
    }

    fun setStringOption(lib: MaaFrameworkLibrary, key: Int, value: String): Boolean {
        val bytes = value.toByteArray(Charsets.UTF_8)
        // MaaFramework 按 val_size 截取，不看结尾 NUL；JNA Memory 不能申请 0 字节
        val memory = Memory(bytes.size.coerceAtLeast(1).toLong())
        if (bytes.isNotEmpty()) {
            memory.write(0, bytes, 0, bytes.size)
        }
        return lib.MaaGlobalSetOption(key, memory, bytes.size.toLong()).toInt() != 0
    }

    fun setIntOption(lib: MaaFrameworkLibrary, key: Int, value: Int): Boolean {
        val memory = Memory(Int.SIZE_BYTES.toLong())
        memory.setInt(0, value)
        return lib.MaaGlobalSetOption(key, memory, Int.SIZE_BYTES.toLong()).toInt() != 0
    }

    fun setBoolOption(lib: MaaFrameworkLibrary, key: Int, value: Boolean): Boolean {
        val memory = Memory(1L)
        memory.setByte(0, if (value) 1 else 0)
        return lib.MaaGlobalSetOption(key, memory, 1L).toInt() != 0
    }

    /** 等待处于 stopping 状态的 Tasker 完全退出，避免后续 PostTask 或析构踩到未结束任务。 */
    fun awaitTaskerStopped(
        lib: MaaFrameworkLibrary,
        handle: Pointer,
        pollMillis: Long = DEFAULT_TASKER_STOP_POLL_MILLIS,
        onWaiting: () -> Unit = {},
        onStopped: (elapsedMs: Long) -> Unit = {},
    ) {
        if (lib.MaaTaskerStopping(handle).toInt() == 0) return
        val since = System.currentTimeMillis()
        onWaiting()
        while (lib.MaaTaskerStopping(handle).toInt() != 0) {
            try {
                Thread.sleep(pollMillis)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
                break
            }
        }
        onStopped(System.currentTimeMillis() - since)
    }
}
