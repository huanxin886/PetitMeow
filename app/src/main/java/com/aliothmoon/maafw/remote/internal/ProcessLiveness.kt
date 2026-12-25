package com.aliothmoon.maafw.remote.internal

import android.app.ActivityManager
import android.os.Process
import com.aliothmoon.maafw.third.FakeContext
import com.aliothmoon.maafw.third.Ln

enum class ProcessLiveness {
    ALIVE,
    DEAD,
    UNKNOWN;

    companion object {

        /**
         * 优先走零 fork 的 ActivityManager 进程表判活；仅当目标不在可见进程表或进程表受限时，
         * 才回退到 `pidof` 复核（防止别名子进程误报与权限受限误判）。
         * 两路判活真值表与历史版本完全等价，但在应用正常存活时彻底消除 1Hz `fork pidof` 杂波。
         */
        fun probe(packageName: String): ProcessLiveness =
            probe(
                packageName = packageName,
                checkProcessTable = ::listedInProcessTable,
                checkPidof = ::pidof,
            )

        internal fun probe(
            packageName: String,
            checkProcessTable: (String) -> Boolean?,
            checkPidof: (String) -> ProcessLiveness,
        ): ProcessLiveness = when (checkProcessTable(packageName)) {
            true -> ALIVE
            false -> checkPidof(packageName)
            null -> if (checkPidof(packageName) == ALIVE) ALIVE else UNKNOWN
        }

        /**
         * 判活走 pidof（与 MaaMeow 同法）：调用方都跑在特权进程里，shell 身份直接 exec 即可
         *
         * 只有"退出码 1 且两个流都空"才算确认死亡——ROM 换了 pidof 实现、或权限被挡时，
         * 输出形态五花八门，一律当判不出，宁可漏报也不要把还活着的应用报成死了
         */
        private fun pidof(packageName: String): ProcessLiveness = runCatching {
            val process = Runtime.getRuntime().exec(arrayOf("pidof", packageName))
            val exitCode = process.waitFor()
            val out = process.inputStream.bufferedReader().readText().trim()
            val err = process.errorStream.bufferedReader().readText().trim()
            when {
                exitCode == 0 && out.isNotEmpty() -> ALIVE
                exitCode == 1 && out.isEmpty() && err.isEmpty() -> DEAD
                else -> {
                    Ln.w("ProcessLiveness: pidof $packageName unexpected: exit=$exitCode out=$out err=$err")
                    UNKNOWN
                }
            }
        }.getOrElse {
            Ln.w("ProcessLiveness: pidof $packageName failed: ${it.message}")
            UNKNOWN
        }

        /**
         * 进程表里只有自己的进程，是被权限挡了，不能当成「别人都不在」，返回 null
         *
         * 只认可见的：常驻的推送、下载子进程（`包名:pushcore`）也带着这个包名，目标应用崩了它们还在，
         * 照算的话崩溃会被当成窗口漂移去 repin。没上屏的别名进程应用因此会被报成死的，接受
         */
        private fun listedInProcessTable(packageName: String): Boolean? = runCatching {
            val am = FakeContext.get().getSystemService(ActivityManager::class.java) ?: return null
            val processes = am.runningAppProcesses ?: return null
            if (processes.none { it.uid != Process.myUid() }) return null
            processes.any { process ->
                process.importance <= ActivityManager.RunningAppProcessInfo.IMPORTANCE_VISIBLE && (
                    process.processName == packageName ||
                        process.processName.startsWith("$packageName:") ||
                        process.pkgList?.contains(packageName) == true
                    )
            }
        }.onFailure { Ln.w("ProcessLiveness: process table unavailable: ${it.message}") }.getOrNull()
    }
}
