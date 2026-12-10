package com.aliothmoon.maafw.util

import android.content.Context
import android.os.Build
import com.aliothmoon.maafw.BuildConfig
import java.io.File
import java.util.zip.ZipFile

data class AbiMismatchInfo(
    val packageName: String,
    val devicePrimaryAbi: String,
    val packageAbi: String,
)

object AbiCompatibility {

    /**
     * 检测在 x86_64/x86 模拟器（如 MuMu 模拟器）上运行未打包 x86_64 原生库的 io.* 应用包：
     * 模拟器虽可通过二进制转译安装并打开仅含 arm64-v8a 的 APK UI 进程，但 Shizuku/Root 拉起
     * `/system/bin/app_process` 时会启动模拟器原生 x86_64 ART 进程，导致特权 IO/Bridge 原生库无法加载或服务意外断开。
     */
    fun detectMissingX8664ForIoApp(
        context: Context,
        supportedAbis: Array<String> = Build.SUPPORTED_ABIS,
        declaredPackageAbi: String = BuildConfig.MAFW_PACKAGE_ABI,
    ): AbiMismatchInfo? {
        val pkgName = context.packageName.orEmpty()
        if (!pkgName.startsWith("io.")) return null

        val primaryAbi = supportedAbis.firstOrNull().orEmpty()
        if (primaryAbi != "x86_64" && primaryAbi != "x86") return null

        val apkPath = runCatching { context.applicationInfo.sourceDir }.getOrNull()
        val hasX8664LibsInApk = hasBundledX8664NativeLibs(apkPath, declaredPackageAbi)
        if (hasX8664LibsInApk) return null

        val displayPkgAbi = declaredPackageAbi.ifBlank {
            resolveInstalledLibDirAbi(context) ?: "arm64-v8a"
        }
        return AbiMismatchInfo(
            packageName = pkgName,
            devicePrimaryAbi = primaryAbi,
            packageAbi = displayPkgAbi,
        )
    }

    internal fun hasBundledX8664NativeLibs(apkPath: String?, declaredPackageAbi: String): Boolean {
        if (!apkPath.isNullOrBlank()) {
            val file = File(apkPath)
            if (file.isFile) {
                val found = runCatching {
                    ZipFile(file).use { zip ->
                        zip.getEntry("lib/x86_64/liblauncher.so") != null &&
                            zip.getEntry("lib/x86_64/libbridge.so") != null
                    }
                }.getOrNull()
                if (found != null) return found
            }
        }
        return declaredPackageAbi == "x86_64" || declaredPackageAbi.isBlank()
    }

    private fun resolveInstalledLibDirAbi(context: Context): String? {
        val dir = runCatching { context.applicationInfo.nativeLibraryDir }.getOrNull() ?: return null
        return File(dir).name.takeIf { it.isNotBlank() }
    }
}
