package com.aliothmoon.maafw.log

import android.os.Build
import android.util.Log
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * 未捕获异常落盘
 *
 * logcat 的环形缓冲装不下从崩溃到用户来反馈之间那段时间，而崩溃现场恰恰只有一次机会。
 * 落在 `log/crash/`，跟着导出包一起交出去
 *
 */
class CrashHandler(
    private val onBeforeSystemCrash: ((Thread, Throwable) -> Unit)? = null,
    private val logDir: File = File(AppPaths.LOG_DIR, AppFiles.CRASH_DIR),
) : Thread.UncaughtExceptionHandler {
    private var previous: Thread.UncaughtExceptionHandler? = null

    fun install() {
        previous = Thread.getDefaultUncaughtExceptionHandler()
        Thread.setDefaultUncaughtExceptionHandler(this)
        pruneOld(logDir)
    }

    override fun uncaughtException(thread: Thread, throwable: Throwable) {
        // 这里已经在崩溃路径上，任何一步再抛都会把现场彻底吃掉
        runCatching { write(report(thread, throwable)) }
        // 落盘完成后再触发有界紧急停机清理，防止残留 MCP 监听端口、虚拟屏与特权进程
        runCatching { onBeforeSystemCrash?.invoke(thread, throwable) }
        previous?.uncaughtException(thread, throwable)
    }

    private fun report(thread: Thread, throwable: Throwable): String = buildString {
        append("Time     : ").append(STAMP_READABLE.format(Date())).append('\n')
        append("Thread   : ").append(thread.name).append('\n')
        append("Version  : ").append(BuildConfig.VERSION_NAME)
        append(" (").append(BuildConfig.VERSION_CODE).append(") ")
        append(BuildConfig.BUILD_TYPE).append('\n')
        append("MaaFwApp : ").append(BuildConfig.MAFW_APP_VERSION).append('\n')
        append("Framework: ")
            .append(BuildConfig.MAFW_FRAMEWORK_VERSION.ifEmpty { UNKNOWN })
            .append('\n')
        append("Build Inference: ").append(BuildConfig.MAFW_INFERENCE_BACKEND).append('\n')
        append("Device   : ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL)
            .append('\n')
        append("System   : Android ").append(Build.VERSION.RELEASE)
        append(" (API ").append(Build.VERSION.SDK_INT).append(")\n")
        append("ABI      : ").append(Build.SUPPORTED_ABIS.joinToString()).append('\n')
        append('\n')
        append(Log.getStackTraceString(throwable))
    }

    private fun write(content: String) {
        val dir = logDir.apply { mkdirs() }
        File(dir, "crash_${STAMP_FILE.format(Date())}.txt").writeText(content)
    }

    companion object {
        internal const val MAX_FILES = 10

        private val STAMP_FILE = SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US)
        private val STAMP_READABLE = SimpleDateFormat("yyyy-MM-dd HH:mm:ss.SSS", Locale.US)

        /** 保留 [logDir] 中最新的 [maxFiles] 份普通文件（含 crash 与 ANR trace），返回实际删除数量。 */
        internal fun pruneOld(logDir: File, maxFiles: Int = MAX_FILES): Int {
            val keep = maxFiles.coerceAtLeast(1)
            return runCatching {
                if (!logDir.isDirectory) return@runCatching 0
                var deleted = 0
                logDir.listFiles()
                    ?.filter { it.isFile }
                    ?.sortedWith(compareByDescending<File> { it.lastModified() }.thenByDescending { it.name })
                    ?.drop(keep)
                    ?.forEach { file ->
                        if (file.delete()) deleted++
                    }
                deleted
            }.getOrDefault(0)
        }
    }
}
