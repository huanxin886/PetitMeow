package com.aliothmoon.maafw.config.backup

import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.StorageErrorCode
import java.io.ByteArrayOutputStream
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.nio.charset.StandardCharsets
import java.util.zip.ZipEntry
import java.util.zip.ZipInputStream
import java.util.zip.ZipOutputStream
import kotlin.coroutines.cancellation.CancellationException

/** ZIP 解压阶段触发条目数、单文件或总解压上限时的专用异常（仍是 [IOException]，供服务层精确映射为 TooLarge）。 */
internal class BackupZipLimitException(
    message: String,
    cause: Throwable? = null,
) : IOException(message, cause)

/**
 * 全量备份 ZIP 解包结果：
 * - [configBackupJson] 为可选 `config_backup.json` 原始文本（交由 [ConfigImportParser] 走统一版本/项目校验）；
 * - [payload] 承载全部白名单用户 JSON 包与二进制实机框选 ROI 裁剪图。
 */
internal data class FullDataZipArchive(
    val configBackupJson: String?,
    val payload: FullDataBackupPayload,
    val hasBundleManifest: Boolean,
)

/**
 * 全量用户数据备份 `.zip` 封包与流式限流安全解包器。
 *
 * 封包布局（单一存储，零双份冗余）：
 * - `config_backup.json`（可选；全量导出时强制置 `fullData = null` 消除重复）；
 * - 平铺白名单 JSON 文件（统计/校准/岛屿覆写/自定义序列/蓝图/`internal/`）；
 * - 原始二进制实机框选图（`pi/overrides/images/...`，零 Base64 / 零 UTF-8 编解码）。
 *
 * 向后兼容读取：同时支持旧版含 `full_data_bundle.json` 的 ZIP（放宽至 16 MiB 聚合上限），
 * 若同一 ZIP 同时出现 `full_data_bundle.json` 与平铺 JSON，按路径合并校验并在内容冲突时显式拒收。
 */
internal object FullDataBackupZipCodec {

    const val ZIP_CONFIG_BACKUP_ENTRY = "config_backup.json"
    const val ZIP_BUNDLE_ENTRY = "full_data_bundle.json"
    const val ZIP_INTERNAL_PREFIX = "internal/"

    const val MAX_ZIP_ENTRIES = 1024
    const val MAX_ZIP_TOTAL_BYTES = 64L * 1024L * 1024L
    const val MAX_SINGLE_JSON_ENTRY_BYTES = FullDataBackupAssets.MAX_SINGLE_JSON_ENTRY_BYTES
    /** 兼容读取旧版聚合 manifest（`full_data_bundle.json`）的独立上限，避免多份合法大 JSON 合计超 4 MiB 被误杀。 */
    const val MAX_MANIFEST_JSON_BYTES = 16 * 1024 * 1024
    const val MAX_SINGLE_IMAGE_ENTRY_BYTES = FullDataBackupAssets.MAX_SINGLE_IMAGE_ENTRY_BYTES
    const val MAX_SINGLE_AVATAR_ENTRY_BYTES = FullDataBackupAssets.MAX_SINGLE_AVATAR_ENTRY_BYTES

    private const val IO_BUFFER_SIZE = 16 * 1024

    /** 嗅探输入流前 4 字节是否命中 ZIP 魔数（`PK\x03\x04` / `PK\x05\x06` / `PK\x07\x08`）。 */
    fun isZipMagic(bytes: ByteArray, length: Int = bytes.size): Boolean =
        length >= 4 &&
            bytes[0] == 0x50.toByte() &&
            bytes[1] == 0x4B.toByte() &&
            (
                (bytes[2] == 0x03.toByte() && bytes[3] == 0x04.toByte()) ||
                    (bytes[2] == 0x05.toByte() && bytes[3] == 0x06.toByte()) ||
                    (bytes[2] == 0x07.toByte() && bytes[3] == 0x08.toByte())
                )

    /**
     * 将可选配置备份 + 全量用户数据载荷封包为 `.zip`：
     * - 不再写入 `full_data_bundle.json`，消除与平铺白名单 JSON 的双份冗余及聚合体积膨胀；
     * - 当 [configBackup] 非空时，写出 `config_backup.json` 且强制 `fullData = null`；
     * - 写出前统一校验条目总数、单条目与总未压缩字节不超过导入上限，避免导出无法再导入的归档；
     * - 二进制裁剪图直接写原始字节，绝不经过字符串编解码。
     */
    @Throws(IOException::class)
    fun writeFullArchiveZip(
        configBackup: ConfigBackup?,
        payload: FullDataBackupPayload,
        output: OutputStream,
    ) {
        val bundle = payload.bundle
        val configBytes = configBackup?.let {
            ConfigBackupCodec.encode(it.copy(fullData = null)).toByteArray(StandardCharsets.UTF_8)
        }
        val plannedEntries = ArrayList<Pair<String, ByteArray>>(
            (if (configBytes != null) 1 else 0) + payload.totalFileCount,
        )
        var totalUncompressedBytes = 0L

        fun stageEntry(name: String, bytes: ByteArray, maxEntryBytes: Int) {
            if (plannedEntries.size >= MAX_ZIP_ENTRIES) {
                throw BackupZipLimitException(
                    "[${StorageErrorCode.PATH_UNSAFE}] Backup export exceeds ZIP entry limit ($MAX_ZIP_ENTRIES)",
                )
            }
            if (bytes.size > maxEntryBytes) {
                throw BackupZipLimitException(
                    "[${StorageErrorCode.IO_WRITE_FAILED}] Backup export entry '$name' exceeds limit ($maxEntryBytes bytes)",
                )
            }
            totalUncompressedBytes += bytes.size.toLong()
            if (totalUncompressedBytes > MAX_ZIP_TOTAL_BYTES) {
                throw BackupZipLimitException(
                    "[${StorageErrorCode.IO_WRITE_FAILED}] Backup export exceeds total uncompressed limit ($MAX_ZIP_TOTAL_BYTES bytes)",
                )
            }
            plannedEntries += name to bytes
        }

        if (configBytes != null) {
            stageEntry(ZIP_CONFIG_BACKUP_ENTRY, configBytes, MAX_SINGLE_JSON_ENTRY_BYTES)
        }
        bundle.statsFiles.forEach { (rel, text) ->
            stageEntry(rel, text.toByteArray(StandardCharsets.UTF_8), MAX_SINGLE_JSON_ENTRY_BYTES)
        }
        bundle.calibrationFiles.forEach { (rel, text) ->
            stageEntry(rel, text.toByteArray(StandardCharsets.UTF_8), MAX_SINGLE_JSON_ENTRY_BYTES)
        }
        bundle.islandOverrideFiles.forEach { (rel, text) ->
            stageEntry(rel, text.toByteArray(StandardCharsets.UTF_8), MAX_SINGLE_JSON_ENTRY_BYTES)
        }
        bundle.customSequenceFiles.forEach { (rel, text) ->
            stageEntry(rel, text.toByteArray(StandardCharsets.UTF_8), MAX_SINGLE_JSON_ENTRY_BYTES)
        }
        bundle.blueprintFiles.forEach { (rel, text) ->
            stageEntry(rel, text.toByteArray(StandardCharsets.UTF_8), MAX_SINGLE_JSON_ENTRY_BYTES)
        }
        bundle.internalUserFiles.forEach { (rel, text) ->
            stageEntry("$ZIP_INTERNAL_PREFIX$rel", text.toByteArray(StandardCharsets.UTF_8), MAX_SINGLE_JSON_ENTRY_BYTES)
        }
        payload.calibrationImages.forEach { (rel, bytes) ->
            stageEntry(rel, bytes, MAX_SINGLE_IMAGE_ENTRY_BYTES)
        }
        payload.accountAvatars.forEach { (rel, bytes) ->
            stageEntry(rel, bytes, MAX_SINGLE_AVATAR_ENTRY_BYTES)
        }

        ZipOutputStream(output).use { zos ->
            for ((name, bytes) in plannedEntries) {
                writeBytesEntry(zos, name, bytes)
            }
        }
    }

    /**
     * 安全解包全量备份 ZIP：
     * - 流式校验条目上限（1024）、单 JSON 上限（4 MiB）、旧版聚合 manifest 上限（16 MiB）、
     *   单图片上限（8 MiB）与总解压上限（64 MiB）；
     * - 解压前先行拦截路径穿越、重复条目、敏感黑名单与非白名单条目；
     * - 二进制图片与 JSON 严格分流读取并校验魔数；
     * - 若同时存在旧版 `full_data_bundle.json` 与平铺白名单 JSON，按路径合并并在同路径内容冲突时显式拒收。
     */
    @Throws(IOException::class)
    fun readArchiveZip(input: InputStream): FullDataZipArchive {
        var configBackupJson: String? = null
        var manifestText: String? = null
        val stats = LinkedHashMap<String, String>()
        val calib = LinkedHashMap<String, String>()
        val islands = LinkedHashMap<String, String>()
        val internal = LinkedHashMap<String, String>()
        val customSeq = LinkedHashMap<String, String>()
        val blueprints = LinkedHashMap<String, String>()
        val images = LinkedHashMap<String, ByteArray>()
        val avatars = LinkedHashMap<String, ByteArray>()

        val seenEntries = HashSet<String>()
        var entryCount = 0
        var fileEntryCount = 0
        var totalBytes = 0L
        val buffer = ByteArray(IO_BUFFER_SIZE)

        ZipInputStream(input).use { zis ->
            while (true) {
                val entry = zis.nextEntry ?: break
                entryCount += 1
                if (entryCount > MAX_ZIP_ENTRIES) {
                    throw BackupZipLimitException(
                        "[${StorageErrorCode.PATH_UNSAFE}] Backup ZIP exceeds entry limit ($MAX_ZIP_ENTRIES)",
                    )
                }
                val rawName = entry.name
                if (entry.isDirectory) {
                    validateRawDirectoryEntryName(rawName)
                    zis.closeEntry()
                    continue
                }
                val name = normalizeAndValidateFileEntryName(rawName)
                if (!seenEntries.add(name)) {
                    throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Duplicate ZIP entry rejected: $name")
                }
                fileEntryCount += 1

                if (name.startsWith(FullDataBackupAssets.CALIBRATION_IMAGES_PREFIX)) {
                    FullDataBackupAssets.validateCalibrationImageRelPath(name)
                    val bytes = readBoundedEntryBytes(
                        zis = zis,
                        entryName = name,
                        buffer = buffer,
                        maxEntryBytes = MAX_SINGLE_IMAGE_ENTRY_BYTES,
                        currentTotalBytes = totalBytes,
                    )
                    totalBytes += bytes.size.toLong()
                    zis.closeEntry()
                    FullDataBackupAssets.validateCalibrationImagePayload(name, bytes)
                    images[name] = bytes
                    continue
                }

                if (FullDataBackupAssets.isAccountAvatarRelPath(name)) {
                    FullDataBackupAssets.validateAccountAvatarRelPath(name)
                    val bytes = readBoundedEntryBytes(
                        zis = zis,
                        entryName = name,
                        buffer = buffer,
                        maxEntryBytes = MAX_SINGLE_AVATAR_ENTRY_BYTES,
                        currentTotalBytes = totalBytes,
                    )
                    totalBytes += bytes.size.toLong()
                    zis.closeEntry()
                    FullDataBackupAssets.validateAccountAvatarPayload(name, bytes)
                    avatars[name] = bytes
                    continue
                }

                val slot = classifyAndValidateJsonEntry(name)
                val maxEntryBytes = if (slot == JsonEntrySlot.BUNDLE_MANIFEST) {
                    MAX_MANIFEST_JSON_BYTES
                } else {
                    MAX_SINGLE_JSON_ENTRY_BYTES
                }
                val bytes = readBoundedEntryBytes(
                    zis = zis,
                    entryName = name,
                    buffer = buffer,
                    maxEntryBytes = maxEntryBytes,
                    currentTotalBytes = totalBytes,
                )
                totalBytes += bytes.size.toLong()
                zis.closeEntry()
                val text = String(bytes, StandardCharsets.UTF_8)
                when (slot) {
                    JsonEntrySlot.CONFIG_BACKUP -> configBackupJson = text
                    JsonEntrySlot.BUNDLE_MANIFEST -> manifestText = text
                    JsonEntrySlot.INTERNAL -> internal[name.removePrefix(ZIP_INTERNAL_PREFIX)] = text
                    JsonEntrySlot.CUSTOM_SEQUENCE -> customSeq[name] = text
                    JsonEntrySlot.BLUEPRINT -> blueprints[name] = text
                    JsonEntrySlot.CALIBRATION -> calib[name] = text
                    JsonEntrySlot.ISLAND -> islands[name] = text
                    JsonEntrySlot.STATS -> stats[name] = text
                }
            }
        }

        if (fileEntryCount == 0) {
            throw IOException("[${StorageErrorCode.IO_WRITE_FAILED}] Backup ZIP contains no readable entries")
        }

        val flatBundle = FullDataBackupBundle(
            schemaVersion = 1,
            statsFiles = stats,
            calibrationFiles = calib,
            islandOverrideFiles = islands,
            internalUserFiles = internal,
            customSequenceFiles = customSeq,
            blueprintFiles = blueprints,
        )
        FullDataBackupHelper.validateBundleEntries(flatBundle)

        val bundle = if (manifestText != null) {
            val decoded = try {
                AppJson.Lenient.decodeFromString(FullDataBackupBundle.serializer(), manifestText)
            } catch (e: Exception) {
                if (e is CancellationException) throw e
                throw IOException("[${StorageErrorCode.IO_WRITE_FAILED}] Invalid $ZIP_BUNDLE_ENTRY payload", e)
            }
            FullDataBackupHelper.validateBundleEntries(decoded)
            validateBundleSingleEntryLimits(decoded)
            mergeBundlesStrict(primary = decoded, secondary = flatBundle)
        } else {
            flatBundle
        }

        return FullDataZipArchive(
            configBackupJson = configBackupJson,
            payload = FullDataBackupPayload(
                bundle = bundle,
                calibrationImages = images,
                accountAvatars = avatars,
            ),
            hasBundleManifest = manifestText != null,
        )
    }

    /** 合并两份白名单数据包：不重叠路径全部保留，同路径内容完全一致去重，同路径内容不同显式抛错拒收。 */
    @Throws(IOException::class)
    fun mergeBundlesStrict(
        primary: FullDataBackupBundle,
        secondary: FullDataBackupBundle,
    ): FullDataBackupBundle = FullDataBackupBundle(
        schemaVersion = maxOf(primary.schemaVersion, secondary.schemaVersion),
        statsFiles = mergeMapStrict(primary.statsFiles, secondary.statsFiles, "statsFiles"),
        calibrationFiles = mergeMapStrict(primary.calibrationFiles, secondary.calibrationFiles, "calibrationFiles"),
        islandOverrideFiles = mergeMapStrict(primary.islandOverrideFiles, secondary.islandOverrideFiles, "islandOverrideFiles"),
        internalUserFiles = mergeMapStrict(primary.internalUserFiles, secondary.internalUserFiles, "internalUserFiles"),
        customSequenceFiles = mergeMapStrict(primary.customSequenceFiles, secondary.customSequenceFiles, "customSequenceFiles"),
        blueprintFiles = mergeMapStrict(primary.blueprintFiles, secondary.blueprintFiles, "blueprintFiles"),
    )

    @Throws(IOException::class)
    private fun mergeMapStrict(
        primary: Map<String, String>,
        secondary: Map<String, String>,
        category: String,
    ): Map<String, String> {
        if (primary.isEmpty()) return secondary
        if (secondary.isEmpty()) return primary
        val merged = LinkedHashMap<String, String>(primary.size + secondary.size)
        merged.putAll(primary)
        for ((rel, text) in secondary) {
            val existing = merged[rel]
            if (existing == null) {
                merged[rel] = text
            } else if (existing != text) {
                throw IOException(
                    "[${StorageErrorCode.IO_WRITE_FAILED}] Conflicting duplicate backup entry in $category: $rel",
                )
            }
        }
        return merged
    }

    @Throws(IOException::class)
    private fun validateBundleSingleEntryLimits(bundle: FullDataBackupBundle) {
        fun checkMap(entries: Map<String, String>) {
            for ((rel, text) in entries) {
                if (text.toByteArray(StandardCharsets.UTF_8).size > MAX_SINGLE_JSON_ENTRY_BYTES) {
                    throw BackupZipLimitException(
                        "[${StorageErrorCode.IO_WRITE_FAILED}] Manifest entry '$rel' exceeds single JSON limit ($MAX_SINGLE_JSON_ENTRY_BYTES bytes)",
                    )
                }
            }
        }
        checkMap(bundle.statsFiles)
        checkMap(bundle.calibrationFiles)
        checkMap(bundle.islandOverrideFiles)
        checkMap(bundle.internalUserFiles)
        checkMap(bundle.customSequenceFiles)
        checkMap(bundle.blueprintFiles)
    }

    private enum class JsonEntrySlot {
        CONFIG_BACKUP,
        BUNDLE_MANIFEST,
        INTERNAL,
        CUSTOM_SEQUENCE,
        BLUEPRINT,
        CALIBRATION,
        ISLAND,
        STATS,
    }

    @Throws(IOException::class)
    private fun validateRawDirectoryEntryName(rawName: String) {
        if ('\u0000' in rawName || rawName.contains("..") || rawName.startsWith("/") || rawName.contains('\\')) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Unsafe ZIP directory entry: $rawName")
        }
    }

    @Throws(IOException::class)
    private fun normalizeAndValidateFileEntryName(rawName: String): String {
        if (rawName.isBlank() || '\u0000' in rawName || rawName.contains('\\')) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Unsafe ZIP entry path: $rawName")
        }
        val normalized = rawName.removePrefix("./")
        if (normalized.isBlank() || normalized.contains("..") || normalized.startsWith("/")) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Unsafe ZIP entry path: $rawName")
        }
        return normalized
    }

    @Throws(IOException::class)
    private fun classifyAndValidateJsonEntry(name: String): JsonEntrySlot {
        if (name == ZIP_CONFIG_BACKUP_ENTRY) return JsonEntrySlot.CONFIG_BACKUP
        if (name == ZIP_BUNDLE_ENTRY) return JsonEntrySlot.BUNDLE_MANIFEST
        FullDataBackupHelper.assertNotSensitiveBackupPath(name)
        return when {
            name.startsWith(ZIP_INTERNAL_PREFIX) -> {
                FullDataBackupHelper.validateInternalUserRelPath(name.removePrefix(ZIP_INTERNAL_PREFIX))
                JsonEntrySlot.INTERNAL
            }
            name.startsWith(FullDataBackupHelper.CUSTOM_SEQUENCES_PREFIX) -> {
                FullDataBackupHelper.validateCustomSequenceRelPath(name)
                JsonEntrySlot.CUSTOM_SEQUENCE
            }
            name.startsWith(FullDataBackupAssets.BLUEPRINTS_PREFIX) -> {
                FullDataBackupAssets.validateBlueprintRelPath(name)
                JsonEntrySlot.BLUEPRINT
            }
            name == FullDataBackupHelper.CAST_CALIBRATION_REL || name.startsWith(FullDataBackupHelper.PROFILES_PREFIX) -> {
                FullDataBackupHelper.validateCalibrationRelPath(name)
                JsonEntrySlot.CALIBRATION
            }
            name.startsWith(FullDataBackupHelper.ISLANDS_PREFIX) -> {
                FullDataBackupHelper.validateIslandOverrideRelPath(name)
                JsonEntrySlot.ISLAND
            }
            else -> {
                FullDataBackupHelper.validateStatsRelPath(name)
                JsonEntrySlot.STATS
            }
        }
    }

    @Throws(IOException::class)
    private fun readBoundedEntryBytes(
        zis: ZipInputStream,
        entryName: String,
        buffer: ByteArray,
        maxEntryBytes: Int,
        currentTotalBytes: Long,
    ): ByteArray {
        val out = ByteArrayOutputStream()
        var entryBytes = 0
        var runningTotal = currentTotalBytes
        while (true) {
            val read = zis.read(buffer)
            if (read < 0) break
            entryBytes += read
            if (entryBytes > maxEntryBytes) {
                throw BackupZipLimitException(
                    "[${StorageErrorCode.IO_WRITE_FAILED}] Backup ZIP entry '$entryName' exceeds per-entry limit ($maxEntryBytes bytes)",
                )
            }
            runningTotal += read.toLong()
            if (runningTotal > MAX_ZIP_TOTAL_BYTES) {
                throw BackupZipLimitException(
                    "[${StorageErrorCode.IO_WRITE_FAILED}] Backup ZIP exceeds total uncompressed limit ($MAX_ZIP_TOTAL_BYTES bytes)",
                )
            }
            out.write(buffer, 0, read)
        }
        return out.toByteArray()
    }

    private fun writeBytesEntry(zos: ZipOutputStream, name: String, bytes: ByteArray) {
        val entry = ZipEntry(name)
        zos.putNextEntry(entry)
        zos.write(bytes)
        zos.closeEntry()
    }
}
