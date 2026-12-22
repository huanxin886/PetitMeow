package com.aliothmoon.maafw.project

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.update.GitHubReleasesApi
import com.aliothmoon.maafw.update.HotfixInstallOutcome
import com.aliothmoon.maafw.update.HotfixUpdateCandidate
import com.aliothmoon.maafw.update.HotfixUpdateService
import com.aliothmoon.maafw.update.MirrorChyanLatestApi
import com.aliothmoon.maafw.update.MirrorChyanModelBundleCandidate
import com.aliothmoon.maafw.update.ModelBundleInstallOutcome
import com.aliothmoon.maafw.update.ModelHotfixUpdateService
import com.aliothmoon.maafw.update.ModelLocalSource
import com.aliothmoon.maafw.update.ModelUpdateCheckResult
import com.aliothmoon.maafw.update.ModelUpdateStatus
import com.aliothmoon.maafw.update.OkHttpUpdateDownloader
import com.aliothmoon.maafw.update.RemoteModelUpdateItem
import com.aliothmoon.maafw.update.SingleModelUpdateOutcome
import com.aliothmoon.maafw.update.UpdateChannel
import com.aliothmoon.maafw.update.UpdateCheckFailure
import com.aliothmoon.maafw.update.UpdateSource
import com.aliothmoon.maafw.util.HttpClientHelper
import io.github.huanxin886.petitmeow.core.crypto.HotfixCanonicalFileEntry
import io.github.huanxin886.petitmeow.core.crypto.HotfixManifestSignature
import io.github.huanxin886.petitmeow.core.crypto.ModelCanonicalEntry
import io.github.huanxin886.petitmeow.core.crypto.sha256Hex
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.mockk.every
import io.mockk.mockkObject
import io.mockk.unmockkObject
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.test.runTest
import okhttp3.Interceptor
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Protocol
import okhttp3.Response
import okhttp3.ResponseBody.Companion.toResponseBody
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.ByteArrayOutputStream
import java.io.File
import java.security.KeyPair
import java.security.KeyPairGenerator
import java.security.Signature
import java.util.Base64
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class HotfixSignatureVerificationTest {

    @get:Rule
    val temp = TemporaryFolder()

    private lateinit var keyPairV1: KeyPair
    private lateinit var keyPairV2: KeyPair
    private lateinit var trustedKeysSpec: String

    @Before
    fun setUp() {
        mockkObject(AppPaths)
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.Default } returns Dispatchers.Unconfined
        every { MaaDispatchers.IO } returns Dispatchers.Unconfined

        val gen = KeyPairGenerator.getInstance("Ed25519")
        keyPairV1 = gen.generateKeyPair()
        keyPairV2 = gen.generateKeyPair()
        trustedKeysSpec = "v1:${rawPublicKeyBase64(keyPairV1)},v2:${rawPublicKeyBase64(keyPairV2)}"
    }

    @After
    fun tearDown() {
        unmockkObject(MaaDispatchers)
        unmockkObject(AppPaths)
    }

    private fun rawPublicKeyBase64(kp: KeyPair): String {
        val spki = kp.public.encoded
        require(spki.size == 44) { "Unexpected Ed25519 SPKI DER length: ${spki.size}" }
        val raw32 = spki.copyOfRange(spki.size - 32, spki.size)
        return Base64.getEncoder().encodeToString(raw32)
    }

    private fun signEd25519(kp: KeyPair, payload: ByteArray): String {
        val signer = Signature.getInstance("Ed25519")
        signer.initSign(kp.private)
        signer.update(payload)
        return Base64.getEncoder().encodeToString(signer.sign())
    }

    private fun validOnnxBytes(tag: String): ByteArray {
        val payload = tag.toByteArray(Charsets.UTF_8)
        return byteArrayOf(0x08, 0x08, 0x12, payload.size.toByte()) + payload
    }

    private fun makeZip(entries: Map<String, ByteArray>): ByteArray {
        val bos = ByteArrayOutputStream()
        ZipOutputStream(bos).use { zos ->
            entries.forEach { (name, bytes) ->
                zos.putNextEntry(ZipEntry(name))
                zos.write(bytes)
                zos.closeEntry()
            }
        }
        return bos.toByteArray()
    }

    private fun buildHotfixZip(
        version: String = "0.3.12",
        payloadFiles: Map<String, ByteArray>,
        signatureProvider: ((HotfixPackageManifest) -> ManifestSignatureDto?)? = null,
    ): ByteArray {
        val fileEntries = payloadFiles.entries.sortedBy { it.key }.map { (path, bytes) ->
            HotfixFileEntry(path = path, size = bytes.size.toLong(), sha256 = sha256Hex(bytes))
        }
        val unsigned = HotfixPackageManifest(
            schemaVersion = 1,
            hotfixVersion = version,
            minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
            requiredCustomActions = listOf("PetitStartGame"),
            requiredCustomRecognitions = emptyList(),
            files = fileEntries,
        )
        val signed = unsigned.copy(signature = signatureProvider?.invoke(unsigned))
        val manifestBytes = AppJson.DefaultEncoded
            .encodeToString(HotfixPackageManifest.serializer(), signed)
            .toByteArray(Charsets.UTF_8)
        return makeZip(payloadFiles + (HotfixConstants.HOTFIX_MANIFEST_FILE_NAME to manifestBytes))
    }

    private fun signHotfixManifest(manifest: HotfixPackageManifest, kp: KeyPair, keyId: String): ManifestSignatureDto {
        val payload = HotfixManifestSignature.buildHotfixCanonicalPayload(
            schemaVersion = manifest.schemaVersion,
            hotfixVersion = manifest.hotfixVersion,
            minAgentAbiRev = manifest.minAgentAbiRev,
            requiredCustomActions = manifest.requiredCustomActions,
            requiredCustomRecognitions = manifest.requiredCustomRecognitions,
            files = manifest.files.map { HotfixCanonicalFileEntry(it.path, it.size, it.sha256) },
        )!!
        return ManifestSignatureDto(alg = "ed25519", keyId = keyId, value = signEd25519(kp, payload))
    }

    private fun signModelManifest(manifest: ModelPackManifest, kp: KeyPair, keyId: String): ManifestSignatureDto {
        val payload = HotfixManifestSignature.buildModelManifestCanonicalPayload(
            schemaVersion = manifest.schemaVersion,
            version = manifest.version,
            minAgentAbiRev = manifest.minAgentAbiRev,
            scope = manifest.scope,
            models = manifest.models.map { m ->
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
        )!!
        return ManifestSignatureDto(alg = "ed25519", keyId = keyId, value = signEd25519(kp, payload))
    }

    // ---- 1. 配置热更 HotfixOverlayManager 验签矩阵 ----

    @Test
    fun `config hotfix enforces ed25519 signature matrix across online fallback and local sources`() {
        val base = temp.newFolder("cfg_sig")
        every { AppPaths.ROOT } returns base
        val payload = mapOf("resource/pipeline/main.json" to """{"Start":{"action":"DoNothing"}}""".toByteArray(Charsets.UTF_8))
        val strictPolicy = HotfixInstallPolicy(trustedPublicKeysSpec = trustedKeysSpec)

        // (a) 在线无签名 -> SIGNATURE_MISSING
        val unsignedZip = File(base, "unsigned.zip").apply { writeBytes(buildHotfixZip(payloadFiles = payload)) }
        val unsignedSha = sha256Hex(unsignedZip)
        try {
            HotfixOverlayManager.installFromFile(
                zipFile = unsignedZip,
                source = HotfixSource.GITHUB,
                expectedArchiveSha256 = unsignedSha,
                baseDir = base,
                policy = strictPolicy,
            )
            fail("Expected SIGNATURE_MISSING for unsigned online hotfix")
        } catch (e: HotfixValidationException) {
            assertEquals(HotfixRejectionCode.SIGNATURE_MISSING, e.code)
        }

        // (b) 在线删 hotfix.json 走 *-lite.zip 回退 -> 仍拦截 SIGNATURE_MISSING
        val liteBypassZip = File(base, "lite_bypass.zip").apply { writeBytes(makeZip(payload)) }
        try {
            HotfixOverlayManager.installFromFile(
                zipFile = liteBypassZip,
                source = HotfixSource.MIRRORCHYAN,
                expectedArchiveSha256 = sha256Hex(liteBypassZip),
                baseDir = base,
                policy = strictPolicy,
            )
            fail("Expected SIGNATURE_MISSING when online archive omits hotfix.json")
        } catch (e: HotfixValidationException) {
            assertEquals(HotfixRejectionCode.SIGNATURE_MISSING, e.code)
        }

        // (c) 在线错误签名（用 v1 签却声明 v2） -> SIGNATURE_INVALID
        val wrongSigZip = File(base, "wrong_sig.zip").apply {
            writeBytes(buildHotfixZip(payloadFiles = payload) { m -> signHotfixManifest(m, keyPairV1, keyId = "v2") })
        }
        try {
            HotfixOverlayManager.installFromFile(
                zipFile = wrongSigZip,
                source = HotfixSource.GITHUB,
                expectedArchiveSha256 = sha256Hex(wrongSigZip),
                baseDir = base,
                policy = strictPolicy,
            )
            fail("Expected SIGNATURE_INVALID for mismatched key_id")
        } catch (e: HotfixValidationException) {
            assertEquals(HotfixRejectionCode.SIGNATURE_INVALID, e.code)
        }

        // (d) 本地导入带篡改签名 -> 严格拒收 SIGNATURE_INVALID
        try {
            HotfixOverlayManager.installFromFile(
                zipFile = wrongSigZip,
                source = HotfixSource.LOCAL_ZIP,
                baseDir = base,
                policy = strictPolicy,
            )
            fail("Expected SIGNATURE_INVALID for tampered local hotfix")
        } catch (e: HotfixValidationException) {
            assertEquals(HotfixRejectionCode.SIGNATURE_INVALID, e.code)
        }

        // (e) 本地导入无签名 -> 向后兼容放行
        val localRes = HotfixOverlayManager.installFromFile(
            zipFile = unsignedZip,
            source = HotfixSource.LOCAL_ZIP,
            baseDir = base,
            policy = strictPolicy,
        )
        assertEquals("0.3.12", localRes.meta.hotfixVersion)

        // (f) 无公钥配置降级 -> 在线无签名仅靠 SHA-256 放行
        val fallbackRes = HotfixOverlayManager.installFromFile(
            zipFile = unsignedZip,
            source = HotfixSource.GITHUB,
            expectedArchiveSha256 = unsignedSha,
            baseDir = base,
            policy = HotfixInstallPolicy(trustedPublicKeysSpec = ""),
        )
        assertEquals(HotfixSource.GITHUB, fallbackRes.meta.parsedSource)

        // (g) 在线合法签名（使用轮换公钥 v2） -> 验签通过并成功安装
        val validSignedZip = File(base, "valid_v2.zip").apply {
            writeBytes(buildHotfixZip(version = "0.3.13", payloadFiles = payload) { m -> signHotfixManifest(m, keyPairV2, keyId = "v2") })
        }
        val onlineOk = HotfixOverlayManager.installFromFile(
            zipFile = validSignedZip,
            source = HotfixSource.GITHUB,
            expectedArchiveSha256 = sha256Hex(validSignedZip),
            baseDir = base,
            policy = strictPolicy,
        )
        assertEquals("0.3.13", onlineOk.meta.hotfixVersion)
    }

    // ---- 2. 模型热更包 ModelHotfixManager 验签矩阵 ----

    @Test
    fun `model pack zip enforces ed25519 signature matrix and tolerates url rewrite`() {
        val base = temp.newFolder("mdl_sig")
        every { AppPaths.ROOT } returns base
        val onnxBytes = validOnnxBytes("coastal-signed-v2")
        val modelPath = "model/coastal/coastal_seg_int8.onnx"
        val strictPolicy = ModelHotfixInstallPolicy(trustedPublicKeysSpec = trustedKeysSpec)

        val baseManifest = ModelPackManifest(
            schemaVersion = 1,
            version = "0.3.12",
            minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
            scope = "fishing",
            models = listOf(
                ModelPackManifestEntry(
                    id = "coastal_seg_int8",
                    role = "coastal_pier_segmenter_int8",
                    group = "fishing",
                    path = modelPath,
                    precision = "int8",
                    version = "0.3.12",
                    size = onnxBytes.size.toLong(),
                    sha256 = sha256Hex(onnxBytes),
                    minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                    assetName = "petitmeow-model-coastal_seg_int8-v0.3.12.onnx",
                ),
            ),
        )

        fun packZip(manifest: ModelPackManifest): File {
            val manifestBytes = AppJson.DefaultEncoded
                .encodeToString(ModelPackManifest.serializer(), manifest)
                .toByteArray(Charsets.UTF_8)
            return File.createTempFile("mdl-", ".zip", base).apply {
                writeBytes(makeZip(mapOf(ModelHotfixConstants.MODEL_PACK_MANIFEST_FILE_NAME to manifestBytes, modelPath to onnxBytes)))
            }
        }

        // (a) 在线缺失签名 -> SIGNATURE_MISSING
        val unsignedPack = packZip(baseManifest)
        try {
            ModelHotfixManager.installModelPackZip(
                zipFile = unsignedPack,
                expectedArchiveSha256 = sha256Hex(unsignedPack),
                source = HotfixSource.MIRRORCHYAN,
                baseDir = base,
                policy = strictPolicy,
            )
            fail("Expected SIGNATURE_MISSING for unsigned online model pack")
        } catch (e: ModelHotfixValidationException) {
            assertEquals(ModelHotfixRejectionCode.SIGNATURE_MISSING, e.code)
        }

        // (b) 在线裸模型 zip 省略 model-pack.json -> SIGNATURE_MISSING
        val rawModelZip = File(base, "raw_no_manifest.zip").apply { writeBytes(makeZip(mapOf(modelPath to onnxBytes))) }
        try {
            ModelHotfixManager.installModelPackZip(
                zipFile = rawModelZip,
                expectedArchiveSha256 = sha256Hex(rawModelZip),
                source = HotfixSource.GITHUB,
                baseDir = base,
                policy = strictPolicy,
            )
            fail("Expected SIGNATURE_MISSING for online raw model zip without model-pack.json")
        } catch (e: ModelHotfixValidationException) {
            assertEquals(ModelHotfixRejectionCode.SIGNATURE_MISSING, e.code)
        }

        // (c) 本地导入带篡改签名 -> SIGNATURE_INVALID
        val badSigManifest = baseManifest.copy(
            signature = signModelManifest(baseManifest, keyPairV1, "v1").copy(value = Base64.getEncoder().encodeToString(ByteArray(64) { 0x11 })),
        )
        val badSigPack = packZip(badSigManifest)
        try {
            ModelHotfixManager.installModelPackZip(
                zipFile = badSigPack,
                source = HotfixSource.LOCAL_ZIP,
                baseDir = base,
                policy = strictPolicy,
            )
            fail("Expected SIGNATURE_INVALID for tampered local model pack")
        } catch (e: ModelHotfixValidationException) {
            assertEquals(ModelHotfixRejectionCode.SIGNATURE_INVALID, e.code)
        }

        // (d) 本地导入无签名 -> 放行
        val localReport = ModelHotfixManager.installModelPackZip(
            zipFile = unsignedPack,
            source = HotfixSource.LOCAL_ZIP,
            baseDir = base,
            policy = strictPolicy,
        )
        assertEquals(1, localReport.succeeded.size)

        // (e) 在线合法签名且 CDN 改写 url 字段后 -> 验签依然通过并成功安装
        val validSig = signModelManifest(baseManifest, keyPairV1, "v1")
        val cdnRewritten = baseManifest.copy(
            models = baseManifest.models.map { it.copy(url = "https://cdn.example.invalid/mirrored/coastal.onnx") },
            signature = validSig,
        )
        val signedPack = packZip(cdnRewritten)
        val onlineReport = ModelHotfixManager.installModelPackZip(
            zipFile = signedPack,
            expectedArchiveSha256 = sha256Hex(signedPack),
            source = HotfixSource.MIRRORCHYAN,
            baseDir = base,
            policy = strictPolicy,
        )
        assertEquals(1, onlineReport.succeeded.size)
        assertTrue(onlineReport.failed.isEmpty())
    }

    // ---- 3. ModelHotfixUpdateService 远端清单验签防单模型直链绕过 ----

    @Test
    fun `checkModelUpdates blocks unsigned or tampered remote model manifest before exposing direct links`() = runTest {
        val baseDir = temp.newFolder("svc_sig")
        val modelBytes = validOnnxBytes("chop-remote-v2")
        val baseManifest = ModelPackManifest(
            schemaVersion = 1,
            version = "0.3.12",
            minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
            scope = "woodcutting",
            models = listOf(
                ModelPackManifestEntry(
                    id = "chop_tile_seg_int8",
                    role = "chop_tile_segmenter_int8",
                    group = "woodcutting",
                    path = "model/tree/chop_tile_seg_int8.onnx",
                    precision = "int8",
                    version = "0.3.12",
                    size = modelBytes.size.toLong(),
                    sha256 = sha256Hex(modelBytes),
                    minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                    assetName = "petitmeow-model-chop_tile_seg_int8-v0.3.12.onnx",
                ),
            ),
        )

        fun createServiceWithManifest(manifestJson: String, keysSpec: String): ModelHotfixUpdateService {
            val releasesJson = """
                [
                  {
                    "tag_name": "v0.3.12",
                    "prerelease": false,
                    "assets": [
                      {
                        "name": "petitmeow-models-manifest-v0.3.12.json",
                        "state": "uploaded",
                        "browser_download_url": "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12/petitmeow-models-manifest-v0.3.12.json"
                      },
                      {
                        "name": "petitmeow-model-chop_tile_seg_int8-v0.3.12.onnx",
                        "state": "uploaded",
                        "browser_download_url": "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12/petitmeow-model-chop_tile_seg_int8-v0.3.12.onnx"
                      }
                    ]
                  }
                ]
            """.trimIndent()
            val client = OkHttpClient.Builder()
                .addInterceptor(
                    Interceptor { chain ->
                        val url = chain.request().url.toString()
                        val body = if ("/releases" in url && "manifest" !in url) releasesJson else manifestJson
                        Response.Builder()
                            .request(chain.request())
                            .protocol(Protocol.HTTP_1_1)
                            .code(200)
                            .message("OK")
                            .body(body.toResponseBody("application/json".toMediaType()))
                            .build()
                    },
                )
                .build()
            val helper = HttpClientHelper(client)
            return ModelHotfixUpdateService(
                helper = helper,
                githubApi = GitHubReleasesApi(helper),
                mirrorApi = MirrorChyanLatestApi(helper),
                downloader = OkHttpUpdateDownloader(helper),
                trustedPublicKeysSpec = keysSpec,
            )
        }

        // (a) 远端无签名 -> SIGNATURE_MISSING
        val unsignedJson = AppJson.DefaultEncoded.encodeToString(ModelPackManifest.serializer(), baseManifest)
        val missingRes = createServiceWithManifest(unsignedJson, trustedKeysSpec).checkModelUpdates(
            githubRepository = "huanxin886/PetitMeow",
            channel = UpdateChannel.STABLE,
            baseDir = baseDir,
            source = UpdateSource.GITHUB,
        )
        assertTrue(missingRes is ModelUpdateCheckResult.Failed)
        assertEquals(UpdateCheckFailure.SIGNATURE_MISSING, (missingRes as ModelUpdateCheckResult.Failed).reason)

        // (b) 远端签名有效后又被篡改 sha256（攻击者想掉包直链模型） -> SIGNATURE_INVALID
        val validSig = signModelManifest(baseManifest, keyPairV1, "v1")
        val tamperedManifest = baseManifest.copy(
            models = baseManifest.models.map { it.copy(sha256 = "f".repeat(64)) },
            signature = validSig,
        )
        val tamperedJson = AppJson.DefaultEncoded.encodeToString(ModelPackManifest.serializer(), tamperedManifest)
        val invalidRes = createServiceWithManifest(tamperedJson, trustedKeysSpec).checkModelUpdates(
            githubRepository = "huanxin886/PetitMeow",
            channel = UpdateChannel.STABLE,
            baseDir = baseDir,
            source = UpdateSource.GITHUB,
        )
        assertTrue(invalidRes is ModelUpdateCheckResult.Failed)
        assertEquals(UpdateCheckFailure.SIGNATURE_INVALID, (invalidRes as ModelUpdateCheckResult.Failed).reason)

        // (c) 远端合法签名（且改写镜像直链 url） -> Ready 并正常展示条目
        val signedMirrored = baseManifest.copy(
            models = baseManifest.models.map { it.copy(url = "https://cdn.example.invalid/chop.onnx") },
            signature = validSig,
        )
        val signedJson = AppJson.DefaultEncoded.encodeToString(ModelPackManifest.serializer(), signedMirrored)
        val okRes = createServiceWithManifest(signedJson, trustedKeysSpec).checkModelUpdates(
            githubRepository = "huanxin886/PetitMeow",
            channel = UpdateChannel.STABLE,
            baseDir = baseDir,
            source = UpdateSource.GITHUB,
        )
        assertTrue(okRes is ModelUpdateCheckResult.Ready)
        val items = (okRes as ModelUpdateCheckResult.Ready).report.items
        assertEquals(1, items.size)
        assertEquals("https://cdn.example.invalid/chop.onnx", items.single().directDownloadUrl)

        // (d) 未配置公钥环 -> 降级放行无签名远端清单
        val fallbackRes = createServiceWithManifest(unsignedJson, "").checkModelUpdates(
            githubRepository = "huanxin886/PetitMeow",
            channel = UpdateChannel.STABLE,
            baseDir = baseDir,
            source = UpdateSource.GITHUB,
        )
        assertTrue(fallbackRes is ModelUpdateCheckResult.Ready)

        // (e) 非空但格式错误的公钥环 -> 必须 fail-closed 返回 SIGNATURE_INVALID，绝不降级
        val badKeyRingRes = createServiceWithManifest(signedJson, "v1:${rawPublicKeyBase64(keyPairV1)},v2:CORRUPTED")
            .checkModelUpdates(
                githubRepository = "huanxin886/PetitMeow",
                channel = UpdateChannel.STABLE,
                baseDir = baseDir,
                source = UpdateSource.GITHUB,
            )
        assertTrue(badKeyRingRes is ModelUpdateCheckResult.Failed)
        assertEquals(UpdateCheckFailure.SIGNATURE_INVALID, (badKeyRingRes as ModelUpdateCheckResult.Failed).reason)
    }

    // ---- 4. 非空非法公钥环 fail-closed + 在线缺失整包 SHA-256 拒收 ----

    @Test
    fun `malformed non-blank key rings fail closed and online model pack requires archive sha256`() {
        val base = temp.newFolder("fail_closed")
        every { AppPaths.ROOT } returns base
        val payload = mapOf("resource/pipeline/main.json" to """{"Start":{"action":"DoNothing"}}""".toByteArray(Charsets.UTF_8))
        val hotfixZip = File(base, "hf.zip").apply {
            writeBytes(buildHotfixZip(payloadFiles = payload) { m -> signHotfixManifest(m, keyPairV1, "v1") })
        }
        val badSpecs = listOf("not-a-key-spec", ",,,", "v1:${rawPublicKeyBase64(keyPairV1)},v2:bad_base64")
        for (spec in badSpecs) {
            try {
                HotfixOverlayManager.installFromFile(
                    zipFile = hotfixZip,
                    source = HotfixSource.GITHUB,
                    expectedArchiveSha256 = sha256Hex(hotfixZip),
                    baseDir = base,
                    policy = HotfixInstallPolicy(trustedPublicKeysSpec = spec),
                )
                fail("Expected SIGNATURE_INVALID for malformed non-blank key ring: $spec")
            } catch (e: HotfixValidationException) {
                assertEquals(HotfixRejectionCode.SIGNATURE_INVALID, e.code)
            }
        }

        val onnx = validOnnxBytes("coastal-v1")
        val modelManifest = ModelPackManifest(
            schemaVersion = 1,
            version = "0.3.12",
            minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
            scope = "fishing",
            models = listOf(
                ModelPackManifestEntry(
                    id = "coastal_seg_int8",
                    role = "coastal_pier_segmenter_int8",
                    group = "fishing",
                    path = "model/coastal/coastal_seg_int8.onnx",
                    precision = "int8",
                    version = "0.3.12",
                    size = onnx.size.toLong(),
                    sha256 = sha256Hex(onnx),
                    minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                ),
            ),
        )
        val signedMdl = modelManifest.copy(signature = signModelManifest(modelManifest, keyPairV1, "v1"))
        val mdlZipBytes = makeZip(
            mapOf(
                ModelHotfixConstants.MODEL_PACK_MANIFEST_FILE_NAME to AppJson.DefaultEncoded
                    .encodeToString(ModelPackManifest.serializer(), signedMdl)
                    .toByteArray(Charsets.UTF_8),
                "model/coastal/coastal_seg_int8.onnx" to onnx,
            ),
        )
        val mdlZip = File(base, "mdl.zip").apply { writeBytes(mdlZipBytes) }

        // 非空非法公钥环 fail-closed
        try {
            ModelHotfixManager.installModelPackZip(
                zipFile = mdlZip,
                expectedArchiveSha256 = sha256Hex(mdlZipBytes),
                source = HotfixSource.GITHUB,
                baseDir = base,
                policy = ModelHotfixInstallPolicy(trustedPublicKeysSpec = "broken_ring"),
            )
            fail("Expected SIGNATURE_INVALID for malformed model key ring")
        } catch (e: ModelHotfixValidationException) {
            assertEquals(ModelHotfixRejectionCode.SIGNATURE_INVALID, e.code)
        }

        // 在线模型包缺失 expectedArchiveSha256（zip 与 stream 入口）必须拒收 SHA256_MISSING
        try {
            ModelHotfixManager.installModelPackZip(
                zipFile = mdlZip,
                expectedArchiveSha256 = null,
                source = HotfixSource.GITHUB,
                baseDir = base,
                policy = ModelHotfixInstallPolicy(trustedPublicKeysSpec = trustedKeysSpec),
            )
            fail("Expected SHA256_MISSING for online model pack without archive digest")
        } catch (e: ModelHotfixValidationException) {
            assertEquals(ModelHotfixRejectionCode.SHA256_MISSING, e.code)
        }
        try {
            mdlZip.inputStream().use { stream ->
                ModelHotfixManager.installModelPackStream(
                    input = stream,
                    expectedArchiveSha256 = null,
                    source = HotfixSource.MIRRORCHYAN,
                    baseDir = base,
                    policy = ModelHotfixInstallPolicy(trustedPublicKeysSpec = trustedKeysSpec),
                )
            }
            fail("Expected SHA256_MISSING for online model pack stream without archive digest")
        } catch (e: ModelHotfixValidationException) {
            assertEquals(ModelHotfixRejectionCode.SHA256_MISSING, e.code)
        }
    }

    // ---- 5. 旧签包重放降级拦截（配置热更版本绑定 + 分组模型包外层 SHA 绑定 + Mirror 整包版本绑定） ----

    @Test
    fun `blocks signed old-package replay downgrades across config hotfix group model pack and mirror bundle`() = runTest {
        val base = temp.newFolder("replay_guard")
        val cache = temp.newFolder("replay_cache")
        every { AppPaths.ROOT } returns base

        // (a) 配置热更：候选声称 v0.3.13，但下载内容是带合法签名的旧包 0.3.12 -> INVALID_MANIFEST 拦截
        val oldHotfixBytes = buildHotfixZip(
            version = "0.3.12",
            payloadFiles = mapOf("resource/pipeline/main.json" to """{"Start":{"action":"DoNothing"}}""".toByteArray(Charsets.UTF_8)),
        ) { m -> signHotfixManifest(m, keyPairV1, "v1") }
        val oldHotfixSha = sha256Hex(oldHotfixBytes)
        val hfUrl = "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.13/petitmeow-hotfix-v0.3.13.zip"
        val hfHelper = HttpClientHelper(
            OkHttpClient.Builder()
                .addInterceptor { chain ->
                    Response.Builder()
                        .request(chain.request())
                        .protocol(Protocol.HTTP_1_1)
                        .code(200)
                        .message("OK")
                        .body(oldHotfixBytes.toResponseBody("application/zip".toMediaType()))
                        .build()
                }
                .build(),
        )
        val hfService = HotfixUpdateService(
            helper = hfHelper,
            githubApi = GitHubReleasesApi(hfHelper),
            mirrorApi = MirrorChyanLatestApi(hfHelper),
            downloader = OkHttpUpdateDownloader(hfHelper),
        )
        val hfReplayOutcome = hfService.downloadAndInstallHotfix(
            candidate = HotfixUpdateCandidate(
                source = UpdateSource.GITHUB,
                version = "v0.3.13",
                assetName = "petitmeow-hotfix-v0.3.13.zip",
                downloadUrl = hfUrl,
                sha256 = oldHotfixSha,
            ),
            currentVersion = "0.3.11",
            baseDir = base,
            policy = HotfixInstallPolicy(trustedPublicKeysSpec = trustedKeysSpec),
            downloadCacheDir = cache,
        )
        assertTrue(hfReplayOutcome is HotfixInstallOutcome.ValidationFailed)
        assertEquals(HotfixRejectionCode.INVALID_MANIFEST, (hfReplayOutcome as HotfixInstallOutcome.ValidationFailed).code)

        // (b) 模型分组包旧签重放：分组包带合法签名（0.3.12 旧模型），但外层已验签清单要求新模型 sha256 -> SHA256_MISMATCH 拦截
        val oldModelBytes = validOnnxBytes("chop-old-v1")
        val newModelBytes = validOnnxBytes("chop-new-v2")
        val oldPackManifestUnsigned = ModelPackManifest(
            schemaVersion = 1,
            version = "0.3.12",
            minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
            scope = "woodcutting",
            models = listOf(
                ModelPackManifestEntry(
                    id = "chop_tile_seg_int8",
                    role = "chop_tile_segmenter_int8",
                    group = "woodcutting",
                    path = "model/tree/chop_tile_seg_int8.onnx",
                    precision = "int8",
                    version = "0.3.12",
                    size = oldModelBytes.size.toLong(),
                    sha256 = sha256Hex(oldModelBytes),
                    minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                ),
            ),
        )
        val oldPackSigned = oldPackManifestUnsigned.copy(signature = signModelManifest(oldPackManifestUnsigned, keyPairV1, "v1"))
        val oldPackZip = makeZip(
            mapOf(
                ModelHotfixConstants.MODEL_PACK_MANIFEST_FILE_NAME to AppJson.DefaultEncoded
                    .encodeToString(ModelPackManifest.serializer(), oldPackSigned)
                    .toByteArray(Charsets.UTF_8),
                "model/tree/chop_tile_seg_int8.onnx" to oldModelBytes,
            ),
        )
        val oldPackSha = sha256Hex(oldPackZip)
        val packUrl = "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.13/petitmeow-model-pack-woodcutting-v0.3.13.zip"
        val mdlHelper = HttpClientHelper(
            OkHttpClient.Builder()
                .addInterceptor { chain ->
                    Response.Builder()
                        .request(chain.request())
                        .protocol(Protocol.HTTP_1_1)
                        .code(200)
                        .message("OK")
                        .body(oldPackZip.toResponseBody("application/zip".toMediaType()))
                        .build()
                }
                .build(),
        )
        val mdlService = ModelHotfixUpdateService(
            helper = mdlHelper,
            githubApi = GitHubReleasesApi(mdlHelper),
            mirrorApi = MirrorChyanLatestApi(mdlHelper),
            downloader = OkHttpUpdateDownloader(mdlHelper),
            trustedPublicKeysSpec = trustedKeysSpec,
        )
        val outerItem = RemoteModelUpdateItem(
            id = "chop_tile_seg_int8",
            role = "chop_tile_segmenter_int8",
            group = ModelHotfixGroup.WOODCUTTING,
            relativePath = "model/tree/chop_tile_seg_int8.onnx",
            precision = "int8",
            version = "0.3.13",
            sizeBytes = newModelBytes.size.toLong(),
            remoteSha256 = sha256Hex(newModelBytes),
            localSha256 = null,
            localSource = ModelLocalSource.MISSING,
            minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
            status = ModelUpdateStatus.UPDATE_AVAILABLE,
            directDownloadUrl = null,
            groupPackAssetName = "petitmeow-model-pack-woodcutting-v0.3.13.zip",
            groupPackDownloadUrl = packUrl,
            groupPackSha256 = oldPackSha,
        )

        val singleReplay = mdlService.updateSingleModel(item = outerItem, baseDir = base, downloadCacheDir = cache)
        assertTrue(singleReplay is SingleModelUpdateOutcome.ValidationFailed)
        assertEquals(ModelHotfixRejectionCode.SHA256_MISMATCH, (singleReplay as SingleModelUpdateOutcome.ValidationFailed).code)

        val batchReplay = mdlService.updateModelsBatch(items = listOf(outerItem), baseDir = base, downloadCacheDir = cache)
        assertTrue(batchReplay.succeeded.isEmpty())
        assertEquals(1, batchReplay.failed.size)
        assertEquals(ModelHotfixRejectionCode.SHA256_MISMATCH, batchReplay.failed.single().code)
        assertTrue(!File(base, "pi/model-hotfix/model/tree/chop_tile_seg_int8.onnx").exists())

        // (c) Mirror酱 整包版本重放：候选声明 0.3.13，但下载包内层清单为 0.3.12 -> INVALID_MANIFEST 拦截
        val mirrorReplay = mdlService.downloadAndInstallMirrorModelBundle(
            candidate = MirrorChyanModelBundleCandidate(
                version = "0.3.13",
                rid = "PetitMeowModels",
                assetName = "PetitMeowModels-0.3.13.zip",
                downloadUrl = packUrl,
                sha256 = oldPackSha,
                isUpdateAvailable = true,
                digestMissing = false,
            ),
            currentVersion = "0.3.11",
            baseDir = base,
            downloadCacheDir = cache,
        )
        assertTrue(mirrorReplay is ModelBundleInstallOutcome.ValidationFailed)
        assertEquals(ModelHotfixRejectionCode.INVALID_MANIFEST, (mirrorReplay as ModelBundleInstallOutcome.ValidationFailed).code)
    }
}
