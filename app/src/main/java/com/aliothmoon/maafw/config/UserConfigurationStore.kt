package com.aliothmoon.maafw.config

import io.github.huanxin886.petitmeow.core.json.AppJson
import androidx.datastore.core.CorruptionException
import androidx.datastore.core.DataStore
import androidx.datastore.core.Serializer
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.runner.RunDurationLimit
import io.github.huanxin886.petitmeow.core.pi.ConfigDualCorruptionException
import io.github.huanxin886.petitmeow.core.pi.ConfigMirrorWriteException
import io.github.huanxin886.petitmeow.core.pi.MirrorRecoveryResult
import io.github.huanxin886.petitmeow.core.pi.MirrorWriteResult
import io.github.huanxin886.petitmeow.core.pi.PiBackupMirror
import java.io.File
import java.io.InputStream
import java.io.OutputStream
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.withContext
import kotlinx.serialization.Serializable
import kotlinx.serialization.SerializationException
import timber.log.Timber

/** 配置主文件与 `.bak` 镜像的可观测健康状态：任何写失败或双损坏都必须显式可见。 */
data class ConfigStorageHealth(
    val lastMirrorWriteErrorCode: String? = null,
    val lastMirrorWriteErrorMessage: String? = null,
    val mirrorWriteFailureCount: Int = 0,
    val dualCorruptionDetected: Boolean = false,
    val dualCorruptionReason: String? = null,
    val primaryQuarantinePath: String? = null,
    val mirrorQuarantinePath: String? = null,
    val lastRecoveredFromMirrorPath: String? = null,
) {
    val hasIssue: Boolean
        get() = lastMirrorWriteErrorCode != null || dualCorruptionDetected
}

/** 进程级配置存储健康状态注册表，供设置页诊断与自动化单测观测备份写失败与双损坏事件。 */
object ConfigStorageHealthRegistry {
    private val _state = MutableStateFlow(ConfigStorageHealth())
    val state: StateFlow<ConfigStorageHealth> = _state.asStateFlow()

    fun recordMirrorWriteSuccess() {
        _state.update {
            it.copy(
                lastMirrorWriteErrorCode = null,
                lastMirrorWriteErrorMessage = null,
            )
        }
    }

    fun recordMirrorWriteFailure(result: MirrorWriteResult) {
        _state.update {
            it.copy(
                lastMirrorWriteErrorCode = result.errorCode ?: PiBackupMirror.ERROR_WRITE_FAILED,
                lastMirrorWriteErrorMessage = result.errorMessage ?: "Mirror backup write failed",
                mirrorWriteFailureCount = it.mirrorWriteFailureCount + 1,
            )
        }
    }

    fun recordMirrorRecovered(backupFile: File) {
        _state.update {
            it.copy(
                dualCorruptionDetected = false,
                dualCorruptionReason = null,
                lastRecoveredFromMirrorPath = backupFile.path,
            )
        }
    }

    fun recordDualCorruption(result: MirrorRecoveryResult.DualCorruption<*>) {
        _state.update {
            it.copy(
                dualCorruptionDetected = true,
                dualCorruptionReason = result.reason,
                primaryQuarantinePath = result.primaryQuarantineFile?.path,
                mirrorQuarantinePath = result.mirrorQuarantineFile?.path,
            )
        }
    }

    fun resetForTest() {
        _state.value = ConfigStorageHealth()
    }
}

interface UserConfigurationStore {
    val data: Flow<UserConfiguration>
    suspend fun update(transform: (UserConfiguration) -> UserConfiguration): UserConfiguration
}

class DataStoreUserConfigurationStore(
    private val dataStore: DataStore<UserConfiguration>,
) : UserConfigurationStore {

    override val data: Flow<UserConfiguration> = dataStore.data

    override suspend fun update(transform: (UserConfiguration) -> UserConfiguration): UserConfiguration =
        dataStore.updateData(transform)
}

@Serializable
private data class PersistedUserConfiguration(
    val schemaVersion: Int,
    val config: UserConfiguration,
)

object UserConfigurationSerializer : Serializer<UserConfiguration> {

    const val SCHEMA_VERSION = 1

    private val json = AppJson.DefaultEncoded

    override val defaultValue: UserConfiguration = UserConfiguration()

    fun decodeEnvelopeText(text: String): UserConfiguration {
        if (text.isBlank()) return defaultValue
        val envelope = try {
            json.decodeFromString<PersistedUserConfiguration>(text)
        } catch (e: SerializationException) {
            throw CorruptionException("UserConfiguration deserialization failed", e)
        } catch (e: IllegalArgumentException) {
            throw CorruptionException("UserConfiguration structure invalid", e)
        }
        if (envelope.schemaVersion != SCHEMA_VERSION) {
            // 版本号不匹配时抛 CorruptionException，由恢复逻辑尝试从 `.bak` 镜像还原，不直接清零
            throw CorruptionException("Unsupported UserConfiguration schemaVersion=${envelope.schemaVersion}")
        }
        return envelope.config
            .withSecretsOpened(OptionSecretCipher::open)
            .withNormalizedDurationLimits()
    }

    private fun UserConfiguration.withNormalizedDurationLimits(): UserConfiguration = copy(
        configurations = configurations.map { config ->
            val clamped = RunDurationLimit.normalizeOrNull(config.runDurationLimitMinutes)
            if (clamped == config.runDurationLimitMinutes) config else config.copy(runDurationLimitMinutes = clamped)
        },
    )

    fun encodeEnvelopeText(t: UserConfiguration): String =
        json.encodeToString(
            PersistedUserConfiguration(
                SCHEMA_VERSION,
                t.withSecretsSealed(OptionSecretCipher::seal),
            ),
        )

    override suspend fun readFrom(input: InputStream): UserConfiguration =
        decodeEnvelopeText(input.readBytes().decodeToString())

    override suspend fun writeTo(t: UserConfiguration, output: OutputStream) {
        val text = encodeEnvelopeText(t)
        withContext(Dispatchers.IO) {
            output.write(text.encodeToByteArray())
        }
    }
}

/**
 * 主文件损坏时的统一恢复入口：
 * - `.bak` 完好时恢复最近一份已验证镜像；
 * - 主文件与 `.bak` 双份损坏时拷贝留存现场并抛 [ConfigDualCorruptionException]，
 *   阻止 DataStore 用空 [UserConfiguration] 静默覆盖用户磁盘配置。
 */
fun handleUserConfigurationCorruption(
    primaryFile: File,
    corruption: CorruptionException,
    clock: () -> Long = System::currentTimeMillis,
): UserConfiguration {
    return when (
        val recovery = PiBackupMirror.recoverOrQuarantineDualCorruption(
            primaryFile = primaryFile,
            primaryError = corruption,
            nowEpochMs = clock(),
            decoder = UserConfigurationSerializer::decodeEnvelopeText,
        )
    ) {
        is MirrorRecoveryResult.RecoveredFromMirror -> {
            Timber.w(corruption, "UserConfiguration primary corrupted; restored intact PI V2 state from .bak mirror")
            ConfigStorageHealthRegistry.recordMirrorRecovered(recovery.backupFile)
            recovery.value
        }

        is MirrorRecoveryResult.DualCorruption -> {
            Timber.e(
                corruption,
                "UserConfiguration dual corruption [%s]: %s",
                PiBackupMirror.ERROR_DUAL_CORRUPTION,
                recovery.reason,
            )
            ConfigStorageHealthRegistry.recordDualCorruption(recovery)
            throw ConfigDualCorruptionException(
                message = "[${PiBackupMirror.ERROR_DUAL_CORRUPTION}] ${recovery.reason}",
                primaryFile = recovery.primaryFile,
                primaryQuarantineFile = recovery.primaryQuarantineFile,
                mirrorQuarantineFile = recovery.mirrorQuarantineFile,
                cause = corruption,
            )
        }
    }
}

/**
 * 包装 [UserConfigurationSerializer]，每次保存同步写入带 `fsync` 的 `.bak` 镜像。
 * 镜像写失败绝不静默吞异常：记录可观测状态、通知回调并向上抛出 [ConfigMirrorWriteException]。
 */
class MirroringUserConfigurationSerializer(
    private val primaryFileProvider: () -> File,
    private val onMirrorWriteFailure: ((MirrorWriteResult) -> Unit)? = null,
) : Serializer<UserConfiguration> {

    /** 保留单参 trailing-lambda 构造兼容性（如 `MirroringUserConfigurationSerializer { file }`）。 */
    constructor(primaryFileProvider: () -> File) : this(primaryFileProvider, null)

    override val defaultValue: UserConfiguration
        get() = UserConfigurationSerializer.defaultValue

    override suspend fun readFrom(input: InputStream): UserConfiguration =
        UserConfigurationSerializer.readFrom(input)

    override suspend fun writeTo(t: UserConfiguration, output: OutputStream) {
        val text = UserConfigurationSerializer.encodeEnvelopeText(t)
        withContext(Dispatchers.IO) {
            output.write(text.encodeToByteArray())
            val mirrorResult = PiBackupMirror.writeVerifiedMirrorChecked(primaryFileProvider(), text)
            if (mirrorResult.ok) {
                ConfigStorageHealthRegistry.recordMirrorWriteSuccess()
            } else {
                Timber.e(
                    mirrorResult.cause,
                    "UserConfiguration .bak mirror write failed [%s]: %s",
                    mirrorResult.errorCode,
                    mirrorResult.errorMessage,
                )
                ConfigStorageHealthRegistry.recordMirrorWriteFailure(mirrorResult)
                onMirrorWriteFailure?.invoke(mirrorResult)
                throw ConfigMirrorWriteException(
                    errorCode = mirrorResult.errorCode ?: PiBackupMirror.ERROR_WRITE_FAILED,
                    message = mirrorResult.errorMessage ?: "Failed to write UserConfiguration .bak mirror",
                    cause = mirrorResult.cause,
                )
            }
        }
    }
}
