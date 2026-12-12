package com.aliothmoon.maafw.config

import androidx.datastore.core.CorruptionException
import androidx.datastore.core.DataStore
import androidx.datastore.core.Serializer
import com.aliothmoon.maafw.domain.UserConfiguration
import io.github.huanxin886.petitmeow.core.pi.PiBackupMirror
import java.io.File
import java.io.InputStream
import java.io.OutputStream
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.withContext
import kotlinx.serialization.Serializable
import kotlinx.serialization.SerializationException
import kotlinx.serialization.json.Json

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

    private val json = Json {
        ignoreUnknownKeys = true
        encodeDefaults = true
    }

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
            // Surface version drift to the corruption handler so a valid .bak mirror can recover instead of silently zeroing out.
            throw CorruptionException("Unsupported UserConfiguration schemaVersion=${envelope.schemaVersion}")
        }
        return envelope.config.withSecretsOpened(OptionSecretCipher::open)
    }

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
 * Wraps [UserConfigurationSerializer] to atomically update a fsync-backed `.bak` mirror on every save.
 */
class MirroringUserConfigurationSerializer(
    private val primaryFileProvider: () -> File,
) : Serializer<UserConfiguration> {

    override val defaultValue: UserConfiguration
        get() = UserConfigurationSerializer.defaultValue

    override suspend fun readFrom(input: InputStream): UserConfiguration =
        UserConfigurationSerializer.readFrom(input)

    override suspend fun writeTo(t: UserConfiguration, output: OutputStream) {
        val text = UserConfigurationSerializer.encodeEnvelopeText(t)
        withContext(Dispatchers.IO) {
            output.write(text.encodeToByteArray())
            runCatching {
                PiBackupMirror.writeVerifiedMirror(primaryFileProvider(), text)
            }
        }
    }
}
