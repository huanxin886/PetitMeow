package com.aliothmoon.maafw.remote.internal

import android.content.pm.IPackageManager
import android.os.IDeviceIdleController
import com.aliothmoon.maafw.third.FakeContext
import com.aliothmoon.maafw.third.Ln
import com.android.internal.app.IAppOpsService
import rikka.shizuku.SystemServiceHelper
import java.io.File
import java.util.concurrent.TimeUnit

object RemoteUtils {
    private const val TAG = "RemoteUtils"

    // 一次授权最多串行两条，两倍须小于 App 侧 15s 卡死判定
    private const val SHELL_TIMEOUT_MS = 5_000L

    val packageManager: IPackageManager by lazy {
        val binder = SystemServiceHelper.getSystemService("package")
        IPackageManager.Stub.asInterface(binder)
    }

    val appOpsService: IAppOpsService by lazy {
        val binder = SystemServiceHelper.getSystemService("appops")
        IAppOpsService.Stub.asInterface(binder)
    }

    val deviceIdleController: IDeviceIdleController by lazy {
        val binder = SystemServiceHelper.getSystemService("deviceidle")
        IDeviceIdleController.Stub.asInterface(binder)
    }

    fun getAppUid(packageName: String): Int = runCatching {
        FakeContext.get().packageManager.getApplicationInfo(packageName, 0).uid
    }.getOrElse {
        Ln.w("$TAG: getAppUid failed for $packageName: ${it.message}")
        -1
    }

    data class ShellExecResult(
        val exitCode: Int,
        val output: String,
    )

    fun shellExec(command: String, timeoutMs: Long = SHELL_TIMEOUT_MS): Int {
        val devNull = File("/dev/null")
        val process = ProcessBuilder("sh", "-c", command)
            .redirectInput(devNull)
            .redirectOutput(devNull)
            .redirectError(devNull)
            .start()
        if (!process.waitFor(timeoutMs, TimeUnit.MILLISECONDS)) {
            process.destroyForcibly()
            Ln.w("$TAG: $command timed out after ${timeoutMs}ms")
            return -1
        }
        val exitCode = process.exitValue()
        Ln.i("$TAG: $command -> exitCode=$exitCode")
        return exitCode
    }

    /** 执行 shell 命令并合并捕获标准输出与标准错误，带超时防止异常挂起阻塞 Binder，供 appops get 核验结果使用。 */
    fun shellExecOutput(command: String, timeoutMs: Long = SHELL_TIMEOUT_MS): ShellExecResult {
        val process = ProcessBuilder("sh", "-c", command)
            .redirectErrorStream(true)
            .start()
        var output = ""
        val reader = Thread({
            output = runCatching { process.inputStream.bufferedReader().use { it.readText() } }.getOrDefault("")
        }, "remote-shell-reader").apply {
            isDaemon = true
            start()
        }
        if (!process.waitFor(timeoutMs, TimeUnit.MILLISECONDS)) {
            process.destroyForcibly()
            runCatching { reader.join(200L) }
            Ln.w("$TAG: $command timed out after ${timeoutMs}ms")
            return ShellExecResult(exitCode = -1, output = output)
        }
        runCatching { reader.join(500L) }
        val exitCode = process.exitValue()
        Ln.i("$TAG: $command -> exitCode=$exitCode")
        return ShellExecResult(exitCode = exitCode, output = output)
    }
}
