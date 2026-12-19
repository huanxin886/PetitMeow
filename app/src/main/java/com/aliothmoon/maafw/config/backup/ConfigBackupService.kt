package com.aliothmoon.maafw.config.backup

import android.content.Context
import android.net.Uri
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.config.UserConfigurationStore
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.isBusy
import com.aliothmoon.maafw.schedule.ScheduleAlarmManager
import com.aliothmoon.maafw.schedule.ScheduleStrategy
import com.aliothmoon.maafw.schedule.ScheduleStrategyStore
import com.aliothmoon.maafw.settings.AppSettingsManager
import com.aliothmoon.maafw.util.displayName
import io.github.huanxin886.petitmeow.core.storage.StorageLayout
import java.io.ByteArrayOutputStream
import java.io.IOException
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import timber.log.Timber

sealed interface ConfigReadResult {
    data class Ready(val import: ConfigImport) : ConfigReadResult
    data class Failed(val error: ConfigImportError) : ConfigReadResult

    /** 文件读不出来（权限没了、文件不在） */
    data object Unreadable : ConfigReadResult

    /** 超过 [ConfigBackupService] 的读取上限，不是配置文件 */
    data object TooLarge : ConfigReadResult
    data object ProjectNotReady : ConfigReadResult
}

/** 显式可观测的备份导出结果，区分未就绪、定时未加载与真实写盘失败。 */
sealed interface ConfigExportResult {
    data class Success(val displayName: String, val bytesWritten: Int) : ConfigExportResult
    data object ProjectNotReady : ConfigExportResult
    data object SchedulesNotLoaded : ConfigExportResult
    data class WriteFailed(
        val errorCode: String,
        val message: String,
        val cause: Throwable? = null,
    ) : ConfigExportResult
}

/** 备份/恢复链路最近一次失败的可观测诊断记录，禁止静默吞掉写失败或导入回滚错误。 */
data class ConfigBackupFailure(
    val operation: String,
    val errorCode: String,
    val message: String,
    val timestampEpochMs: Long,
    val causeClass: String? = null,
)

enum class ConfigApplyResult { Applied, Locked, ProjectNotReady, Failed }

/**
 * 配置的导出与导入：读写用户经 SAF 选的文件，确认后写进各存储
 *
 * 运行配置平时只由 SessionViewModel 写；这里绕开它是因为导入要同时改配置、定时与设置三处，
 * 而 [UserConfigurationStore.update] 本身是原子的，不会和那边抢出半截状态。
 * 运行中不许导入，与 SessionViewModel 的 guarded 是同一条锁。
 * 任何写失败或恢复异常都必须显式暴露在返回结果与 [lastFailure] 状态流中，不得静默吞掉。
 */
class ConfigBackupService(
    private val context: Context,
    private val configurationStore: UserConfigurationStore,
    private val scheduleStore: ScheduleStrategyStore,
    private val alarms: ScheduleAlarmManager,
    private val appSettings: AppSettingsManager,
    private val projectRepository: ProjectRepository,
    private val runnerPort: RunnerPort,
    /** 等定时读盘的上限；单测里调短 */
    private val storeReadyTimeoutMs: Long = STORE_READY_TIMEOUT_MS,
    private val clock: () -> Long = System::currentTimeMillis,
    private val onFailure: ((ConfigBackupFailure) -> Unit)? = null,
    /** 可选统一存储布局提供器：开启全量备份/恢复时覆盖账本、实机校准与岛屿用户覆盖。 */
    private val storageLayoutProvider: () -> StorageLayout? = { null },
    /** 全量用户数据恢复成功后触发各统计总线重载。 */
    private val onFullDataRestored: () -> Unit = {},
) {

    private val applyMutex = Mutex()
    private val _lastFailure = MutableStateFlow<ConfigBackupFailure?>(null)
    val lastFailure: StateFlow<ConfigBackupFailure?> = _lastFailure.asStateFlow()

    fun suggestedFileName(includeFullData: Boolean = false): String {
        val project = definition()?.name ?: "maafw"
        val kind = if (includeFullData) "full-backup" else "config"
        return "$project-$kind-${SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(Date())}.json"
    }

    /** 兼容既有 UI 调用：成功返回文件显示名；失败返回 null 且 [lastFailure] 留存明确错误码与原因。 */
    suspend fun exportTo(target: Uri, includeFullData: Boolean = false): String? =
        (exportDetailed(target, includeFullData = includeFullData) as? ConfigExportResult.Success)?.displayName

    /** 显式区分各类导出失败原因：SAF 流不可用、写盘/flush 异常、定时未就绪均显式上报；支持可选一键全量备份。 */
    suspend fun exportDetailed(
        target: Uri,
        includeFullData: Boolean = false,
    ): ConfigExportResult = withContext(MaaDispatchers.IO) {
        val definition = definition() ?: run {
            recordFailure("export", ERROR_PROJECT_NOT_READY, "Project definition not ready for configuration export")
            return@withContext ConfigExportResult.ProjectNotReady
        }
        // 定时还没读出来就导，文件里是空列表，日后拿它恢复会把定时全清掉
        if (!awaitSchedulesLoaded()) {
            recordFailure("export", ERROR_SCHEDULES_NOT_LOADED, "Schedule rules not loaded before configuration export")
            return@withContext ConfigExportResult.SchedulesNotLoaded
        }
        try {
            val fullDataBundle = if (includeFullData) {
                storageLayoutProvider()?.let(FullDataBackupHelper::collect)
            } else {
                null
            }
            val backup = ConfigBackupCodec.export(
                config = configurationStore.data.first(),
                definition = definition,
                schedules = scheduleStore.strategies.value,
                appSettings = appSettings.portableSettings(),
                app = BackupAppInfo(BuildConfig.APPLICATION_ID, BuildConfig.VERSION_NAME),
                exportedAt = clock(),
                fullData = fullDataBundle,
            )
            val text = ConfigBackupCodec.encode(backup)
            if (text.isBlank()) {
                val msg = "Encoded backup payload is blank"
                recordFailure("export", ERROR_EXPORT_EMPTY_PAYLOAD, msg)
                return@withContext ConfigExportResult.WriteFailed(ERROR_EXPORT_EMPTY_PAYLOAD, msg)
            }
            val bytes = text.encodeToByteArray()
            val stream = context.contentResolver.openOutputStream(target, "wt")
                ?: run {
                    val msg = "ContentResolver returned null OutputStream for $target"
                    Timber.e("Failed to export configuration: %s", msg)
                    recordFailure("export", ERROR_OUTPUT_STREAM_UNAVAILABLE, msg)
                    return@withContext ConfigExportResult.WriteFailed(ERROR_OUTPUT_STREAM_UNAVAILABLE, msg)
                }
            stream.use { out ->
                out.write(bytes)
                out.flush()
            }
            _lastFailure.value = null
            val displayName = context.contentResolver.displayName(target)
                ?: suggestedFileName(includeFullData = includeFullData)
            ConfigExportResult.Success(displayName = displayName, bytesWritten = bytes.size)
        } catch (t: Throwable) {
            val msg = "Failed to export configuration to $target: ${t.message ?: t::class.simpleName}"
            Timber.e(t, "%s", msg)
            recordFailure("export", ERROR_EXPORT_WRITE_FAILED, msg, t)
            ConfigExportResult.WriteFailed(ERROR_EXPORT_WRITE_FAILED, msg, t)
        }
    }

    suspend fun read(source: Uri): ConfigReadResult = withContext(MaaDispatchers.IO) {
        when (val raw = readCapped(source)) {
            is CappedRead.Text -> parse(raw.text, context.contentResolver.displayName(source))
            CappedRead.TooLarge -> ConfigReadResult.TooLarge
            CappedRead.Unreadable -> ConfigReadResult.Unreadable
        }
    }

    private sealed interface CappedRead {
        data class Text(val text: String) : CappedRead
        data object TooLarge : CappedRead
        data object Unreadable : CappedRead
    }

    /** 流式限量读：超限当场停，不把整份读进内存再判 */
    private fun readCapped(source: Uri): CappedRead = try {
        context.contentResolver.openInputStream(source)?.use { input ->
            val out = ByteArrayOutputStream()
            val buffer = ByteArray(16 * 1024)
            while (true) {
                val n = input.read(buffer)
                if (n < 0) break
                out.write(buffer, 0, n)
                if (out.size() > MAX_FILE_BYTES) return CappedRead.TooLarge
            }
            CappedRead.Text(out.toByteArray().decodeToString())
        } ?: CappedRead.Unreadable
    } catch (e: IOException) {
        Timber.w(e, "Failed to read configuration from %s", source)
        CappedRead.Unreadable
    } catch (e: SecurityException) {
        // SAF 授权随进程或重启丢了
        Timber.w(e, "Lost access to configuration file %s", source)
        CappedRead.Unreadable
    } catch (e: IllegalArgumentException) {
        Timber.w(e, "Unknown configuration uri %s", source)
        CappedRead.Unreadable
    } catch (e: RuntimeException) {
        // 第三方网盘的 DocumentsProvider 什么都可能抛（IllegalState、UnsupportedOperation、NPE）
        Timber.w(e, "Document provider failed reading %s", source)
        CappedRead.Unreadable
    }

    /** 粘贴进来的 MXU 分享码 */
    suspend fun parseText(text: String): ConfigReadResult = withContext(MaaDispatchers.IO) { parse(text, null) }

    private suspend fun parse(text: String, fileName: String?): ConfigReadResult {
        val definition = definition() ?: return ConfigReadResult.ProjectNotReady
        return when (val parsed = ConfigImportParser.parse(text, fileName, definition, configurationStore.data.first())) {
            is ConfigImportParse.Parsed -> ConfigReadResult.Ready(parsed.import)
            is ConfigImportParse.Failed -> ConfigReadResult.Failed(parsed.error)
        }
    }

    /**
     * 写配置、定时、设置是三笔，不随调用方的页面一起取消：写到一半停下，
     * 留下的定时会指着已经换掉的配置；三表全部落盘成功后再统一切换闹钟，
     * 任一步失败时按逆序完整回滚已写入的存储与闹钟，避免跨表分裂态。
     */
    suspend fun apply(import: ConfigImport): ConfigApplyResult = withContext(MaaDispatchers.IO + NonCancellable) {
        applyMutex.withLock {
            if (runnerPort.state.value.phase.isBusy) return@withLock ConfigApplyResult.Locked
            val definition = definition() ?: return@withLock ConfigApplyResult.ProjectNotReady
            try {
                when (import) {
                    is ConfigImport.Restore -> restore(import.backup, definition)
                    is ConfigImport.FromMxu -> {
                        val previousConfig = configurationStore.data.first()
                        var configUpdated = false
                        try {
                            configurationStore.update { import.result.applyTo(it, definition) }
                            configUpdated = true
                            // 导进来的定时都关着，不用挂闹钟
                            scheduleStore.addAll(import.result.schedules)
                        } catch (t: Throwable) {
                            if (configUpdated) {
                                runCatching { configurationStore.update { previousConfig } }
                                    .onFailure { rollbackErr ->
                                        Timber.e(rollbackErr, "Failed to rollback config after MXU import error")
                                    }
                            }
                            throw t
                        }
                    }
                }
                _lastFailure.value = null
                ConfigApplyResult.Applied
            } catch (t: Throwable) {
                val msg = "Failed to apply imported configuration: ${t.message ?: t::class.simpleName}"
                Timber.e(t, "%s", msg)
                recordFailure("apply", ERROR_APPLY_FAILED, msg, t)
                ConfigApplyResult.Failed
            }
        }
    }

    private suspend fun restore(backup: ConfigBackup, definition: ProjectDefinition) {
        // 读不出现有的定时就认不出哪些规则被删了、闹钟该撤哪些，宁可这次不导
        check(awaitSchedulesLoaded()) { "schedule rules not loaded" }
        // 变更前先对三处存储做完整快照，确保三表全部落盘后再动系统闹钟，且任意环节异常可完整回滚
        val previousConfig = configurationStore.data.first()
        val previousSchedules: List<ScheduleStrategy> = scheduleStore.strategies.value.toList()
        val previousSettings = appSettings.portableSettings()
        var configUpdated = false
        var schedulesUpdated = false
        var settingsUpdated = false
        var fullDataTx: FullDataRestoreTransaction? = null
        var alarmsMutated = false
        var restoredSchedules: List<ScheduleStrategy> = emptyList()
        try {
            val restored = configurationStore.update { ConfigBackupCodec.restore(backup, it, definition) }
            configUpdated = true
            restoredSchedules = ConfigBackupCodec.restoreSchedules(backup, restored.configurations.mapTo(HashSet()) { it.id })
            scheduleStore.replaceAll(restoredSchedules)
            schedulesUpdated = true
            appSettings.importPortableSettings(backup.appSettings)
            settingsUpdated = true

            val fullData = backup.fullData
            val layout = storageLayoutProvider()
            if (fullData != null && layout != null) {
                fullDataTx = FullDataBackupHelper.restoreWithRollback(layout, fullData)
            }

            // 全部存储落盘成功后再统一切换系统闹钟；使用落盘前的旧规则快照识别已删规则，避免依赖异步回流
            val kept = restoredSchedules.mapTo(HashSet()) { it.id }
            alarmsMutated = true
            previousSchedules.asSequence().map { it.id }.filterNot { it in kept }.forEach(alarms::forget)
            alarms.rescheduleAll(restoredSchedules)
            if (fullDataTx != null) {
                runCatching(onFullDataRestored)
                    .onFailure { Timber.w(it, "Failed to refresh stats buses after full backup restore") }
            }
        } catch (t: Throwable) {
            fullDataTx?.rollback()
            if (settingsUpdated) {
                runCatching { appSettings.importPortableSettings(previousSettings) }
                    .onFailure { rollbackErr -> Timber.e(rollbackErr, "Failed to rollback AppSettings after restore error") }
            }
            if (schedulesUpdated) {
                runCatching { scheduleStore.replaceAll(previousSchedules) }
                    .onFailure { rollbackErr -> Timber.e(rollbackErr, "Failed to rollback schedules after restore error") }
            }
            if (configUpdated) {
                runCatching { configurationStore.update { previousConfig } }
                    .onFailure { rollbackErr -> Timber.e(rollbackErr, "Failed to rollback UserConfiguration after restore error") }
            }
            if (alarmsMutated) {
                runCatching {
                    val previousIds = previousSchedules.mapTo(HashSet()) { it.id }
                    restoredSchedules.asSequence().map { it.id }.filterNot { it in previousIds }.forEach(alarms::forget)
                    alarms.rescheduleAll(previousSchedules)
                }.onFailure { rollbackErr -> Timber.e(rollbackErr, "Failed to restore previous alarms after restore error") }
            }
            throw t
        }
    }

    private fun recordFailure(
        operation: String,
        errorCode: String,
        message: String,
        cause: Throwable? = null,
    ) {
        val failure = ConfigBackupFailure(
            operation = operation,
            errorCode = errorCode,
            message = message,
            timestampEpochMs = clock(),
            causeClass = cause?.let { it::class.simpleName },
        )
        _lastFailure.value = failure
        onFailure?.invoke(failure)
    }

    private suspend fun awaitSchedulesLoaded(): Boolean =
        withTimeoutOrNull(storeReadyTimeoutMs) { scheduleStore.isLoaded.first { it } } != null

    private fun definition(): ProjectDefinition? =
        (projectRepository.state.value as? ProjectState.Ready)?.definition

    companion object {
        /** MXU 的整份配置几十 KB；放宽到 8MB，再大就不是配置文件 */
        const val MAX_FILE_MB = 8
        const val ERROR_PROJECT_NOT_READY = "BACKUP_PROJECT_NOT_READY"
        const val ERROR_SCHEDULES_NOT_LOADED = "BACKUP_SCHEDULES_NOT_LOADED"
        const val ERROR_EXPORT_EMPTY_PAYLOAD = "BACKUP_EXPORT_EMPTY_PAYLOAD"
        const val ERROR_OUTPUT_STREAM_UNAVAILABLE = "BACKUP_OUTPUT_STREAM_UNAVAILABLE"
        const val ERROR_EXPORT_WRITE_FAILED = "BACKUP_EXPORT_WRITE_FAILED"
        const val ERROR_APPLY_FAILED = "BACKUP_APPLY_FAILED"
        private const val MAX_FILE_BYTES = MAX_FILE_MB * 1024 * 1024
        private const val STORE_READY_TIMEOUT_MS = 5_000L
    }
}
