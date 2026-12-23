package com.aliothmoon.maafw.config.backup

import com.aliothmoon.maafw.blueprint.BlueprintPackStore
import com.aliothmoon.maafw.stats.AccountAvatarStore
import com.aliothmoon.maafw.stats.AccountScopedStats
import io.github.huanxin886.petitmeow.core.storage.StorageErrorCode
import io.github.huanxin886.petitmeow.core.storage.StorageLayout
import java.io.File
import java.io.FileInputStream
import java.io.IOException
import java.nio.charset.StandardCharsets
import java.util.Locale
import kotlin.coroutines.cancellation.CancellationException
import timber.log.Timber

/**
 * 全量用户数据备份载荷：结构化 JSON 文本包 + 独立存储的二进制实机框选 ROI 裁剪图与账号自定义头像。
 *
 * 二进制图片绝不以 Base64 塞入 JSON，也绝不经 UTF-8 字符串往返，避免体积膨胀与字节破坏。
 */
data class FullDataBackupPayload(
    val bundle: FullDataBackupBundle,
    /** 相对 `StorageLayout.externalRoot` 的白名单图片路径（`pi/overrides/images/...`）-> 原始二进制字节。 */
    val calibrationImages: Map<String, ByteArray> = emptyMap(),
    /** 相对 `StorageLayout.externalRoot` 的白名单账号头像路径（`account_stats/accounts/<acct_key>/avatar.png`）-> 原始 PNG 字节。 */
    val accountAvatars: Map<String, ByteArray> = emptyMap(),
) {
    val totalFileCount: Int
        get() = bundle.totalFileCount + calibrationImages.size + accountAvatars.size

    override fun equals(other: Any?): Boolean {
        if (this === other) return true
        if (other !is FullDataBackupPayload) return false
        if (bundle != other.bundle) return false
        if (calibrationImages.size != other.calibrationImages.size) return false
        if (accountAvatars.size != other.accountAvatars.size) return false
        val imagesEqual = calibrationImages.all { (path, bytes) ->
            other.calibrationImages[path]?.contentEquals(bytes) == true
        }
        if (!imagesEqual) return false
        return accountAvatars.all { (path, bytes) ->
            other.accountAvatars[path]?.contentEquals(bytes) == true
        }
    }

    override fun hashCode(): Int {
        var result = bundle.hashCode()
        var imagesHash = 0
        for ((path, bytes) in calibrationImages) {
            imagesHash += path.hashCode() xor bytes.contentHashCode()
        }
        result = 31 * result + imagesHash
        var avatarsHash = 0
        for ((path, bytes) in accountAvatars) {
            avatarsHash += path.hashCode() xor bytes.contentHashCode()
        }
        result = 31 * result + avatarsHash
        return result
    }
}

/**
 * 蓝图包 JSON（`pi/overrides/blueprints/`）与实机框选 ROI 裁剪图（`pi/overrides/images/`）
 * 的白名单采集、路径安全校验与文件头魔数校验器。
 */
internal object FullDataBackupAssets {

    const val BLUEPRINTS_PREFIX = "pi/overrides/blueprints/"
    const val BLUEPRINT_INDEX_REL = "${BLUEPRINTS_PREFIX}${BlueprintPackStore.FILE_INDEX}"
    const val BLUEPRINT_JOURNAL_REL = "${BLUEPRINTS_PREFIX}${BlueprintPackStore.FILE_JOURNAL}"
    const val CALIBRATION_IMAGES_PREFIX = "pi/overrides/images/"
    const val ACCOUNT_AVATARS_PREFIX = "account_stats/accounts/"

    /** 实机框选图片允许的最大子目录深度（相对 `pi/overrides/images/`，0 表示根目录直接存放文件）。 */
    const val MAX_IMAGE_DIR_DEPTH = 4
    const val MAX_SINGLE_JSON_ENTRY_BYTES = 4 * 1024 * 1024
    const val MAX_SINGLE_IMAGE_ENTRY_BYTES = 8 * 1024 * 1024
    const val MAX_SINGLE_AVATAR_ENTRY_BYTES = 2 * 1024 * 1024
    /** 采集侧图片总张数与总字节硬上限：超限立即显式抛异常，避免 OOM 或导出超限不可恢复的 ZIP。 */
    const val MAX_COLLECT_IMAGE_COUNT = 512
    const val MAX_COLLECT_IMAGE_TOTAL_BYTES = 48L * 1024L * 1024L
    const val MAX_COLLECT_AVATAR_COUNT = 64
    const val MAX_COLLECT_AVATAR_TOTAL_BYTES = 16L * 1024L * 1024L

    private val ALLOWED_IMAGE_EXTENSIONS = listOf(".png", ".jpg", ".jpeg", ".webp")
    private val SAFE_IMAGE_SEGMENT_REGEX = Regex("^[A-Za-z0-9_][A-Za-z0-9._-]{0,63}$")
    private val ACCOUNT_AVATAR_REL_PATH_REGEX =
        Regex("^account_stats/accounts/acct_[0-9a-f]{16}/${Regex.escape(AccountScopedStats.AVATAR_FILE_NAME)}$")

    private val PNG_MAGIC = byteArrayOf(
        0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
    )
    private val JPEG_MAGIC = byteArrayOf(
        0xFF.toByte(), 0xD8.toByte(), 0xFF.toByte(),
    )
    private val RIFF_MAGIC = byteArrayOf(0x52, 0x49, 0x46, 0x46)
    private val WEBP_MAGIC = byteArrayOf(0x57, 0x45, 0x42, 0x50)

    /**
     * 采集 `<extRootCanon>/pi/overrides/blueprints/` 下的合法蓝图 JSON：
     * - 统一基于已规范化的 [extRootCanon] 派生目录，防止 Android 根路径祖先符号链接（如 `/sdcard`）误杀合法文件；
     * - 纳入 `index.json` 与通过 [BlueprintPackStore.isSafePackId] 校验的 `<packId>.json`；
     * - 显式排除本机未确认施工防重锁 `journal.json`（跨设备恢复旧锁会导致目标设备误判未完成施工而卡死）；
     * - 拒绝根目录内部的符号链接、路径逃逸、敏感路径与超单条目上限文件。
     */
    @Throws(IOException::class)
    fun collectBlueprints(extRootCanon: File): Map<String, String> {
        val result = LinkedHashMap<String, String>()
        val blueprintsDir = StorageLayout(externalRoot = extRootCanon).blueprintsDir
        if (!blueprintsDir.isDirectory || !FullDataBackupHelper.isContainedNonSymlink(extRootCanon, blueprintsDir)) {
            return result
        }
        blueprintsDir.listFiles()
            .orEmpty()
            .sortedBy { it.name }
            .forEach { file ->
                if (!file.isFile) return@forEach
                val rel = "$BLUEPRINTS_PREFIX${file.name}"
                if (!isValidBlueprintRelPath(rel)) return@forEach
                if (!FullDataBackupHelper.isContainedNonSymlink(extRootCanon, file)) return@forEach
                val fileLen = file.length()
                if (fileLen <= 0L) return@forEach
                if (fileLen > MAX_SINGLE_JSON_ENTRY_BYTES.toLong()) {
                    throw BackupZipLimitException(
                        "[${StorageErrorCode.IO_WRITE_FAILED}] Blueprint file exceeds single-entry limit ($MAX_SINGLE_JSON_ENTRY_BYTES bytes): $rel",
                    )
                }
                val text = try {
                    file.readText(StandardCharsets.UTF_8)
                } catch (e: Exception) {
                    if (e is CancellationException) throw e
                    Timber.w(e, "Skipped unreadable blueprint file during backup collect: %s", rel)
                    null
                }
                if (!text.isNullOrBlank()) {
                    result[rel] = text
                }
            }
        return result
    }

    /**
     * 递归采集 `<extRootCanon>/pi/overrides/images/` 下全部合法子目录与二进制裁剪图：
     * - 统一基于 [extRootCanon] 派生路径，豁免根目录祖先软链、严格拦截根目录内部软链；
     * - 施加采集上限（张数 <= 512、单图 <= 8 MiB、总字节 <= 48 MiB），超限显式抛出 [BackupZipLimitException] 防止 OOM。
     */
    @Throws(IOException::class)
    fun collectCalibrationImages(extRootCanon: File): Map<String, ByteArray> {
        val result = LinkedHashMap<String, ByteArray>()
        val imagesDir = StorageLayout(externalRoot = extRootCanon).calibrationImagesDir
        if (!imagesDir.isDirectory || !FullDataBackupHelper.isContainedNonSymlink(extRootCanon, imagesDir)) {
            return result
        }
        val state = ImageCollectState()
        collectImagesRecursive(
            extRootCanon = extRootCanon,
            currentDir = imagesDir,
            relPrefix = "",
            dirDepth = 0,
            out = result,
            state = state,
        )
        return result
    }

    /**
     * 采集 `<extRootCanon>/account_stats/accounts/<acct_key>/avatar.png` 二进制头像：
     * - 仅纳入合法 `acct_<16hex>` 账号目录内的固定文件名 `avatar.png`；
     * - 校验非符号链接、PNG 文件头魔数与单图/总量硬上限，避免经 JSON/UTF-8 往返破坏二进制载荷。
     */
    @Throws(IOException::class)
    fun collectAccountAvatars(extRootCanon: File): Map<String, ByteArray> {
        val result = LinkedHashMap<String, ByteArray>()
        val accountsDir = StorageLayout(externalRoot = extRootCanon).accountsDir
        if (!accountsDir.isDirectory || !FullDataBackupHelper.isContainedNonSymlink(extRootCanon, accountsDir)) {
            return result
        }
        var totalBytes = 0L
        accountsDir.listFiles { f -> f.isDirectory && AccountScopedStats.isValidAccountKey(f.name) }
            .orEmpty()
            .sortedBy { it.name }
            .forEach { accountDir ->
                if (!FullDataBackupHelper.isContainedNonSymlink(extRootCanon, accountDir)) return@forEach
                val avatarFile = File(accountDir, AccountScopedStats.AVATAR_FILE_NAME)
                if (!avatarFile.isFile || !FullDataBackupHelper.isContainedNonSymlink(extRootCanon, avatarFile)) {
                    return@forEach
                }
                val rel = "$ACCOUNT_AVATARS_PREFIX${accountDir.name}/${AccountScopedStats.AVATAR_FILE_NAME}"
                val fileLen = avatarFile.length()
                if (fileLen <= 0L) return@forEach
                val header = readHeaderPrefix(avatarFile, maxBytes = AccountAvatarStore.PNG_IHDR_MIN_HEADER_BYTES)
                    ?: return@forEach
                if (!AccountAvatarStore.hasValidPngIhdrBytes(header)) {
                    Timber.w("Skipped account avatar with invalid PNG header/IHDR bounds during backup collect: %s", rel)
                    return@forEach
                }
                if (fileLen > MAX_SINGLE_AVATAR_ENTRY_BYTES.toLong()) {
                    throw BackupZipLimitException(
                        "[${StorageErrorCode.IO_WRITE_FAILED}] Account avatar exceeds single-entry limit ($MAX_SINGLE_AVATAR_ENTRY_BYTES bytes): $rel",
                    )
                }
                if (result.size >= MAX_COLLECT_AVATAR_COUNT) {
                    throw BackupZipLimitException(
                        "[${StorageErrorCode.IO_WRITE_FAILED}] Account avatar count exceeds backup limit ($MAX_COLLECT_AVATAR_COUNT)",
                    )
                }
                if (totalBytes + fileLen > MAX_COLLECT_AVATAR_TOTAL_BYTES) {
                    throw BackupZipLimitException(
                        "[${StorageErrorCode.IO_WRITE_FAILED}] Account avatars total size exceeds backup limit ($MAX_COLLECT_AVATAR_TOTAL_BYTES bytes)",
                    )
                }
                val bytes = try {
                    avatarFile.readBytes()
                } catch (e: Exception) {
                    if (e is CancellationException) throw e
                    Timber.w(e, "Skipped unreadable account avatar during backup collect: %s", rel)
                    null
                } ?: return@forEach
                if (bytes.size > MAX_SINGLE_AVATAR_ENTRY_BYTES || !AccountAvatarStore.hasValidPngIhdrBytes(bytes)) {
                    Timber.w("Skipped account avatar changed during backup collect: %s", rel)
                    return@forEach
                }
                if (totalBytes + bytes.size.toLong() > MAX_COLLECT_AVATAR_TOTAL_BYTES) {
                    throw BackupZipLimitException(
                        "[${StorageErrorCode.IO_WRITE_FAILED}] Account avatars total size exceeds backup limit ($MAX_COLLECT_AVATAR_TOTAL_BYTES bytes)",
                    )
                }
                totalBytes += bytes.size.toLong()
                result[rel] = bytes
            }
        return result
    }

    private class ImageCollectState(var totalBytes: Long = 0L)

    @Throws(IOException::class)
    private fun collectImagesRecursive(
        extRootCanon: File,
        currentDir: File,
        relPrefix: String,
        dirDepth: Int,
        out: MutableMap<String, ByteArray>,
        state: ImageCollectState,
    ) {
        val children = currentDir.listFiles().orEmpty().sortedBy { it.name }
        for (child in children) {
            if (!FullDataBackupHelper.isContainedNonSymlink(extRootCanon, child)) continue
            val segment = child.name
            if (!isSafeImageSegment(segment)) continue
            val subRel = if (relPrefix.isEmpty()) segment else "$relPrefix/$segment"
            val fullRel = "$CALIBRATION_IMAGES_PREFIX$subRel"
            if (child.isDirectory) {
                if (dirDepth < MAX_IMAGE_DIR_DEPTH && !FullDataBackupHelper.isSensitivePath(fullRel)) {
                    collectImagesRecursive(
                        extRootCanon = extRootCanon,
                        currentDir = child,
                        relPrefix = subRel,
                        dirDepth = dirDepth + 1,
                        out = out,
                        state = state,
                    )
                }
                continue
            }
            if (!child.isFile) continue
            if (!isValidCalibrationImageRelPath(fullRel)) continue
            val fileLen = child.length()
            if (fileLen <= 0L) continue
            // 先读前 12 字节核验真实图片魔数，再检查单图/总张数/总字节上限，避免伪装垃圾文件误触发超限也避免大文件 OOM
            val header = readHeaderPrefix(child, maxBytes = 12) ?: continue
            if (!hasValidImageMagic(fullRel, header)) {
                Timber.w("Skipped calibration image with mismatched magic header during backup collect: %s", fullRel)
                continue
            }
            if (fileLen > MAX_SINGLE_IMAGE_ENTRY_BYTES.toLong()) {
                throw BackupZipLimitException(
                    "[${StorageErrorCode.IO_WRITE_FAILED}] Calibration image exceeds single-entry limit ($MAX_SINGLE_IMAGE_ENTRY_BYTES bytes): $fullRel",
                )
            }
            if (out.size >= MAX_COLLECT_IMAGE_COUNT) {
                throw BackupZipLimitException(
                    "[${StorageErrorCode.IO_WRITE_FAILED}] Calibration image count exceeds backup limit ($MAX_COLLECT_IMAGE_COUNT)",
                )
            }
            if (state.totalBytes + fileLen > MAX_COLLECT_IMAGE_TOTAL_BYTES) {
                throw BackupZipLimitException(
                    "[${StorageErrorCode.IO_WRITE_FAILED}] Calibration images total size exceeds backup limit ($MAX_COLLECT_IMAGE_TOTAL_BYTES bytes)",
                )
            }
            val bytes = try {
                child.readBytes()
            } catch (e: Exception) {
                if (e is CancellationException) throw e
                Timber.w(e, "Skipped unreadable calibration image during backup collect: %s", fullRel)
                null
            } ?: continue
            if (bytes.size > MAX_SINGLE_IMAGE_ENTRY_BYTES || !hasValidImageMagic(fullRel, bytes)) {
                Timber.w("Skipped calibration image changed during backup collect: %s", fullRel)
                continue
            }
            if (state.totalBytes + bytes.size.toLong() > MAX_COLLECT_IMAGE_TOTAL_BYTES) {
                throw BackupZipLimitException(
                    "[${StorageErrorCode.IO_WRITE_FAILED}] Calibration images total size exceeds backup limit ($MAX_COLLECT_IMAGE_TOTAL_BYTES bytes)",
                )
            }
            state.totalBytes += bytes.size.toLong()
            out[fullRel] = bytes
        }
    }

    private fun readHeaderPrefix(file: File, maxBytes: Int): ByteArray? = try {
        FileInputStream(file).use { fis ->
            val buf = ByteArray(maxBytes)
            var offset = 0
            while (offset < maxBytes) {
                val n = fis.read(buf, offset, maxBytes - offset)
                if (n < 0) break
                offset += n
            }
            if (offset == buf.size) buf else buf.copyOf(offset)
        }
    } catch (e: Exception) {
        if (e is CancellationException) throw e
        Timber.w(e, "Skipped unreadable calibration image header during backup collect: %s", file.name)
        null
    }

    fun isValidBlueprintRelPath(rel: String): Boolean = try {
        validateBlueprintRelPath(rel)
        true
    } catch (_: IOException) {
        false
    }

    /** 严格校验蓝图相对路径：仅允许 `index.json` 与安全 `<packId>.json`，显式拒绝 `journal.json` 与含 UID 的 ID。 */
    @Throws(IOException::class)
    fun validateBlueprintRelPath(rel: String) {
        if (rel.isBlank() || '\u0000' in rel || rel.contains("..") || rel.startsWith("/") || rel.contains('\\')) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Unsafe blueprint backup path: $rel")
        }
        FullDataBackupHelper.assertNotSensitiveBackupPath(rel)
        if (!rel.startsWith(BLUEPRINTS_PREFIX)) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Disallowed blueprint backup path: $rel")
        }
        val fileName = rel.removePrefix(BLUEPRINTS_PREFIX)
        if (fileName.isEmpty() || '/' in fileName) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Disallowed nested blueprint backup path: $rel")
        }
        // 显式排除本机施工防重锁 journal.json，防止跨设备恢复旧锁导致目标设备施工状态卡死
        if (fileName.equals(BlueprintPackStore.FILE_JOURNAL, ignoreCase = true)) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Local blueprint execution journal must not be backed up or restored: $rel")
        }
        if (fileName == BlueprintPackStore.FILE_INDEX) return
        if (!fileName.endsWith(".json")) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Disallowed blueprint file extension: $rel")
        }
        val packId = fileName.removeSuffix(".json")
        if (packId.equals("index", ignoreCase = true) ||
            packId.equals("journal", ignoreCase = true) ||
            !BlueprintPackStore.isSafePackId(packId)
        ) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Unsafe blueprint packId rejected: $rel")
        }
    }

    fun isValidCalibrationImageRelPath(rel: String): Boolean = try {
        validateCalibrationImageRelPath(rel)
        true
    } catch (_: IOException) {
        false
    }

    /** 严格校验实机框选图片白名单路径：前缀、逐段字符、目录深度 <= 4、扩展名白名单与敏感路径拦截。 */
    @Throws(IOException::class)
    fun validateCalibrationImageRelPath(rel: String) {
        if (rel.isBlank() || '\u0000' in rel || rel.contains("..") || rel.startsWith("/") || rel.contains('\\')) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Unsafe calibration image path: $rel")
        }
        FullDataBackupHelper.assertNotSensitiveBackupPath(rel)
        if (!rel.startsWith(CALIBRATION_IMAGES_PREFIX)) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Disallowed calibration image prefix: $rel")
        }
        val subPath = rel.removePrefix(CALIBRATION_IMAGES_PREFIX)
        if (subPath.isEmpty() || subPath.endsWith("/")) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Empty calibration image path: $rel")
        }
        val segments = subPath.split('/')
        val dirDepth = segments.size - 1
        if (dirDepth > MAX_IMAGE_DIR_DEPTH) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Calibration image directory depth exceeds limit ($MAX_IMAGE_DIR_DEPTH): $rel")
        }
        for (segment in segments) {
            if (!isSafeImageSegment(segment)) {
                throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Unsafe calibration image path segment '$segment': $rel")
            }
        }
        val fileNameLower = segments.last().lowercase(Locale.ROOT)
        val matchedExt = ALLOWED_IMAGE_EXTENSIONS.firstOrNull { fileNameLower.endsWith(it) }
            ?: throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Disallowed calibration image extension: $rel")
        if (fileNameLower.length <= matchedExt.length) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Calibration image file name missing stem: $rel")
        }
    }

    /** 校验二进制图片载荷非空、不超单图上限且文件头魔数与扩展名一致，拒绝伪装扩展名。 */
    @Throws(IOException::class)
    fun validateCalibrationImagePayload(rel: String, bytes: ByteArray) {
        if (bytes.isEmpty()) {
            throw IOException("[${StorageErrorCode.IO_WRITE_FAILED}] Empty calibration image payload rejected: $rel")
        }
        if (bytes.size > MAX_SINGLE_IMAGE_ENTRY_BYTES) {
            throw BackupZipLimitException(
                "[${StorageErrorCode.IO_WRITE_FAILED}] Calibration image exceeds single-entry limit ($MAX_SINGLE_IMAGE_ENTRY_BYTES bytes): $rel",
            )
        }
        if (!hasValidImageMagic(rel, bytes)) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Calibration image magic header does not match extension: $rel")
        }
    }

    fun isAccountAvatarRelPath(rel: String): Boolean =
        ACCOUNT_AVATAR_REL_PATH_REGEX.matches(rel)

    /** 严格校验账号自定义头像相对路径：仅放行 `account_stats/accounts/acct_<16hex>/avatar.png`。 */
    @Throws(IOException::class)
    fun validateAccountAvatarRelPath(rel: String) {
        if (rel.isBlank() || '\u0000' in rel || rel.contains("..") || rel.startsWith("/") || rel.contains('\\')) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Unsafe account avatar backup path: $rel")
        }
        FullDataBackupHelper.assertNotSensitiveBackupPath(rel)
        if (!ACCOUNT_AVATAR_REL_PATH_REGEX.matches(rel)) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Disallowed account avatar backup path: $rel")
        }
    }

    /** 校验账号头像 PNG 载荷非空、不超单图上限、文件头符合 PNG 魔数且 IHDR 尺寸在安全上限内（防解压炸弹）。 */
    @Throws(IOException::class)
    fun validateAccountAvatarPayload(rel: String, bytes: ByteArray) {
        if (bytes.isEmpty()) {
            throw IOException("[${StorageErrorCode.IO_WRITE_FAILED}] Empty account avatar payload rejected: $rel")
        }
        if (bytes.size > MAX_SINGLE_AVATAR_ENTRY_BYTES) {
            throw BackupZipLimitException(
                "[${StorageErrorCode.IO_WRITE_FAILED}] Account avatar exceeds single-entry limit ($MAX_SINGLE_AVATAR_ENTRY_BYTES bytes): $rel",
            )
        }
        if (!hasValidImageMagic(rel, bytes) || !AccountAvatarStore.hasValidPngIhdrBytes(bytes)) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Account avatar PNG header or IHDR bounds invalid: $rel")
        }
    }

    /** 按扩展名核对真实二进制文件头魔数（PNG / JPEG / WebP），拒绝伪造扩展名或文本文件伪装图片。 */
    fun hasValidImageMagic(rel: String, bytes: ByteArray): Boolean {
        val lower = rel.lowercase(Locale.ROOT)
        return when {
            lower.endsWith(".png") -> matchesPrefix(bytes, 0, PNG_MAGIC)
            lower.endsWith(".jpg") || lower.endsWith(".jpeg") -> matchesPrefix(bytes, 0, JPEG_MAGIC)
            lower.endsWith(".webp") -> bytes.size >= 12 &&
                matchesPrefix(bytes, 0, RIFF_MAGIC) &&
                matchesPrefix(bytes, 8, WEBP_MAGIC)
            else -> false
        }
    }

    private fun isSafeImageSegment(segment: String): Boolean {
        if (segment.isEmpty() || segment == "." || segment == ".." || ".." in segment) return false
        return SAFE_IMAGE_SEGMENT_REGEX.matches(segment)
    }

    private fun matchesPrefix(bytes: ByteArray, offset: Int, expected: ByteArray): Boolean {
        if (bytes.size < offset + expected.size) return false
        for (i in expected.indices) {
            if (bytes[offset + i] != expected[i]) return false
        }
        return true
    }
}
