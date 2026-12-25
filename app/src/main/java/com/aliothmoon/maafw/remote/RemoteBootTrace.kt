package com.aliothmoon.maafw.remote

import android.os.Build
import android.os.Environment
import android.os.Process
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.third.Ln
import java.io.File

/**
 * 服务进程启动诊断 trace（Shizuku / Root 用户服务进程侧）。
 *
 * 卡死发生在 [RemoteServiceImpl] 构造阶段（init 块里同步加载 libMaaCore.so），早于 setup(userDir)，
 * 此时进程既没有 Context 也拿不到 App 传来的外部路径。FakeContext.getExternalFilesDir() 解析的是
 * com.android.shell 的目录而非本应用，不可用
 *
 * 因此这里用 Environment.getExternalStorageDirectory() + BuildConfig.APPLICATION_ID 自行推导出与
 * App 侧 getExternalFilesDir(null) 相同的路径：
 *   /storage/emulated/0/Android/data/{pkg}/files/debug/service_boot_debug.log
 * shell uid 对该目录可写（LogcatCaptureServiceImpl 已实测写 {userDir}/debug/...），文件与
 * root_launch_debug.log 同目录、可被 App 直接读取，无需 /data/local/tmp、无需跨进程拷贝
 *
 * 全程 runCatching 兜底：推导/写入失败也不影响主流程（App 侧 service_bind_debug.log + logcat 仍可定位）
 */
object RemoteBootTrace {

    private const val FILE_NAME = "service_boot_debug.log"
    internal const val MAX_BYTES = 256 * 1024L

    private val lock = Any()

    @Volatile
    private var headerWritten = false

    @Volatile
    private var traceFileOverride: File? = null

    @Volatile
    private var maxBytesLimit: Long = MAX_BYTES

    @Volatile
    private var cachedDefaultTraceFile: File? = null

    /**
     * 仅在外部存储根路径有效时构造默认落盘文件；JVM 单测环境下
     * `Environment.getExternalStorageDirectory()` 返回 `null`，必须返回 `null` 短路落盘，
     * 避免 `File(null, relativePath)` 退化为当前工作目录下的相对路径造成仓库污染。
     */
    internal fun resolveDefaultTraceFile(externalStorageDir: File?): File? {
        val root = externalStorageDir?.takeIf { it.path.isNotBlank() } ?: return null
        return File(
            root,
            "Android/data/${BuildConfig.APPLICATION_ID}/files/${AppFiles.DEBUG_DIR}/$FILE_NAME"
        )
    }

    private fun activeTraceFile(): File? {
        traceFileOverride?.let { return it }
        cachedDefaultTraceFile?.let { return it }
        val resolved = resolveDefaultTraceFile(
            runCatching { Environment.getExternalStorageDirectory() }.getOrNull(),
        )
        if (resolved != null) {
            cachedDefaultTraceFile = resolved
        }
        return resolved
    }

    internal fun configureForTest(traceFile: File?, maxBytes: Long = MAX_BYTES) {
        synchronized(lock) {
            traceFileOverride = traceFile
            maxBytesLimit = maxBytes.coerceAtLeast(1L)
            headerWritten = false
        }
    }

    fun mark(stage: String, msg: String = "") {
        synchronized(lock) {
            runCatching {
                val file = activeTraceFile() ?: return@runCatching
                rotateIfNeededLocked(file)
                if (!headerWritten) {
                    file.parentFile?.mkdirs()
                    file.appendText(buildBootHeader())
                    headerWritten = true
                }
                val line = if (msg.isEmpty()) {
                    "${System.currentTimeMillis()}  $stage\n"
                } else {
                    "${System.currentTimeMillis()}  $stage  $msg\n"
                }
                file.appendText(line)
            }
        }
        // 同时进 logcat / root 的 stderr 日志（Ln 写 FileDescriptor.out/err）。
        runCatching { Ln.i("[BOOT] $stage${if (msg.isEmpty()) "" else " $msg"}") }
    }

    /** 超限轮转到 `.1` 备份，保留上一轮现场而不整文件抹空；仅在轮转成功时重置文件头标记 */
    private fun rotateIfNeededLocked(file: File) {
        if (!file.exists() || file.length() <= maxBytesLimit) return
        val backup = File(file.parentFile, "${file.name}.1")
        if (backup.exists()) backup.delete()
        val rotated = file.renameTo(backup) || runCatching {
            file.copyTo(backup, overwrite = true)
            file.delete()
        }.getOrDefault(false)
        if (rotated) {
            headerWritten = false
        }
    }

    private fun buildBootHeader(): String {
        val pid = runCatching { Process.myPid() }.getOrDefault(-1)
        val manufacturer = runCatching { Build.MANUFACTURER }.getOrNull().orEmpty().ifBlank { "unknown" }
        val model = runCatching { Build.MODEL }.getOrNull().orEmpty().ifBlank { "unknown" }
        val api = runCatching { Build.VERSION.SDK_INT }.getOrDefault(-1)
        val abis = runCatching { Build.SUPPORTED_ABIS?.joinToString(",") }.getOrNull().orEmpty()
        return "==== service boot pid=$pid $manufacturer $model api=$api abi=$abis t=${System.currentTimeMillis()} ====\n"
    }
}
