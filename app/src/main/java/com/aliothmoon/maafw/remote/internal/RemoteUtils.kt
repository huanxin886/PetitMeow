package com.aliothmoon.maafw.remote.internal

import android.content.pm.IPackageManager
import android.os.IDeviceIdleController
import android.os.Process
import com.aliothmoon.maafw.third.FakeContext
import com.aliothmoon.maafw.third.Ln
import com.android.internal.app.IAppOpsService
import rikka.shizuku.SystemServiceHelper

object RemoteUtils {
    private const val TAG = "RemoteUtils"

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

    fun shellExec(command: String): Int {
        val process = Runtime.getRuntime().exec(arrayOf("sh", "-c", command))
        val exitCode = process.waitFor()
        Ln.i("$TAG: $command -> exitCode=$exitCode")
        return exitCode
    }

    /** 执行 shell 命令并合并捕获标准输出与标准错误，避免输出管道写满阻塞，供 appops get 核验结果使用。 */
    fun shellExecOutput(command: String): ShellExecResult {
        val process = ProcessBuilder("sh", "-c", command)
            .redirectErrorStream(true)
            .start()
        val output = process.inputStream.bufferedReader().use { it.readText() }
        val exitCode = process.waitFor()
        Ln.i("$TAG: $command -> exitCode=$exitCode")
        return ShellExecResult(exitCode = exitCode, output = output)
    }
}
