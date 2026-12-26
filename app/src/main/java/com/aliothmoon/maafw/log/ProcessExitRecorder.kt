package com.aliothmoon.maafw.log

import android.app.ActivityManager
import android.app.ApplicationExitInfo
import android.content.Context
import android.os.Build
import androidx.annotation.RequiresApi
import androidx.core.content.edit
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.RemoteService
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import java.io.File
import java.io.InputStream
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.Locale
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import timber.log.Timber

/** 目标应用进程退出查证结果 */
sealed interface TargetExitReport {
    /** 确认为本特权进程主动调用的强停（如 PI 的 StopApp），不作异常告警 */
    data object SelfForceStopped : TargetExitReport

    /** 查到非本进程主动强停的退出记录并完成归因 */
    data class Explained(val cause: TargetExitCause) : TargetExitReport

    /** 查不到新记录（API < 30、特权进程不可用或无主进程退出记录） */
    data object Unavailable : TargetExitReport
}

/**
 * 系统记下的进程退出写进应用日志，按包名记水位只写一次
 * App 自身查自己不要权限；目标应用要 DUMP，经特权进程查
 *
 * 只写本地日志，不进遥测：外壳诊断不发 PI 作者的 Sentry
 */
open class ProcessExitRecorder(
    context: Context,
    private val servicePort: PrivilegedServicePort,
    private val crashDir: () -> File = { File(AppPaths.LOG_DIR, AppFiles.CRASH_DIR) },
    /**
     * 查询距本特权进程上次主动强停该包经过了多少毫秒（未停过返回 -1）。
     * API 30+ 优先走 `ApplicationExitInfo` 精确归因；默认经 AIDL `millisSinceForceStop`（= 125）补齐 API < 30 兜底。
     */
    private val millisSinceForceStopProvider: (RemoteService, String) -> Long = { service, packageName ->
        service.millisSinceForceStop(packageName)
    },
) {

    private val appContext = context.applicationContext
    private val prefs by lazy { appContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE) }
    private val mutex = Mutex()

    /** App 启动时调，不依赖特权进程，它起不来也记得下；同步落盘 ANR trace 便于离线排障 */
    open suspend fun recordSelf() = guarded(appContext.packageName) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) return@guarded
        val exits = withContext(MaaDispatchers.IO) {
            appContext.getSystemService(ActivityManager::class.java)
                .getHistoricalProcessExitReasons(appContext.packageName, 0, ProcessExitLog.MAX_RECORDS)
        }
        val fresh = record(ExitSubject.SELF, appContext.packageName, exits.map(ProcessExitRecord::from))
        withContext(MaaDispatchers.IO) {
            fresh.filter { it.reason == ApplicationExitInfo.REASON_ANR }.forEach { anr ->
                exits.firstOrNull { it.pid == anr.pid && it.timestamp == anr.timestamp }?.let(::saveAnrTrace)
            }
        }
    }

    @RequiresApi(Build.VERSION_CODES.R)
    private fun saveAnrTrace(info: ApplicationExitInfo) {
        runCatching {
            val bytes = info.traceInputStream?.use { it.readAtMost(MAX_ANR_TRACE_BYTES) } ?: return
            if (bytes.isEmpty()) return
            val stamp = Instant.ofEpochMilli(info.timestamp).atZone(ZoneId.systemDefault()).format(FILE_STAMP)
            val dir = crashDir().apply { mkdirs() }
            val file = File(dir, "anr_${stamp}_${info.pid}.txt")
            file.writeBytes(bytes)
            CrashHandler.pruneOld(dir)
            Timber.w("saved ANR trace (%d bytes) to %s", bytes.size, file.name)
        }.onFailure { Timber.w(it, "save ANR trace failed for pid %d", info.pid) }
    }

    private fun InputStream.readAtMost(limit: Int): ByteArray {
        val out = ByteArray(limit)
        var total = 0
        while (total < limit) {
            val n = read(out, total, limit - total)
            if (n <= 0) break
            total += n
        }
        return out.copyOf(total)
    }

    /** 运行中目标应用没了，当场补记并归因返回；本特权进程主动强停时返回 [TargetExitReport.SelfForceStopped] */
    open suspend fun recordTarget(packageName: String): TargetExitReport {
        var report: TargetExitReport = TargetExitReport.Unavailable
        guarded(packageName) {
            val since = mutex.withLock { watermark(packageName) }?.timestamp ?: 0L
            val fetched = fetch(packageName, since) ?: return@guarded
            record(ExitSubject.TARGET, packageName, fetched.records)
            // 看查回来的全部：头一次记这个包只写最近几条，主进程那条常被子进程挤掉
            val mainExit = fetched.records
                .filter { it.processName == packageName && it.timestamp > since && clock() - it.timestamp <= JUST_DIED_MS }
                .maxByOrNull { it.timestamp }
            report = when {
                // API 30 以下没有退出记录，刚被本特权进程停掉的就是它
                mainExit == null ->
                    if (fetched.sinceForceStopMs in 0..JUST_DIED_MS) TargetExitReport.SelfForceStopped else TargetExitReport.Unavailable

                else -> ProcessExitLog.explain(mainExit, fetched.servicePid)
                    ?.let(TargetExitReport::Explained) ?: TargetExitReport.SelfForceStopped
            }
        }
        return report
    }

    private data class FetchedExits(
        val records: List<ProcessExitRecord>,
        val servicePid: Int?,
        val sinceForceStopMs: Long,
    )

    /** 只是记日志，出什么错都不能挡住调用方：启动、目标应用死亡后的提示；取消照常上抛 */
    private suspend inline fun guarded(packageName: String, block: () -> Unit) {
        try {
            block()
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Timber.w(e, "record process exit failed: %s", packageName)
        }
    }

    private suspend fun fetch(packageName: String, sinceMs: Long): FetchedExits? {
        val service = servicePort.serviceOrNull() ?: return null
        return withContext(MaaDispatchers.IO) {
            val records = runCatching {
                processExitRecordsFromWire(service.getProcessExitRecords(packageName, sinceMs, ProcessExitLog.MAX_RECORDS))
            }.onFailure { Timber.w(it, "query process exit reasons failed: %s", packageName) }
                .getOrNull() ?: return@withContext null
            val servicePid = runCatching { service.pid() }.getOrNull()?.takeIf { it > 0 }
            val sinceForceStop = runCatching { millisSinceForceStopProvider(service, packageName) }.getOrDefault(-1L)
            FetchedExits(records, servicePid, sinceForceStop)
        }
    }

    private suspend fun record(
        subject: ExitSubject,
        packageName: String,
        records: List<ProcessExitRecord>,
    ): List<ProcessExitRecord> = mutex.withLock {
        val watermark = watermark(packageName)
        val fresh = ProcessExitLog.selectNew(records, watermark)
        for (item in fresh) {
            val line = ProcessExitLog.format(subject, item)
            if (ProcessExitLog.isExpected(subject, item)) Timber.i(line) else Timber.w(line)
        }
        val next = fresh.lastOrNull()?.let { ProcessExitLog.Watermark(it.timestamp, it.pid) }
            ?: ProcessExitLog.Watermark(0L, 0).takeIf { watermark == null }
        if (next != null) saveWatermark(packageName, next)
        fresh
    }

    private fun watermark(packageName: String): ProcessExitLog.Watermark? {
        if (!prefs.contains(tsKey(packageName))) return null
        return ProcessExitLog.Watermark(prefs.getLong(tsKey(packageName), 0L), prefs.getInt(pidKey(packageName), 0))
    }

    // 同步落盘：刚写完日志就被杀，下次不至于再写一遍
    private fun saveWatermark(packageName: String, watermark: ProcessExitLog.Watermark) {
        prefs.edit(commit = true) {
            putLong(tsKey(packageName), watermark.timestamp)
            putInt(pidKey(packageName), watermark.pid)
        }
    }

    private fun tsKey(packageName: String) = "$packageName.ts"
    private fun pidKey(packageName: String) = "$packageName.pid"

    internal var clock: () -> Long = System::currentTimeMillis

    private companion object {
        const val PREFS = "process_exit_watermark"
        const val MAX_ANR_TRACE_BYTES = 256 * 1024

        /** 看门狗连续两拍（各 5 秒）查不到进程才报，再留出查询的时间 */
        const val JUST_DIED_MS = 60_000L
        val FILE_STAMP: DateTimeFormatter = DateTimeFormatter.ofPattern("yyyyMMdd_HHmmss", Locale.US)
    }
}
