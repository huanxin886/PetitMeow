package com.aliothmoon.maafw.project

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.update.UpdateVersion
import io.github.huanxin886.petitmeow.core.crypto.HotfixCanonicalFileEntry
import io.github.huanxin886.petitmeow.core.crypto.HotfixManifestSignature
import io.github.huanxin886.petitmeow.core.crypto.ManifestSignatureOutcome
import io.github.huanxin886.petitmeow.core.crypto.normalizeSha256Hex
import io.github.huanxin886.petitmeow.core.json.AppJson
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonElement
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import timber.log.Timber
import java.io.File
import java.nio.file.Files
import java.util.Locale

/**
 * 轻量热更补丁包安装前五重门禁校验器（Gate 2–5；Gate 1 Zip-Slip 由 [ZipSafety.extractSafely] 在解压期强制执行）：
 * - Gate 2：禁止 `.so`/`.dex`/`.jar`/`.apk`/`.exe`/`.sh`/`.bat`/`.cmd`/`.ps1`/`.onnx` 及符号链接混入热更层；
 * - Gate 3：全包 SHA-256 与 `hotfix.json` 逐文件存在性、大小及 SHA-256 一致性校验（向后兼容无 `hotfix.json` 的 `*-lite.zip`）；
 * - Gate 4：`min_agent_abi_rev <= currentAgentAbiRev` 与 `required_custom_actions`/`required_custom_recognitions` 白名单校验；
 * - Gate 5：`interface.json` 必须为 PI V2 合法 JSON，且通过外链与 `telemetry.sentry.dsn` 白名单校验（零截图采样率）。
 */
internal object HotfixSecurityGates {

    private val HTTP_URL_REGEX = Regex("""https?://""", RegexOption.IGNORE_CASE)
    private val GITHUB_URL_REGEX = Regex("""^https://github\.com/[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$""")
    private val SENTRY_DSN_REGEX = Regex(
        """^https://(pmk_[0-9a-f]{32}|[0-9a-fA-F]{16,64})@([A-Za-z0-9._-]+)(?::(\d+))?/(\d+)$""",
    )
    private val PRIVATE_172_REGEX = Regex("""^172\.(1[6-9]|2\d|3[01])\.""")
    private val CGNAT_100_REGEX = Regex("""^100\.(6[4-9]|[7-9]\d|1[01]\d|12[0-7])\.""")

    fun normalizeSha256(raw: String?): String? = normalizeSha256Hex(raw)

    fun validateExpectedDigestSyntax(expectedRaw: String?, requireDigest: Boolean): String? {
        if (expectedRaw.isNullOrBlank()) {
            if (requireDigest) {
                throw HotfixValidationException(
                    HotfixRejectionCode.ARCHIVE_SHA256_MISSING,
                    "Expected SHA-256 digest is required for online hotfix installation",
                )
            }
            return null
        }
        return normalizeSha256(expectedRaw) ?: throw HotfixValidationException(
            HotfixRejectionCode.ARCHIVE_SHA256_MISMATCH,
            "Expected archive SHA-256 is not a valid 64-hex digest",
        )
    }

    fun verifyArchiveSha256(
        actualSha256: String,
        expectedRaw: String?,
        requireDigest: Boolean,
    ) {
        val expected = validateExpectedDigestSyntax(expectedRaw, requireDigest) ?: return
        if (actualSha256 != expected) {
            throw HotfixValidationException(
                HotfixRejectionCode.ARCHIVE_SHA256_MISMATCH,
                "Hotfix archive SHA-256 mismatch: expected=$expected actual=$actualSha256",
            )
        }
    }

    /** Gate 2：扫描 staging 负载树，拒绝符号链接、路径逃逸及所有禁止扩展名，并计算每个文件的真实 SHA-256。 */
    fun scanAndValidatePayloadFiles(payloadRoot: File): List<HotfixFileEntry> {
        val rootCanon = payloadRoot.canonicalFile
        val rootPrefix = rootCanon.path.trimEnd(File.separatorChar) + File.separatorChar
        val result = ArrayList<HotfixFileEntry>()

        for (file in rootCanon.walkTopDown()) {
            if (file == rootCanon) continue
            if (runCatching { Files.isSymbolicLink(file.toPath()) }.getOrDefault(false)) {
                throw HotfixValidationException(
                    HotfixRejectionCode.UNSAFE_ZIP_ENTRY,
                    "Symbolic link rejected in hotfix archive: ${file.name}",
                )
            }
            if (!file.isFile) continue
            val canon = file.canonicalFile
            if (!canon.path.startsWith(rootPrefix)) {
                throw HotfixValidationException(
                    HotfixRejectionCode.UNSAFE_ZIP_ENTRY,
                    "File escapes hotfix staging root: ${file.name}",
                )
            }
            val rel = canon.relativeTo(rootCanon).invariantSeparatorsPath
            val ext = file.name.substringAfterLast('.', missingDelimiterValue = "").lowercase(Locale.US)
            if (ext in HotfixConstants.FORBIDDEN_EXTENSIONS) {
                throw HotfixValidationException(
                    HotfixRejectionCode.FORBIDDEN_FILE_TYPE,
                    "Forbidden file extension '.$ext' in hotfix overlay: $rel",
                )
            }
            val (size, sha) = PiManifest.sha256OfFile(canon)
            result += HotfixFileEntry(path = rel, size = size, sha256 = sha)
        }
        return result.sortedBy { it.path }
    }

    /**
     * 语义比对预期热更版本与清单内声明版本（封堵旧签包重放降级）：
     * 优先使用 [UpdateVersion.parse] 做 SemVer 相等与 buildMetadata 一致性比对；非 SemVer 时去前导 `v` 原文比对。
     */
    fun hotfixVersionsMatch(expected: String, actual: String): Boolean {
        val expClean = expected.trim()
        val actClean = actual.trim()
        if (expClean.isEmpty() || actClean.isEmpty()) return false
        val parsedExp = UpdateVersion.parse(expClean)
        val parsedAct = UpdateVersion.parse(actClean)
        if (parsedExp != null && parsedAct != null) {
            return parsedExp == parsedAct && parsedExp.buildMetadata == parsedAct.buildMetadata
        }
        val stripV = { s: String -> if (s.startsWith("v", ignoreCase = true)) s.substring(1) else s }
        return stripV(expClean) == stripV(actClean)
    }

    /** 校验内层清单版本与在线下载预期版本一致，不匹配则拒绝安装（防止攻击者重放旧版已签名补丁包）。 */
    fun verifyExpectedVersion(expectedVersion: String?, actualVersion: String) {
        val expected = expectedVersion?.trim()?.takeIf(String::isNotEmpty) ?: return
        if (!hotfixVersionsMatch(expected, actualVersion)) {
            throw HotfixValidationException(
                HotfixRejectionCode.INVALID_MANIFEST,
                "Hotfix manifest version mismatch (possible replay): expected=$expected actual=$actualVersion",
            )
        }
    }

    /**
     * 校验 `hotfix.json` 的 Ed25519 非对称数字签名。
     * - 仅当公钥环为空白时允许打印降级警告并回退至 SHA-256；非空但格式非法必须 fail-closed 拒收；
     * - 在线来源（含缺失 `hotfix.json` 的 `*-lite.zip` 回退路径）必须携带可信签名，否则直接拒收；
     * - 本地导入无签名块时放行兼容，但若携带签名块则严格验签，篡改必拒。
     */
    fun verifyManifestSignature(
        manifest: HotfixPackageManifest?,
        source: HotfixSource,
        trustedPublicKeysSpec: String = BuildConfig.HOTFIX_ED25519_PUBLIC_KEYS,
    ) {
        if (trustedPublicKeysSpec.isBlank()) {
            Timber.w("Hotfix Ed25519 trusted public keys not configured; falling back to SHA-256 verification only")
            return
        }
        val parsedKeys = HotfixManifestSignature.parseTrustedPublicKeysStrict(trustedPublicKeysSpec)
        if (parsedKeys.keys.isEmpty() || parsedKeys.hasErrors) {
            Timber.e(
                "Hotfix Ed25519 trusted public key ring is malformed (valid=%d, invalid=%d); failing closed",
                parsedKeys.keys.size,
                parsedKeys.invalidEntries.size,
            )
            throw HotfixValidationException(
                HotfixRejectionCode.SIGNATURE_INVALID,
                "Malformed Ed25519 trusted public key ring configuration",
            )
        }
        val sig = manifest?.signature
        val payload = manifest?.let {
            HotfixManifestSignature.buildHotfixCanonicalPayload(
                schemaVersion = it.schemaVersion,
                hotfixVersion = it.hotfixVersion,
                minAgentAbiRev = it.minAgentAbiRev,
                requiredCustomActions = it.requiredCustomActions,
                requiredCustomRecognitions = it.requiredCustomRecognitions,
                files = it.files.map { f -> HotfixCanonicalFileEntry(f.path, f.size, f.sha256) },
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

            ManifestSignatureOutcome.REJECTED_MISSING -> throw HotfixValidationException(
                HotfixRejectionCode.SIGNATURE_MISSING,
                "Online hotfix manifest is missing a required Ed25519 signature",
            )

            ManifestSignatureOutcome.REJECTED_UNSUPPORTED_ALG -> throw HotfixValidationException(
                HotfixRejectionCode.SIGNATURE_INVALID,
                "Unsupported hotfix manifest signature algorithm: ${sig?.alg.orEmpty()}",
            )

            ManifestSignatureOutcome.REJECTED_UNKNOWN_KEY_ID -> throw HotfixValidationException(
                HotfixRejectionCode.SIGNATURE_INVALID,
                "Hotfix manifest signed by untrusted key_id: ${sig?.keyId.orEmpty()}",
            )

            ManifestSignatureOutcome.REJECTED_INVALID -> throw HotfixValidationException(
                HotfixRejectionCode.SIGNATURE_INVALID,
                "Hotfix manifest Ed25519 signature verification failed",
            )
        }
    }

    /** Gate 3：解析并校验 `hotfix.json`（含 Ed25519 验签与逐文件存在性/SHA-256 校验）；无 `hotfix.json` 时向后兼容本地 `*-lite.zip`。 */
    fun resolveAndVerifyManifest(
        payloadRoot: File,
        diskFiles: List<HotfixFileEntry>,
        archiveSha256: String,
        source: HotfixSource = HotfixSource.LOCAL_ZIP,
        trustedPublicKeysSpec: String = BuildConfig.HOTFIX_ED25519_PUBLIC_KEYS,
    ): HotfixPackageManifest {
        val hotfixJsonFile = File(payloadRoot, HotfixConstants.HOTFIX_MANIFEST_FILE_NAME)
        if (hotfixJsonFile.isFile) {
            val parsed = try {
                AppJson.Lenient.decodeFromString(
                    HotfixPackageManifest.serializer(),
                    hotfixJsonFile.readText(Charsets.UTF_8),
                )
            } catch (e: Exception) {
                throw HotfixValidationException(
                    HotfixRejectionCode.INVALID_MANIFEST,
                    "Malformed ${HotfixConstants.HOTFIX_MANIFEST_FILE_NAME}: ${e.message}",
                    e,
                )
            }
            verifyManifestSignature(
                manifest = parsed,
                source = source,
                trustedPublicKeysSpec = trustedPublicKeysSpec,
            )
            if (parsed.schemaVersion != HotfixConstants.HOTFIX_SCHEMA_VERSION) {
                throw HotfixValidationException(
                    HotfixRejectionCode.INVALID_MANIFEST,
                    "Unsupported hotfix schema_version: ${parsed.schemaVersion}",
                )
            }
            val ver = parsed.hotfixVersion.trim()
            if (ver.isEmpty()) {
                throw HotfixValidationException(
                    HotfixRejectionCode.INVALID_MANIFEST,
                    "hotfix.json is missing non-empty hotfix_version",
                )
            }
            if (parsed.files.isEmpty()) {
                throw HotfixValidationException(
                    HotfixRejectionCode.INVALID_MANIFEST,
                    "hotfix.json files list must not be empty",
                )
            }
            val diskByPath = diskFiles.associateBy { it.path }
            val declaredPaths = HashSet<String>(parsed.files.size)
            for (declared in parsed.files) {
                val cleanPath = try {
                    ZipSafety.sanitizeEntryName(declared.path)
                } catch (e: UnsafeZipEntryException) {
                    throw HotfixValidationException(
                        HotfixRejectionCode.UNSAFE_ZIP_ENTRY,
                        "Illegal path in hotfix.json: ${declared.path}",
                        e,
                    )
                }
                if (declared.size < 0L) {
                    throw HotfixValidationException(
                        HotfixRejectionCode.INVALID_MANIFEST,
                        "Negative file size in hotfix.json for $cleanPath: ${declared.size}",
                    )
                }
                val expectedSha = normalizeSha256(declared.sha256)
                    ?: throw HotfixValidationException(
                        HotfixRejectionCode.FILE_MISSING_OR_HASH_MISMATCH,
                        "Invalid SHA-256 in hotfix.json for $cleanPath",
                    )
                val actual = diskByPath[cleanPath]
                    ?: throw HotfixValidationException(
                        HotfixRejectionCode.FILE_MISSING_OR_HASH_MISMATCH,
                        "File declared in hotfix.json is missing: $cleanPath",
                    )
                if (actual.size != declared.size) {
                    throw HotfixValidationException(
                        HotfixRejectionCode.FILE_MISSING_OR_HASH_MISMATCH,
                        "File size mismatch for $cleanPath: expected=${declared.size} actual=${actual.size}",
                    )
                }
                if (actual.sha256 != expectedSha) {
                    throw HotfixValidationException(
                        HotfixRejectionCode.FILE_MISSING_OR_HASH_MISMATCH,
                        "File SHA-256 mismatch for $cleanPath: expected=$expectedSha actual=${actual.sha256}",
                    )
                }
                declaredPaths += cleanPath
            }
            val undeclared = diskFiles
                .map { it.path }
                .filterNot { path ->
                    path == HotfixConstants.HOTFIX_MANIFEST_FILE_NAME ||
                        path == HotfixConstants.HOTFIX_META_FILE_NAME ||
                        path in declaredPaths
                }
            if (undeclared.isNotEmpty()) {
                throw HotfixValidationException(
                    HotfixRejectionCode.FILE_MISSING_OR_HASH_MISMATCH,
                    "Undeclared file(s) present in hotfix archive: ${undeclared.take(5).joinToString(",")}",
                )
            }
            return parsed.copy(hotfixVersion = ver)
        }

        // 在线来源缺失 hotfix.json 时严禁借 *-lite.zip 回退路径绕过 Ed25519 验签
        verifyManifestSignature(
            manifest = null,
            source = source,
            trustedPublicKeysSpec = trustedPublicKeysSpec,
        )
        val derivedVersion = HotfixOverlayManager.readBundledVersionFromPiRoot(payloadRoot)
            ?: "lite-${archiveSha256.take(8)}"
        return HotfixPackageManifest(
            schemaVersion = HotfixConstants.HOTFIX_SCHEMA_VERSION,
            hotfixVersion = derivedVersion,
            minAgentAbiRev = 0L,
            requiredCustomActions = emptyList(),
            requiredCustomRecognitions = emptyList(),
            files = diskFiles,
        )
    }

    /** Gate 4：校验 Agent ABI 布局版本与所需自定义 Action / Recognition 能力白名单。 */
    fun verifyCapabilitiesAndAbi(
        manifest: HotfixPackageManifest,
        policy: HotfixInstallPolicy,
    ) {
        if (manifest.minAgentAbiRev > policy.currentAgentAbiRev) {
            throw HotfixValidationException(
                HotfixRejectionCode.AGENT_ABI_TOO_OLD,
                "Hotfix requires agent ABI rev ${manifest.minAgentAbiRev}, current APK provides ${policy.currentAgentAbiRev}",
            )
        }
        val missingActions = manifest.requiredCustomActions.filterNot { it in policy.supportedCustomActions }
        if (missingActions.isNotEmpty()) {
            throw HotfixValidationException(
                HotfixRejectionCode.UNSUPPORTED_CUSTOM_CAPABILITY,
                "Hotfix requires unsupported custom actions: ${missingActions.joinToString(",")}",
            )
        }
        val missingRecognitions = manifest.requiredCustomRecognitions.filterNot {
            it in policy.supportedCustomRecognitions
        }
        if (missingRecognitions.isNotEmpty()) {
            throw HotfixValidationException(
                HotfixRejectionCode.UNSUPPORTED_CUSTOM_CAPABILITY,
                "Hotfix requires unsupported custom recognitions: ${missingRecognitions.joinToString(",")}",
            )
        }
    }

    /**
     * Gate 5：与 `scripts/build-resource-pack.ps1` 保持 1:1 等价的 `interface.json` 安全与外链白名单校验。
     * `telemetry.sentry.dsn` 仅允许空串或逐字等于当前内置 [allowedBundledSentryDsn]，阻断注入任意第三方公网 DSN。
     */
    fun validateInterfaceJsonSecurity(
        interfaceFile: File,
        allowedBundledSentryDsn: String = "",
    ) {
        val root = try {
            val raw = interfaceFile.readText(Charsets.UTF_8)
            AppJson.Lenient.parseToJsonElement(raw).jsonObject
        } catch (e: Exception) {
            throw HotfixValidationException(
                HotfixRejectionCode.INVALID_INTERFACE_JSON,
                "Invalid interface.json in hotfix overlay: ${e.message}",
                e,
            )
        }
        val version = root["interface_version"]?.jsonPrimitive?.intOrNull
        if (version != 2) {
            throw HotfixValidationException(
                HotfixRejectionCode.INVALID_INTERFACE_JSON,
                "Hotfix interface.json must declare interface_version == 2, found: $version",
            )
        }
        assertNoDisallowedUrl(
            element = root,
            path = "",
            isRoot = true,
            allowedBundledSentryDsn = allowedBundledSentryDsn,
        )
    }

    private fun assertNoDisallowedUrl(
        element: JsonElement,
        path: String,
        isRoot: Boolean,
        allowedBundledSentryDsn: String,
    ) {
        when (element) {
            is JsonObject -> {
                for ((key, value) in element) {
                    val childPath = if (path.isEmpty()) key else "$path.$key"
                    if (HTTP_URL_REGEX.containsMatchIn(key)) {
                        throw HotfixValidationException(
                            HotfixRejectionCode.DISALLOWED_INTERFACE_URL,
                            "JSON key must not contain URL: $childPath",
                        )
                    }
                    if (isRoot && key == "github") {
                        val prim = value as? JsonPrimitive
                        val text = if (prim != null && prim.isString) prim.content else null
                        if (text == null || !GITHUB_URL_REGEX.matches(text)) {
                            throw HotfixValidationException(
                                HotfixRejectionCode.DISALLOWED_INTERFACE_URL,
                                "Top-level github field must match https://github.com/<owner>/<repo>",
                            )
                        }
                        continue
                    }
                    if (isRoot && key == "telemetry") {
                        assertValidTelemetryBlock(value, allowedBundledSentryDsn)
                        continue
                    }
                    assertNoDisallowedUrl(value, childPath, isRoot = false, allowedBundledSentryDsn = allowedBundledSentryDsn)
                }
            }

            is JsonArray -> {
                element.forEachIndexed { idx, item ->
                    assertNoDisallowedUrl(item, "$path[$idx]", isRoot = false, allowedBundledSentryDsn = allowedBundledSentryDsn)
                }
            }

            is JsonPrimitive -> {
                if (element.isString && HTTP_URL_REGEX.containsMatchIn(element.content)) {
                    throw HotfixValidationException(
                        HotfixRejectionCode.DISALLOWED_INTERFACE_URL,
                        "Disallowed URL in hotfix interface.json at $path",
                    )
                }
            }
        }
    }

    private fun assertValidTelemetryBlock(
        element: JsonElement,
        allowedBundledSentryDsn: String,
    ) {
        val telemetryObj = element as? JsonObject ?: throw HotfixValidationException(
            HotfixRejectionCode.DISALLOWED_INTERFACE_URL,
            "Top-level telemetry must be a JSON object",
        )
        for ((key, value) in telemetryObj) {
            if (HTTP_URL_REGEX.containsMatchIn(key)) {
                throw HotfixValidationException(
                    HotfixRejectionCode.DISALLOWED_INTERFACE_URL,
                    "JSON key must not contain URL: telemetry.$key",
                )
            }
            if (key != "sentry") {
                throw HotfixValidationException(
                    HotfixRejectionCode.DISALLOWED_INTERFACE_URL,
                    "Unsupported telemetry key in hotfix interface.json: telemetry.$key",
                )
            }
            val sentryObj = value as? JsonObject ?: throw HotfixValidationException(
                HotfixRejectionCode.DISALLOWED_INTERFACE_URL,
                "telemetry.sentry must be a JSON object",
            )
            // 防止省略字段导致 PiParser 将 failure_attachments_sample_rate 回落为 1.0
            val sampleRateEl = sentryObj["failure_attachments_sample_rate"]
                ?: throw HotfixValidationException(
                    HotfixRejectionCode.DISALLOWED_INTERFACE_URL,
                    "telemetry.sentry.failure_attachments_sample_rate must be explicitly set to 0.0",
                )
            assertZeroSampleRate(sampleRateEl)
            for ((sKey, sVal) in sentryObj) {
                val childPath = "telemetry.sentry.$sKey"
                if (HTTP_URL_REGEX.containsMatchIn(sKey)) {
                    throw HotfixValidationException(
                        HotfixRejectionCode.DISALLOWED_INTERFACE_URL,
                        "JSON key must not contain URL: $childPath",
                    )
                }
                when (sKey) {
                    "dsn" -> assertValidSentryDsn(sVal, allowedBundledSentryDsn)
                    "failure_attachments_sample_rate" -> Unit
                    else -> assertNoDisallowedUrl(
                        sVal,
                        childPath,
                        isRoot = false,
                        allowedBundledSentryDsn = allowedBundledSentryDsn,
                    )
                }
            }
        }
    }

    private fun assertValidSentryDsn(
        element: JsonElement,
        allowedBundledSentryDsn: String,
    ) {
        val prim = element as? JsonPrimitive
        if (prim == null || !prim.isString) {
            throw HotfixValidationException(
                HotfixRejectionCode.DISALLOWED_INTERFACE_URL,
                "telemetry.sentry.dsn must be a string",
            )
        }
        val dsn = prim.content
        if (dsn.isEmpty()) return
        val match = SENTRY_DSN_REGEX.matchEntire(dsn) ?: throw HotfixValidationException(
            HotfixRejectionCode.DISALLOWED_INTERFACE_URL,
            "Invalid telemetry.sentry.dsn format in hotfix interface.json",
        )
        val host = match.groupValues[2].lowercase(Locale.US)
        val portText = match.groupValues[3]
        if (isDisallowedDsnHost(host)) {
            throw HotfixValidationException(
                HotfixRejectionCode.DISALLOWED_INTERFACE_URL,
                "Disallowed private or loopback host in telemetry.sentry.dsn: $host",
            )
        }
        if (portText.isNotEmpty()) {
            val port = portText.toIntOrNull()
            if (port == null || port !in 1..65535) {
                throw HotfixValidationException(
                    HotfixRejectionCode.DISALLOWED_INTERFACE_URL,
                    "Out-of-range port in telemetry.sentry.dsn: $portText",
                )
            }
        }
        if (allowedBundledSentryDsn.isEmpty() || dsn != allowedBundledSentryDsn) {
            throw HotfixValidationException(
                HotfixRejectionCode.DISALLOWED_INTERFACE_URL,
                "Hotfix telemetry.sentry.dsn must be empty or match bundled interface.json DSN",
            )
        }
    }

    private fun isDisallowedDsnHost(host: String): Boolean =
        host == "localhost" ||
            host.endsWith(".localhost") ||
            host.startsWith("0.") ||
            host.startsWith("127.") ||
            host.startsWith("169.254.") ||
            host.startsWith("10.") ||
            host.startsWith("192.168.") ||
            PRIVATE_172_REGEX.containsMatchIn(host) ||
            CGNAT_100_REGEX.containsMatchIn(host) ||
            host.startsWith(".") ||
            host.endsWith(".") ||
            host.contains("..")

    private fun assertZeroSampleRate(element: JsonElement) {
        val prim = element as? JsonPrimitive ?: throw HotfixValidationException(
            HotfixRejectionCode.DISALLOWED_INTERFACE_URL,
            "telemetry.sentry.failure_attachments_sample_rate must be 0.0",
        )
        val rate = prim.content.toDoubleOrNull()
        if (rate == null || rate != 0.0) {
            throw HotfixValidationException(
                HotfixRejectionCode.DISALLOWED_INTERFACE_URL,
                "Hotfix interface.json must enforce zero screenshot sample rate (0.0), got: ${prim.content}",
            )
        }
    }
}
