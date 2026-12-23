package io.github.huanxin886.petitmeow.core.crypto

import java.nio.charset.StandardCharsets
import java.util.Base64
import java.util.Locale

/** 热更新清单签名校验结果分类。 */
enum class ManifestSignatureOutcome {
    VERIFIED,
    SKIPPED_NO_TRUSTED_KEYS,
    SKIPPED_UNSIGNED_LOCAL,
    REJECTED_MISSING,
    REJECTED_UNSUPPORTED_ALG,
    REJECTED_UNKNOWN_KEY_ID,
    REJECTED_INVALID,
}

/** 配置热更清单 canonical payload 所需的单文件条目。 */
data class HotfixCanonicalFileEntry(
    val path: String,
    val size: Long,
    val sha256: String,
)

/** 模型热更清单 canonical payload 所需的单模型条目（故意不包含 `url`，允许镜像 CDN 改写下载链接）。 */
data class ModelCanonicalEntry(
    val id: String,
    val role: String,
    val group: String,
    val path: String,
    val precision: String,
    val version: String,
    val size: Long,
    val sha256: String,
    val minAgentAbiRev: Long,
    val assetName: String,
)

/** 公钥环严格解析结果：保留全部合法 32 字节公钥并记录所有非法项，供调用方 fail-closed 处理。 */
data class ParsedTrustedPublicKeys(
    val keys: Map<String, ByteArray>,
    val invalidEntries: List<String>,
) {
    val hasErrors: Boolean get() = invalidEntries.isNotEmpty()
}

/**
 * 热更新清单 Ed25519 验签策略与域分离确定性 Canonical Payload 构造器。
 *
 * 与 `scripts/sign_manifest.py` 保持 100% 逐字节一致：
 * - 禁止直接对原始 JSON 文本签名，避免 JSON 空白、字段顺序或镜像 CDN 改写 `url` 破坏验签；
 * - 任何字段含 `\n`、`\r`、`\t` 控制字符、列表项含 `,` 或空白、或清单内存在重复 `path` 时直接返回 `null` 拒绝走私；
 * - 所有字符串排序统一使用 Unicode 码位序（对齐 Python `str` 比较），避免 UTF-16 代理对排序差异。
 */
object HotfixManifestSignature {

    const val ALGORITHM_ED25519 = "ed25519"
    private const val DOMAIN_HOTFIX_V1 = "PETITMEOW-HOTFIX-V1"
    private const val DOMAIN_MODEL_MANIFEST_V1 = "PETITMEOW-MODEL-MANIFEST-V1"

    private val KEY_RING_SPLIT_REGEX = Regex("""[,;\r\n]+""")
    private val KEY_ID_REGEX = Regex("""^[A-Za-z0-9._-]+$""")
    private val HEX_64_REGEX = Regex("""^[0-9a-fA-F]{64}$""")
    private val HEX_128_REGEX = Regex("""^[0-9a-fA-F]{128}$""")
    private val BASE64_CHARS_REGEX = Regex("""^[A-Za-z0-9+/_-]+={0,2}$""")
    private val CODE_POINT_COMPARATOR = Comparator<String>(::compareByCodePoints)

    /** 按 Unicode 码位序比较字符串，确保与 Python 3 `str` 排序 100% 一致（含非 BMP 码位）。 */
    internal fun compareByCodePoints(a: String, b: String): Int {
        var i = 0
        var j = 0
        while (i < a.length && j < b.length) {
            val cpA = a.codePointAt(i)
            val cpB = b.codePointAt(j)
            if (cpA != cpB) return cpA.compareTo(cpB)
            i += Character.charCount(cpA)
            j += Character.charCount(cpB)
        }
        return (a.length - i).compareTo(b.length - j)
    }

    /**
     * 严格解析可信公钥环配置字符串，按逗号/分号/换行拆分 `keyId:base64OrHex`。
     * 合法项写入 [ParsedTrustedPublicKeys.keys]，格式非法项记入 [ParsedTrustedPublicKeys.invalidEntries]。
     */
    fun parseTrustedPublicKeysStrict(spec: String): ParsedTrustedPublicKeys {
        if (spec.isBlank()) return ParsedTrustedPublicKeys(emptyMap(), emptyList())
        val keys = LinkedHashMap<String, ByteArray>()
        val invalid = ArrayList<String>()
        for (rawEntry in KEY_RING_SPLIT_REGEX.split(spec)) {
            val token = rawEntry.trim()
            if (token.isEmpty()) continue
            val colonIdx = token.indexOf(':')
            if (colonIdx <= 0 || colonIdx >= token.lastIndex) {
                invalid += token.take(32)
                continue
            }
            val keyId = token.substring(0, colonIdx).trim()
            val encodedKey = token.substring(colonIdx + 1).trim()
            if (!KEY_ID_REGEX.matches(keyId)) {
                invalid += token.take(32)
                continue
            }
            val decoded = decodeFixedLengthBytes(encodedKey, Ed25519Verifier.PUBLIC_KEY_BYTES)
            if (decoded == null) {
                invalid += keyId
                continue
            }
            keys[keyId] = decoded
        }
        return ParsedTrustedPublicKeys(keys = keys, invalidEntries = invalid)
    }

    /**
     * 解析可信公钥环配置字符串（兼容接口，安全忽略非法项；安全门禁请优先使用 [parseTrustedPublicKeysStrict] 做 fail-closed 判定）。
     */
    fun parseTrustedPublicKeys(spec: String): Map<String, ByteArray> =
        parseTrustedPublicKeysStrict(spec).keys

    /** 解码 64 字节 Ed25519 签名（支持标准 Base64、URL-safe Base64 或 128 位十六进制）。 */
    fun decodeSignatureBytes(raw: String): ByteArray? =
        decodeFixedLengthBytes(raw.trim(), Ed25519Verifier.SIGNATURE_BYTES)

    /**
     * 构造配置热更 `hotfix.json` 的域分离确定性 Canonical Payload。
     * 任意字符串字段包含 `\n`、`\r`、`\t` 控制字符时返回 `null`。
     */
    fun buildHotfixCanonicalPayload(
        schemaVersion: Int,
        hotfixVersion: String,
        minAgentAbiRev: Long,
        requiredCustomActions: List<String>,
        requiredCustomRecognitions: List<String>,
        files: List<HotfixCanonicalFileEntry>,
    ): ByteArray? {
        if (hasForbiddenControlChar(hotfixVersion)) return null
        if (requiredCustomActions.any(::isInvalidCommaListItem)) return null
        if (requiredCustomRecognitions.any(::isInvalidCommaListItem)) return null
        val seenPaths = HashSet<String>(files.size)
        for (file in files) {
            if (hasForbiddenControlChar(file.path) || hasForbiddenControlChar(file.sha256)) return null
            if (!seenPaths.add(file.path)) return null
        }

        val sortedActions = requiredCustomActions.sortedWith(CODE_POINT_COMPARATOR)
        val sortedRecognitions = requiredCustomRecognitions.sortedWith(CODE_POINT_COMPARATOR)
        val sortedFiles = files.sortedWith(
            Comparator<HotfixCanonicalFileEntry> { a, b ->
                val byPath = compareByCodePoints(a.path, b.path)
                if (byPath != 0) return@Comparator byPath
                val bySize = a.size.compareTo(b.size)
                if (bySize != 0) return@Comparator bySize
                compareByCodePoints(a.sha256.lowercase(Locale.US), b.sha256.lowercase(Locale.US))
            },
        )

        val sb = StringBuilder(256)
        sb.append(DOMAIN_HOTFIX_V1).append('\n')
        sb.append(schemaVersion).append('\n')
        sb.append(hotfixVersion).append('\n')
        sb.append(minAgentAbiRev).append('\n')
        sb.append(sortedActions.joinToString(",")).append('\n')
        sb.append(sortedRecognitions.joinToString(",")).append('\n')
        for (file in sortedFiles) {
            sb.append(file.path).append('\t')
                .append(file.size).append('\t')
                .append(file.sha256.lowercase(Locale.US)).append('\n')
        }
        return sb.toString().toByteArray(StandardCharsets.UTF_8)
    }

    /**
     * 构造模型热更 `model-pack.json` / `petitmeow-models-manifest-v*.json` 的域分离确定性 Canonical Payload。
     * `url` 刻意不入签，确保镜像 CDN 改写下载地址不破坏签名；任意字符串字段含 `\n`/`\r`/`\t` 返回 `null`。
     */
    fun buildModelManifestCanonicalPayload(
        schemaVersion: Int,
        version: String,
        minAgentAbiRev: Long,
        scope: String,
        models: List<ModelCanonicalEntry>,
    ): ByteArray? {
        if (hasForbiddenControlChar(version) || hasForbiddenControlChar(scope)) return null
        val seenPaths = HashSet<String>(models.size)
        for (model in models) {
            if (hasForbiddenControlChar(model.id) ||
                hasForbiddenControlChar(model.role) ||
                hasForbiddenControlChar(model.group) ||
                hasForbiddenControlChar(model.path) ||
                hasForbiddenControlChar(model.precision) ||
                hasForbiddenControlChar(model.version) ||
                hasForbiddenControlChar(model.sha256) ||
                hasForbiddenControlChar(model.assetName)
            ) {
                return null
            }
            if (!seenPaths.add(model.path)) return null
        }

        val sortedModels = models.sortedWith(
            Comparator<ModelCanonicalEntry> { a, b ->
                var cmp = compareByCodePoints(a.path, b.path)
                if (cmp != 0) return@Comparator cmp
                cmp = compareByCodePoints(a.id, b.id)
                if (cmp != 0) return@Comparator cmp
                cmp = compareByCodePoints(a.version, b.version)
                if (cmp != 0) return@Comparator cmp
                compareByCodePoints(a.sha256.lowercase(Locale.US), b.sha256.lowercase(Locale.US))
            },
        )

        val sb = StringBuilder(512)
        sb.append(DOMAIN_MODEL_MANIFEST_V1).append('\n')
        sb.append(schemaVersion).append('\n')
        sb.append(version).append('\n')
        sb.append(minAgentAbiRev).append('\n')
        sb.append(scope).append('\n')
        for (model in sortedModels) {
            sb.append(model.id).append('\t')
                .append(model.role).append('\t')
                .append(model.group).append('\t')
                .append(model.path).append('\t')
                .append(model.precision).append('\t')
                .append(model.version).append('\t')
                .append(model.size).append('\t')
                .append(model.sha256.lowercase(Locale.US)).append('\t')
                .append(model.minAgentAbiRev).append('\t')
                .append(model.assetName).append('\n')
        }
        return sb.toString().toByteArray(StandardCharsets.UTF_8)
    }

    /**
     * 按来源策略校验热更清单签名：
     * - 未配置可信公钥环：`SKIPPED_NO_TRUSTED_KEYS`（向后兼容降级至 SHA-256）；
     * - 本地来源且无 `signature` 块：`SKIPPED_UNSIGNED_LOCAL`（向后兼容用户本地导入）；
     * - 本地来源带 `signature` 块或任意在线来源：严格校验算法、`key_id` 与 Ed25519 数学签名。
     */
    fun verifySignedPayload(
        payload: ByteArray?,
        alg: String?,
        keyId: String?,
        signatureValue: String?,
        hasSignatureBlock: Boolean,
        isLocalSource: Boolean,
        trustedKeys: Map<String, ByteArray>,
    ): ManifestSignatureOutcome {
        if (trustedKeys.isEmpty()) {
            return ManifestSignatureOutcome.SKIPPED_NO_TRUSTED_KEYS
        }
        if (!hasSignatureBlock) {
            return if (isLocalSource) {
                ManifestSignatureOutcome.SKIPPED_UNSIGNED_LOCAL
            } else {
                ManifestSignatureOutcome.REJECTED_MISSING
            }
        }
        if (alg?.trim()?.lowercase(Locale.US) != ALGORITHM_ED25519) {
            return ManifestSignatureOutcome.REJECTED_UNSUPPORTED_ALG
        }
        val resolvedKeyId = keyId?.trim().orEmpty()
        val publicKey = trustedKeys[resolvedKeyId]
            ?: return ManifestSignatureOutcome.REJECTED_UNKNOWN_KEY_ID
        if (payload == null) {
            return ManifestSignatureOutcome.REJECTED_INVALID
        }
        val sigBytes = signatureValue?.let(::decodeSignatureBytes)
            ?: return ManifestSignatureOutcome.REJECTED_INVALID
        return if (Ed25519Verifier.verify(publicKey, payload, sigBytes)) {
            ManifestSignatureOutcome.VERIFIED
        } else {
            ManifestSignatureOutcome.REJECTED_INVALID
        }
    }

    private fun isInvalidCommaListItem(value: String): Boolean =
        value.isBlank() || value.any { it == '\n' || it == '\r' || it == '\t' || it == ',' }

    private fun hasForbiddenControlChar(value: String): Boolean {
        for (ch in value) {
            if (ch == '\n' || ch == '\r' || ch == '\t') return true
        }
        return false
    }

    private fun decodeFixedLengthBytes(raw: String, expectedLength: Int): ByteArray? {
        if (raw.isEmpty()) return null
        val isHex = when (expectedLength) {
            Ed25519Verifier.PUBLIC_KEY_BYTES -> HEX_64_REGEX.matches(raw)
            Ed25519Verifier.SIGNATURE_BYTES -> HEX_128_REGEX.matches(raw)
            else -> false
        }
        if (isHex) {
            return decodeHex(raw)
        }
        if (!BASE64_CHARS_REGEX.matches(raw)) return null
        val standard = raw.replace('-', '+').replace('_', '/')
        val padded = when (standard.length % 4) {
            0 -> standard
            2 -> "$standard=="
            3 -> "$standard="
            else -> return null
        }
        val decoded = try {
            Base64.getDecoder().decode(padded)
        } catch (_: IllegalArgumentException) {
            return null
        }
        return decoded.takeIf { it.size == expectedLength }
    }

    private fun decodeHex(hex: String): ByteArray {
        val out = ByteArray(hex.length / 2)
        for (i in out.indices) {
            val hi = Character.digit(hex[i * 2], 16)
            val lo = Character.digit(hex[i * 2 + 1], 16)
            out[i] = ((hi shl 4) or lo).toByte()
        }
        return out
    }
}
