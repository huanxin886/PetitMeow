package com.aliothmoon.maafw.project

import com.aliothmoon.maafw.BuildConfig
import io.github.huanxin886.petitmeow.core.crypto.HotfixManifestSignature
import io.github.huanxin886.petitmeow.core.crypto.ManifestSignatureOutcome
import io.github.huanxin886.petitmeow.core.crypto.ModelCanonicalEntry
import timber.log.Timber
import java.io.File
import java.nio.ByteBuffer
import java.nio.charset.CodingErrorAction
import java.nio.file.Files
import java.util.Locale

/**
 * ONNX 模型热更四重安全门禁（对齐 C++ `agent/src/perception/onnx/model_probe.cpp`）：
 * 1. 相对路径强白名单：仅放行 `model/<safe-subpath>.onnx` 与 `model/ocr/keys.txt`，拦截 `..`、符号链接与非模型扩展名；
 * 2. ONNX ModelProto 头部校验（拒绝 `"BM"` 标准 BMP 伪装头 + 校验顶层规范 varint tag）；`keys.txt` 校验非空合法 UTF-8；
 * 3. 强制 SHA-256 校验（在线来源与 `model-pack.json` 必须匹配 64 位小写 hex）；
 * 4. `min_agent_abi_rev <= currentAgentAbiRev` ABI 兼容校验。
 */
internal object ModelHotfixSecurityGates {

    private const val HEADER_PROBE_BYTES = 64

    /** `model/ocr/keys.txt` 独立体积上限（4 MiB），严禁复用 128 MiB 单模型上限导致整块解码 OOM。 */
    const val MAX_OCR_KEYS_BYTES = ModelHotfixConstants.MAX_OCR_KEYS_BYTES

    /**
     * 校验 `model-pack.json` 或远端 `petitmeow-models-manifest-v*.json` 的 Ed25519 非对称数字签名。
     * - 仅当公钥环为空白时允许打印 `Timber.w` 降级日志并回退至 SHA-256；非空但格式非法必须 fail-closed 拒收；
     * - 在线来源必须携带可信签名（含缺失 `model-pack.json` 的裸 zip 均拒收，防止删清单降级绕过）；
     * - 本地来源无签名时向后兼容放行，但若携带签名块则严格验签。
     */
    fun verifyManifestSignature(
        manifest: ModelPackManifest?,
        source: HotfixSource,
        trustedPublicKeysSpec: String = BuildConfig.HOTFIX_ED25519_PUBLIC_KEYS,
    ) {
        if (trustedPublicKeysSpec.isBlank()) {
            Timber.w("Model hotfix Ed25519 trusted public keys not configured; falling back to SHA-256 verification only")
            return
        }
        val parsedKeys = HotfixManifestSignature.parseTrustedPublicKeysStrict(trustedPublicKeysSpec)
        if (parsedKeys.keys.isEmpty() || parsedKeys.hasErrors) {
            Timber.e(
                "Model hotfix Ed25519 trusted public key ring is malformed (valid=%d, invalid=%d); failing closed",
                parsedKeys.keys.size,
                parsedKeys.invalidEntries.size,
            )
            throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.SIGNATURE_INVALID,
                "Malformed Ed25519 trusted public key ring configuration",
            )
        }
        val sig = manifest?.signature
        val payload = manifest?.let {
            HotfixManifestSignature.buildModelManifestCanonicalPayload(
                schemaVersion = it.schemaVersion,
                version = it.version,
                minAgentAbiRev = it.minAgentAbiRev,
                scope = it.scope,
                models = it.models.map { m ->
                    ModelCanonicalEntry(
                        id = m.id,
                        role = m.role,
                        group = m.group,
                        path = m.path,
                        precision = m.precision,
                        version = m.version,
                        size = m.size,
                        sha256 = m.sha256,
                        minAgentAbiRev = m.minAgentAbiRev,
                        assetName = m.assetName.orEmpty(),
                    )
                },
            )
        }
        val outcome = HotfixManifestSignature.verifySignedPayload(
            payload = payload,
            alg = sig?.alg,
            keyId = sig?.keyId,
            signatureValue = sig?.value,
            hasSignatureBlock = sig != null,
            isLocalSource = source == HotfixSource.LOCAL_ZIP,
            trustedKeys = parsedKeys.keys,
        )
        when (outcome) {
            ManifestSignatureOutcome.VERIFIED,
            ManifestSignatureOutcome.SKIPPED_UNSIGNED_LOCAL,
            ManifestSignatureOutcome.SKIPPED_NO_TRUSTED_KEYS,
            -> Unit

            ManifestSignatureOutcome.REJECTED_MISSING -> throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.SIGNATURE_MISSING,
                "Online model hotfix manifest is missing a required Ed25519 signature",
            )

            ManifestSignatureOutcome.REJECTED_UNSUPPORTED_ALG -> throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.SIGNATURE_INVALID,
                "Unsupported model manifest signature algorithm: ${sig?.alg.orEmpty()}",
            )

            ManifestSignatureOutcome.REJECTED_UNKNOWN_KEY_ID -> throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.SIGNATURE_INVALID,
                "Model manifest signed by untrusted key_id: ${sig?.keyId.orEmpty()}",
            )

            ManifestSignatureOutcome.REJECTED_INVALID -> throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.SIGNATURE_INVALID,
                "Model manifest Ed25519 signature verification failed",
            )
        }
    }

    /** 校验模型包内层清单版本号与预期在线候选版本匹配，防止重放旧签包降级。 */
    fun verifyExpectedVersion(expectedVersion: String?, actualVersion: String) {
        val expected = expectedVersion?.trim()?.takeIf(String::isNotEmpty) ?: return
        if (!HotfixSecurityGates.hotfixVersionsMatch(expected, actualVersion)) {
            throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.INVALID_MANIFEST,
                "Model pack manifest version mismatch (possible replay): expected=$expected actual=$actualVersion",
            )
        }
    }

    fun validateExpectedArchiveSha256(expectedRaw: String?, requireDigest: Boolean): String? {
        if (expectedRaw.isNullOrBlank()) {
            if (requireDigest) {
                throw ModelHotfixValidationException(
                    ModelHotfixRejectionCode.SHA256_MISSING,
                    "Expected archive SHA-256 digest is required for online model pack installation",
                )
            }
            return null
        }
        return HotfixSecurityGates.normalizeSha256(expectedRaw)
            ?: throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.SHA256_MISMATCH,
                "Expected archive SHA-256 is not valid 64-hex",
            )
    }

    fun sanitizeAllowedModelPath(rawPath: String): String {
        val clean = try {
            ZipSafety.sanitizeEntryName(rawPath)
        } catch (e: UnsafeZipEntryException) {
            throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.INVALID_RELATIVE_PATH,
                "Unsafe model path rejected: $rawPath",
                e,
            )
        }
        if (clean == ModelHotfixConstants.OCR_KEYS_RELATIVE_PATH) {
            return clean
        }
        if (!clean.startsWith("model/")) {
            throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.INVALID_RELATIVE_PATH,
                "Model path must be under model/: $clean",
            )
        }
        val lower = clean.lowercase(Locale.US)
        if (!lower.endsWith(".onnx")) {
            val ext = clean.substringAfterLast('.', missingDelimiterValue = "").lowercase(Locale.US)
            throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.FORBIDDEN_FILE_TYPE,
                "Only .onnx models and model/ocr/keys.txt are allowed (got '.$ext'): $clean",
            )
        }
        val fileName = clean.substringAfterLast('/')
        if (fileName.length <= ".onnx".length) {
            throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.INVALID_RELATIVE_PATH,
                "Invalid model file name: $clean",
            )
        }
        return clean
    }

    fun validateModelPayloadFile(file: File, relativePath: String, maxBytes: Long) {
        if (!file.isFile || isSymlink(file)) {
            throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.MODEL_FILE_MISSING,
                "Model payload is missing or symbolic link: $relativePath",
            )
        }
        val isOcrKeys = relativePath == ModelHotfixConstants.OCR_KEYS_RELATIVE_PATH
        val effectiveMaxBytes = if (isOcrKeys) minOf(maxBytes, MAX_OCR_KEYS_BYTES) else maxBytes
        val fileSize = file.length()
        if (fileSize <= 0L || fileSize > effectiveMaxBytes) {
            val code = if (isOcrKeys) {
                ModelHotfixRejectionCode.INVALID_KEYS_FILE
            } else {
                ModelHotfixRejectionCode.INVALID_ONNX_HEADER
            }
            throw ModelHotfixValidationException(
                code,
                "Model file size out of bounds ($fileSize bytes, max=$effectiveMaxBytes): $relativePath",
            )
        }
        if (isOcrKeys) {
            validateOcrKeysFile(file)
            return
        }
        val probeLen = minOf(fileSize, HEADER_PROBE_BYTES.toLong()).toInt()
        val header = ByteArray(probeLen)
        val actualRead = file.inputStream().use { it.read(header) }
        if (actualRead < 2 || !hasOnnxModelProtoMagic(header, actualRead, fileSize)) {
            throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.INVALID_ONNX_HEADER,
                "Invalid ONNX ModelProto header (or disguised BMP/corrupt binary): $relativePath",
            )
        }
    }

    fun hasOnnxModelProtoMagic(data: ByteArray, len: Int, totalFileBytes: Long): Boolean {
        if (len < 2 || totalFileBytes < len.toLong()) return false
        if (isCanonicalBmpHeader(data, len, totalFileBytes)) return false

        val posRef = IntArray(1)
        val tag = readProtobufVarint(data, len, posRef) ?: return false
        val tagBytes = posRef[0]
        val wireType = (tag and 0x07UL).toInt()
        val fieldNum = (tag shr 3).toLong()

        val knownField = when {
            wireType == 0 && tagBytes == 1 -> fieldNum == 1L || fieldNum == 5L
            wireType == 2 && tagBytes == 1 -> fieldNum in setOf(2L, 3L, 4L, 6L, 7L, 8L, 14L)
            wireType == 2 && tagBytes == 2 -> fieldNum in setOf(20L, 25L, 26L)
            else -> false
        }
        if (!knownField) return false

        val payloadVarint = readProtobufVarint(data, len, posRef) ?: return false
        if (wireType == 0) {
            return if (fieldNum == 1L) payloadVarint in 1UL..1000UL else true
        }
        val remaining = (totalFileBytes - posRef[0].toLong()).toULong()
        return payloadVarint <= remaining
    }

    fun verifyOptionalArchiveSha256(
        actualSha: String,
        expectedRaw: String?,
        requireDigest: Boolean = false,
    ) {
        val expected = validateExpectedArchiveSha256(expectedRaw, requireDigest) ?: return
        if (actualSha != expected) {
            throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.SHA256_MISMATCH,
                "Model pack archive SHA-256 mismatch: expected=$expected actual=$actualSha",
            )
        }
    }

    fun verifyFileSha256(
        actualSha: String,
        expectedRaw: String?,
        requireDigest: Boolean,
        label: String,
    ) {
        if (expectedRaw.isNullOrBlank()) {
            if (requireDigest) {
                throw ModelHotfixValidationException(
                    ModelHotfixRejectionCode.SHA256_MISSING,
                    "Expected SHA-256 digest is required for $label",
                )
            }
            return
        }
        val expected = HotfixSecurityGates.normalizeSha256(expectedRaw)
            ?: throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.SHA256_MISMATCH,
                "Invalid SHA-256 format for $label",
            )
        if (actualSha != expected) {
            throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.SHA256_MISMATCH,
                "Model SHA-256 mismatch for $label: expected=$expected actual=$actualSha",
            )
        }
    }

    private fun isCanonicalBmpHeader(data: ByteArray, len: Int, totalFileBytes: Long): Boolean {
        if (len < 10 || totalFileBytes < 14L) return false
        if ((data[0].toInt() and 0xFF) != 0x42 || (data[1].toInt() and 0xFF) != 0x4D) return false
        val bmpSize = ((data[2].toInt() and 0xFF).toLong()) or
            ((data[3].toInt() and 0xFF).toLong() shl 8) or
            ((data[4].toInt() and 0xFF).toLong() shl 16) or
            ((data[5].toInt() and 0xFF).toLong() shl 24)
        val reservedZero = data[6].toInt() == 0 && data[7].toInt() == 0 && data[8].toInt() == 0 && data[9].toInt() == 0
        return reservedZero && bmpSize == totalFileBytes
    }

    private fun readProtobufVarint(data: ByteArray, len: Int, posRef: IntArray): ULong? {
        var out = 0UL
        for (i in 0 until 10) {
            val pos = posRef[0]
            if (pos >= len) return null
            val byteVal = data[pos].toInt() and 0xFF
            posRef[0] = pos + 1
            if (i == 9 && byteVal > 0x01) return null
            out = out or ((byteVal and 0x7F).toULong() shl (i * 7))
            if ((byteVal and 0x80) == 0) return out
        }
        return null
    }

    private fun validateOcrKeysFile(file: File) {
        val bytes = file.readBytes()
        if (bytes.isEmpty()) {
            throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.INVALID_KEYS_FILE,
                "OCR keys.txt must not be empty",
            )
        }
        val decoded = try {
            Charsets.UTF_8.newDecoder()
                .onMalformedInput(CodingErrorAction.REPORT)
                .onUnmappableCharacter(CodingErrorAction.REPORT)
                .decode(ByteBuffer.wrap(bytes))
                .toString()
        } catch (e: Exception) {
            throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.INVALID_KEYS_FILE,
                "OCR keys.txt is not valid UTF-8: ${e.message}",
                e,
            )
        }
        if (decoded.isBlank()) {
            throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.INVALID_KEYS_FILE,
                "OCR keys.txt contains no usable dictionary lines",
            )
        }
    }

    private fun isSymlink(file: File): Boolean =
        runCatching { Files.isSymbolicLink(file.toPath()) }.getOrDefault(false)
}
