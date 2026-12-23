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
import com.aliothmoon.maafw.schedule.awaitLoaded
import com.aliothmoon.maafw.settings.AppSettingsManager
import com.aliothmoon.maafw.util.displayName
import io.github.huanxin886.petitmeow.core.storage.StorageLayout
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.FilterOutputStream
import java.io.IOException
import java.io.OutputStream
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import kotlin.coroutines.cancellation.CancellationException
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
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
    /** 可选统一存储布局提供器：开启全量备份/恢复时覆盖全量统计账本、花朵工作台、自定义序列、实机校准与岛屿用户覆盖。 */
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
        return "$project-$kind-${SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(Date(clock()))}.json"
    }

    /** 完整全量数据备份 `.zip` 默认文件名（含配置、统计、校准、蓝图与二进制实机框选图）。 */
    fun suggestedZipFileName(): String {
        val project = definition()?.name ?: "maafw"
        return "$project-full-backup-${SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(Date(clock()))}.zip"
    }

    /** 兼容既有 UI 调用：成功返回文件显示名；失败返回 null 且 [lastFailure] 留存明确错误码与原因。 */
    suspend fun exportTo(target: Uri, includeFullData: Boolean = false): String? =
        (exportDetailed(target, includeFullData = includeFullData) as? ConfigExportResult.Success)?.displayName

    /** 快捷导出全量数据 `.zip`（成功返回 true，失败原因留存 [lastFailure]）。 */
    suspend fun exportFullZipTo(target: Uri): Boolean =
        exportFullZipDetailed(target) is ConfigExportResult.Success

    /**
     * 导出完整全量数据备份 `.zip`：
     * 包含 `config_backup.json`（置 `fullData = null` 避免重复）、平铺白名单 JSON（含蓝图，排除 `journal.json`）
     * 与原始二进制 `pi/overrides/images/...`。
     */
    suspend fun exportFullZipDetailed(target: Uri): ConfigExportResult = withContext(MaaDispatchers.IO) {
        val definition = definition() ?: run {
            recordFailure("export_zip", ERROR_PROJECT_NOT_READY, "Project definition not ready for full ZIP backup export")
            return@withContext ConfigExportResult.ProjectNotReady
        }
        if (!awaitSchedulesLoaded()) {
            recordFailure("export_zip", ERROR_SCHEDULES_NOT_LOADED, "Schedule rules not loaded before full ZIP backup export")
            return@withContext ConfigExportResult.SchedulesNotLoaded
        }
        val layout = storageLayoutProvider() ?: run {
            val msg = "Storage layout unavailable for full ZIP backup export"
            Timber.e("Failed to export full ZIP backup: %s", msg)
            recordFailure("export_zip", ERROR_STORAGE_UNAVAILABLE, msg)
            return@withContext ConfigExportResult.WriteFailed(ERROR_STORAGE_UNAVAILABLE, msg)
        }
        try {
            val payload = FullDataBackupHelper.collectPayload(layout)
            val backup = ConfigBackupCodec.export(
                config = configurationStore.data.first(),
                definition = definition,
                schedules = scheduleStore.strategies.value,
                appSettings = appSettings.portableSettings(),
                app = BackupAppInfo(BuildConfig.APPLICATION_ID, BuildConfig.VERSION_NAME),
                exportedAt = clock(),
                fullData = null,
            )
            val stream = context.contentResolver.openOutputStream(target, "wt")
                ?: run {
                    val msg = "ContentResolver returned null OutputStream for $target"
                    Timber.e("Failed to export full ZIP backup: %s", msg)
                    recordFailure("export_zip", ERROR_OUTPUT_STREAM_UNAVAILABLE, msg)
                    return@withContext ConfigExportResult.WriteFailed(ERROR_OUTPUT_STREAM_UNAVAILABLE, msg)
                }
            val counting = CountingOutputStream(stream)
            counting.use { out ->
                FullDataBackupZipCodec.writeFullArchiveZip(
                    configBackup = backup,
                    payload = payload,
                    output = out,
                )
            }
            if (counting.bytesWritten <= 0L) {
                val msg = "Encoded full ZIP backup payload is empty"
                recordFailure("export_zip", ERROR_EXPORT_EMPTY_PAYLOAD, msg)
                return@withContext ConfigExportResult.WriteFailed(ERROR_EXPORT_EMPTY_PAYLOAD, msg)
            }
            _lastFailure.value = null
            val displayName = context.contentResolver.displayName(target) ?: suggestedZipFileName()
            ConfigExportResult.Success(
                displayName = displayName,
                bytesWritten = counting.bytesWritten.coerceAtMost(Int.MAX_VALUE.toLong()).toInt(),
            )
        } catch (t: Throwable) {
            if (t is CancellationException) throw t
            val msg = "Failed to export full ZIP backup to $target: ${t.message ?: t::class.simpleName}"
            Timber.e(t, "%s", msg)
            recordFailure("export_zip", ERROR_EXPORT_WRITE_FAILED, msg, t)
            ConfigExportResult.WriteFailed(ERROR_EXPORT_WRITE_FAILED, msg, t)
        }
    }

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
            if (t is CancellationException) throw t
            val msg = "Failed to export configuration to $target: ${t.message ?: t::class.simpleName}"
            Timber.e(t, "%s", msg)
            recordFailure("export", ERROR_EXPORT_WRITE_FAILED, msg, t)
            ConfigExportResult.WriteFailed(ERROR_EXPORT_WRITE_FAILED, msg, t)
        }
    }

    suspend fun read(source: Uri): ConfigReadResult = withContext(MaaDispatchers.IO) {
        val fileName = context.contentResolver.displayName(source)
        when (val raw = readCapped(source)) {
            is CappedRead.Text -> parse(raw.text, fileName)
            is CappedRead.ZipBytes -> parseZip(raw.bytes, fileName)
            CappedRead.TooLarge -> ConfigReadResult.TooLarge
            CappedRead.Unreadable -> ConfigReadResult.Unreadable
        }
    }

    private sealed interface CappedRead {
        data class Text(val text: String) : CappedRead
        data class ZipBytes(val bytes: ByteArray) : CappedRead
        data object TooLarge : CappedRead
        data object Unreadable : CappedRead
    }

    /**
     * 流式限量读：先嗅探前 4 字节 ZIP 魔数分流上限（纯文本 8 MiB / 全量备份 ZIP 32 MiB），
     * 超限当场早停，不把整份大文件读进内存再判。
     */
    private fun readCapped(source: Uri): CappedRead = try {
        context.contentResolver.openInputStream(source)?.use { input ->
            val out = ByteArrayOutputStream()
            val buffer = ByteArray(16 * 1024)
            var initialRead = 0
            // 部分自定义 InputStream 首块可能少于 4 字节，循环凑足 4 字节再判魔数
            while (initialRead < 4) {
                val n = input.read(buffer, initialRead, buffer.size - initialRead)
                if (n < 0) break
                initialRead += n
            }
            val isZip = FullDataBackupZipCodec.isZipMagic(buffer, initialRead)
            val maxBytes = if (isZip) MAX_ZIP_FILE_BYTES else MAX_FILE_BYTES
            if (initialRead > 0) {
                out.write(buffer, 0, initialRead)
                if (out.size() > maxBytes) return CappedRead.TooLarge
            }
            while (true) {
                val n = input.read(buffer)
                if (n < 0) break
                out.write(buffer, 0, n)
                if (out.size() > maxBytes) return CappedRead.TooLarge
            }
            val rawBytes = out.toByteArray()
            if (isZip) CappedRead.ZipBytes(rawBytes) else CappedRead.Text(rawBytes.decodeToString())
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
        if (e is CancellationException) throw e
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
     * 解析并校验全量备份 ZIP：
     * - 含 `config_backup.json`：走统一 [ConfigImportParser] 版本与项目名校验，并挂载 `fullData` 与二进制 `calibrationImages`；
     * - 仅含用户数据（旧版无 `config_backup.json` 的纯数据/平铺 ZIP）：标记 `dataOnly = true`，恢复时绝不误覆盖配置/定时/设置三表。
     */
    private suspend fun parseZip(zipBytes: ByteArray, fileName: String?): ConfigReadResult {
        val definition = definition() ?: return ConfigReadResult.ProjectNotReady
        val archive = try {
            FullDataBackupZipCodec.readArchiveZip(ByteArrayInputStream(zipBytes))
        } catch (e: BackupZipLimitException) {
            Timber.w(e, "Rejected oversized backup ZIP")
            return ConfigReadResult.TooLarge
        } catch (e: IOException) {
            Timber.w(e, "Rejected invalid or unsafe backup ZIP")
            return ConfigReadResult.Failed(ConfigImportError.Unrecognized)
        } catch (e: IllegalArgumentException) {
            // 非 UTF-8（例如 GBK 编码条目名）的 ZIP 在 JDK ZipInputStream 解码条目名时会抛 IllegalArgumentException
            Timber.w(e, "Rejected backup ZIP with malformed entry encoding")
            return ConfigReadResult.Failed(ConfigImportError.Unrecognized)
        }

        val configJson = archive.configBackupJson
        if (configJson != null) {
            return when (val parsed = ConfigImportParser.parse(configJson, fileName, definition, configurationStore.data.first())) {
                is ConfigImportParse.Failed -> ConfigReadResult.Failed(parsed.error)
                is ConfigImportParse.Parsed -> {
                    val restore = parsed.import as? ConfigImport.Restore
                        ?: return ConfigReadResult.Failed(ConfigImportError.Unrecognized)
                    val embeddedFullData = restore.backup.fullData
                    val archiveBundle = archive.payload.bundle
                    val mergedFullData = try {
                        when {
                            embeddedFullData != null && archiveBundle.totalFileCount > 0 -> {
                                FullDataBackupHelper.validateBundleEntries(embeddedFullData)
                                FullDataBackupZipCodec.mergeBundlesStrict(embeddedFullData, archiveBundle)
                            }
                            archiveBundle.totalFileCount > 0 -> archiveBundle
                            embeddedFullData != null -> {
                                FullDataBackupHelper.validateBundleEntries(embeddedFullData)
                                embeddedFullData
                            }
                            else -> null
                        }
                    } catch (e: IOException) {
                        Timber.w(e, "Rejected backup ZIP with invalid or conflicting embedded/archive fullData")
                        return ConfigReadResult.Failed(ConfigImportError.Unrecognized)
                    }
                    ConfigReadResult.Ready(
                        restore.copy(
                            backup = restore.backup.copy(fullData = mergedFullData),
                            calibrationImages = archive.payload.calibrationImages,
                            accountAvatars = archive.payload.accountAvatars,
                            dataOnly = false,
                        ),
                    )
                }
            }
        }

        if (archive.payload.totalFileCount == 0) {
            return ConfigReadResult.Failed(ConfigImportError.Unrecognized)
        }
        val syntheticBackup = ConfigBackup(
            exportedAt = clock(),
            app = BackupAppInfo(BuildConfig.APPLICATION_ID, BuildConfig.VERSION_NAME),
            project = BackupProjectInfo(definition.name, definition.version),
            configuration = BackupConfiguration(),
            schedules = emptyList(),
            appSettings = emptyMap(),
            fullData = archive.payload.bundle,
        )
        return ConfigReadResult.Ready(
            ConfigImport.Restore(
                backup = syntheticBackup,
                calibrationImages = archive.payload.calibrationImages,
                accountAvatars = archive.payload.accountAvatars,
                dataOnly = true,
            ),
        )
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
                    is ConfigImport.Restore -> {
                        if (import.dataOnly) {
                            restoreDataOnly(import)
                        } else {
                            restore(import, definition)
                        }
                    }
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

    /** 仅恢复用户数据 ZIP（无 `config_backup.json`）：严禁触碰配置、定时、应用设置与闹钟。 */
    private fun restoreDataOnly(import: ConfigImport.Restore) {
        val layout = storageLayoutProvider()
            ?: throw IOException("Storage layout unavailable for data-only backup restore")
        val payload = FullDataBackupPayload(
            bundle = import.backup.fullData ?: FullDataBackupBundle(),
            calibrationImages = import.calibrationImages,
            accountAvatars = import.accountAvatars,
        )
        FullDataBackupHelper.restoreWithRollback(layout, payload)
        runCatching(onFullDataRestored)
            .onFailure { Timber.w(it, "Failed to refresh stores after data-only backup restore") }
    }

    private suspend fun restore(import: ConfigImport.Restore, definition: ProjectDefinition) {
        val backup = import.backup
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
            val hasNonEmptyFullPayload = (fullData != null && fullData.totalFileCount > 0) ||
                import.calibrationImages.isNotEmpty() ||
                import.accountAvatars.isNotEmpty()
            val layout = storageLayoutProvider()
            if (hasNonEmptyFullPayload) {
                if (layout == null) {
                    throw IOException("Storage layout unavailable for full backup restore")
                }
                val payload = FullDataBackupPayload(
                    bundle = fullData ?: FullDataBackupBundle(),
                    calibrationImages = import.calibrationImages,
                    accountAvatars = import.accountAvatars,
                )
                fullDataTx = FullDataBackupHelper.restoreWithRollback(layout, payload)
            } else if (fullData != null && layout != null) {
                fullDataTx = FullDataBackupHelper.restoreWithRollback(layout, FullDataBackupPayload(fullData))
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
        scheduleStore.awaitLoaded(storeReadyTimeoutMs)

    private fun definition(): ProjectDefinition? =
        (projectRepository.state.value as? ProjectState.Ready)?.definition

    private class CountingOutputStream(out: OutputStream) : FilterOutputStream(out) {
        var bytesWritten: Long = 0L
            private set

        override fun write(b: Int) {
            out.write(b)
            bytesWritten += 1L
        }

        override fun write(b: ByteArray, off: Int, len: Int) {
            out.write(b, off, len)
            bytesWritten += len.toLong()
        }
    }

    companion object {
        /** MXU 的整份配置几十 KB；纯文本配置上限维持 8MB，再大就不是配置文件 */
        const val MAX_FILE_MB = 8
        /** 全量数据备份 `.zip` 压缩流读取上限（容纳蓝图与多张实机框选 ROI 裁剪图） */
        const val MAX_ZIP_FILE_MB = 32
        const val ERROR_PROJECT_NOT_READY = "BACKUP_PROJECT_NOT_READY"
        const val ERROR_SCHEDULES_NOT_LOADED = "BACKUP_SCHEDULES_NOT_LOADED"
        const val ERROR_EXPORT_EMPTY_PAYLOAD = "BACKUP_EXPORT_EMPTY_PAYLOAD"
        const val ERROR_OUTPUT_STREAM_UNAVAILABLE = "BACKUP_OUTPUT_STREAM_UNAVAILABLE"
        const val ERROR_STORAGE_UNAVAILABLE = "BACKUP_STORAGE_UNAVAILABLE"
        const val ERROR_EXPORT_WRITE_FAILED = "BACKUP_EXPORT_WRITE_FAILED"
        const val ERROR_APPLY_FAILED = "BACKUP_APPLY_FAILED"
        private const val MAX_FILE_BYTES = MAX_FILE_MB * 1024 * 1024
        private const val MAX_ZIP_FILE_BYTES = MAX_ZIP_FILE_MB * 1024 * 1024
        private const val STORE_READY_TIMEOUT_MS = 5_000L
    }
}
