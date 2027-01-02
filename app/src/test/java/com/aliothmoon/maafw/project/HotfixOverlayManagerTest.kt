package com.aliothmoon.maafw.project

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.remote.internal.PiMirror
import com.aliothmoon.maafw.remote.shouldRebuildMaaResource
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.runner.resolveEffectiveResourcePaths
import io.github.huanxin886.petitmeow.core.crypto.sha256Hex
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.mockk.every
import io.mockk.mockkObject
import io.mockk.unmockkObject
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.InputStream
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class HotfixOverlayManagerTest {

    @get:Rule
    val temp = TemporaryFolder()

    @Before
    fun setUp() {
        mockkObject(AppPaths)
    }

    @After
    fun tearDown() {
        unmockkObject(AppPaths)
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

    private fun makeTextZip(entries: Map<String, String>): ByteArray =
        makeZip(entries.mapValues { it.value.toByteArray(Charsets.UTF_8) })

    private fun buildHotfixZip(
        version: String = "0.3.12",
        minAgentAbiRev: Long = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
        requiredActions: List<String> = listOf("PetitStartGame"),
        requiredRecognitions: List<String> = emptyList(),
        payloadFiles: Map<String, String>,
        tamperManifestEntries: ((List<HotfixFileEntry>) -> List<HotfixFileEntry>)? = null,
    ): ByteArray {
        val rawEntries = payloadFiles.map { (path, content) ->
            val bytes = content.toByteArray(Charsets.UTF_8)
            HotfixFileEntry(path = path, size = bytes.size.toLong(), sha256 = sha256Hex(bytes))
        }
        val manifest = HotfixPackageManifest(
            schemaVersion = 1,
            hotfixVersion = version,
            minAgentAbiRev = minAgentAbiRev,
            requiredCustomActions = requiredActions,
            requiredCustomRecognitions = requiredRecognitions,
            files = tamperManifestEntries?.invoke(rawEntries) ?: rawEntries,
        )
        val manifestJson = AppJson.DefaultEncoded.encodeToString(HotfixPackageManifest.serializer(), manifest)
        return makeTextZip(payloadFiles + (HotfixConstants.HOTFIX_MANIFEST_FILE_NAME to manifestJson))
    }

    private fun zipPiPackage(entries: Map<String, ByteArray>): PiPackage {
        val bytes = makeZip(entries)
        return object : PiPackage {
            override fun manifest(): List<String> = emptyList()
            override fun open(path: String): InputStream = error("unused")
            override fun openArchive(): InputStream = ByteArrayInputStream(bytes)
        }
    }

    private fun setupBundledPiWithModels(
        base: File,
        version: String = "0.3.11-beta.1",
        versionCode: Int = 10,
        bundledDsn: String = TEST_BUNDLED_SENTRY_DSN,
    ): Pair<PiInstaller, File> {
        every { AppPaths.ROOT } returns base
        val bundledInterface = """
            {
              "interface_version": 2,
              "name": "PetitMeow",
              "version": "$version",
              "github": "https://github.com/huanxin886/PetitMeow",
              "telemetry": {
                "sentry": {
                  "dsn": "$bundledDsn",
                  "failure_attachments_sample_rate": "0.0"
                }
              },
              "resource": [
                { "name": "720P", "path": ["resource"] },
                { "name": "1080P", "path": ["resource", "resource_1080p"] }
              ],
              "task": [
                { "name": "BundledTask", "entry": "Start" }
              ]
            }
        """.trimIndent()
        val pkg = zipPiPackage(
            mapOf(
                "interface.json" to bundledInterface.toByteArray(Charsets.UTF_8),
                "resource/pipeline/main.json" to """{"Start":{"action":"DoNothing"}}""".toByteArray(Charsets.UTF_8),
                "resource/model/fish_det.onnx" to ByteArray(64) { 0x5A },
                "resource_1080p/image/mail.png" to "bundled-1080".toByteArray(Charsets.UTF_8),
            ),
        )
        val installer = PiInstaller(pkg = pkg, versionCode = versionCode)
        val piRoot = installer.ensureInstalled()
        File(piRoot, "overrides/profiles/1280x720.json").apply {
            parentFile!!.mkdirs()
            writeText("""{"user_calib":true}""")
        }
        return installer to piRoot
    }

    private fun validHotfixInterface(
        version: String,
        dsn: String = TEST_BUNDLED_SENTRY_DSN,
    ): String = """
        {
          "interface_version": 2,
          "name": "PetitMeow",
          "version": "$version",
          "github": "https://github.com/huanxin886/PetitMeow",
          "telemetry": {
            "sentry": {
              "dsn": "$dsn",
              "failure_attachments_sample_rate": "0.0"
            }
          },
          "resource": [
            { "name": "720P", "path": ["resource"] }
          ],
          "task": [
            { "name": "HotfixTask", "entry": "Start" }
          ]
        }
    """.trimIndent()

    @Test
    fun `installs valid hotfix with hotfix json and lite zip while preserving onnx models and overrides`() {
        val base = temp.newFolder("ext_valid")
        val (installer, piRoot) = setupBundledPiWithModels(base)
        val bundledSha = installer.resourceManager.bundledManifest().manifestSha256

        // 1. 安装携带 hotfix.json 的标准轻量热更包
        val hotfixBytes = buildHotfixZip(
            version = "0.3.12",
            payloadFiles = mapOf(
                "interface.json" to validHotfixInterface("0.3.12"),
                "resource/pipeline/main.json" to """{"Start":{"next":["HotfixNode"]}}""",
                "resource/data/task_profiles/routine.json" to """{"patched":true}""",
            ),
        )
        val hotfixSha = sha256Hex(hotfixBytes)
        val zipFile = File(base, "petitmeow-hotfix-v0.3.12.zip").apply { writeBytes(hotfixBytes) }

        val installed = HotfixOverlayManager.installFromFile(
            zipFile = zipFile,
            source = HotfixSource.GITHUB,
            expectedArchiveSha256 = hotfixSha,
            baseDir = base,
            baseBundledManifestSha256 = bundledSha,
        )

        assertEquals("0.3.12", installed.meta.hotfixVersion)
        assertEquals("github", installed.meta.source)
        assertEquals(hotfixSha, installed.meta.archiveSha256)
        assertEquals(bundledSha, installed.meta.baseBundledManifestSha256)
        assertEquals(hotfixSha, HotfixOverlayManager.currentFingerprint(piRoot))
        assertTrue(File(piRoot, "hotfix/hotfix-meta.json").isFile)
        assertTrue(File(piRoot, "hotfix/resource/pipeline/main.json").isFile)

        // 内置 ONNX 模型与 overrides 必须毫发无损
        assertEquals(64L, File(piRoot, "resource/model/fish_det.onnx").length())
        assertEquals("""{"user_calib":true}""", File(piRoot, "overrides/profiles/1280x720.json").readText())

        // 2. 向后兼容无 hotfix.json 的 *-lite.zip
        val liteZip = makeTextZip(
            mapOf(
                "interface.json" to validHotfixInterface("0.3.13"),
                "manifest.json" to """{"version":"0.3.13","pack_variant":"lite","excluded_models":["fish_det.onnx"]}""",
                "resource/pipeline/lite.json" to """{"lite":true}""",
            ),
        )
        val liteRes = HotfixOverlayManager.installFromStream(
            input = ByteArrayInputStream(liteZip),
            source = HotfixSource.LOCAL_ZIP,
            baseDir = base,
            baseBundledManifestSha256 = bundledSha,
        )
        assertEquals("0.3.13", liteRes.meta.hotfixVersion)
        assertEquals(0L, liteRes.meta.minAgentAbiRev)
        assertEquals(sha256Hex(liteZip), HotfixOverlayManager.currentFingerprint(piRoot))
        assertTrue(File(piRoot, "hotfix/resource/pipeline/lite.json").isFile)
        assertFalse(File(piRoot, "hotfix/resource/data/task_profiles/routine.json").exists())
        assertEquals(64L, File(piRoot, "resource/model/fish_det.onnx").length())
        assertEquals("""{"user_calib":true}""", File(piRoot, "overrides/profiles/1280x720.json").readText())

        // 3. ResourcePackManager.importFromStream 自动路由无 ONNX lite/hotfix 包至 pi/hotfix/ 而不清空内置 ONNX
        val routed = ResourcePackManager.importFromStream(
            input = ByteArrayInputStream(hotfixBytes),
            versionCode = 10,
            baseDir = base,
            bundledManifestSha256 = bundledSha,
        )
        assertTrue(routed.installedAsHotfix)
        assertEquals("0.3.12", routed.hotfixVersion)
        assertFalse(ResourcePackManager.isCustomPackInstalled(base))
        assertEquals(64L, File(piRoot, "resource/model/fish_det.onnx").length())
    }

    @Test
    fun `five security gates reject unsafe or incompatible hotfix packages and preserve existing hotfix`() {
        val base = temp.newFolder("ext_gates")
        val (_, piRoot) = setupBundledPiWithModels(base)

        // 先装一个健康的 v1 热更，验证后续拦截失败绝不破坏既有热更
        val healthyBytes = buildHotfixZip(
            version = "0.3.12",
            payloadFiles = mapOf("resource/pipeline/main.json" to """{"v":1}"""),
        )
        val healthyRes = HotfixOverlayManager.installFromStream(
            input = ByteArrayInputStream(healthyBytes),
            source = HotfixSource.LOCAL_ZIP,
            baseDir = base,
        )
        val healthyFp = healthyRes.meta.archiveSha256

        fun assertRejected(expectedCode: HotfixRejectionCode, block: () -> Unit) {
            val thrown = try {
                block()
                null
            } catch (e: HotfixValidationException) {
                e
            }
            assertNotNull("Expected HotfixValidationException($expectedCode)", thrown)
            assertEquals(expectedCode, thrown!!.code)
            assertEquals("Existing hotfix must remain intact", healthyFp, HotfixOverlayManager.currentFingerprint(piRoot))
        }

        // Gate 1: Zip-Slip 路径穿越
        val traversalZip = makeTextZip(mapOf("../escape.json" to "{}", "resource/a.json" to "{}"))
        assertRejected(HotfixRejectionCode.UNSAFE_ZIP_ENTRY) {
            HotfixOverlayManager.installFromStream(ByteArrayInputStream(traversalZip), baseDir = base)
        }

        // Gate 2: 禁止 .so / .onnx / .sh / .dex / .exe 等混入轻热更层
        for (ext in listOf("so", "onnx", "dex", "jar", "apk", "sh", "ps1", "exe")) {
            val forbiddenZip = makeTextZip(mapOf("resource/evil.$ext" to "binary"))
            assertRejected(HotfixRejectionCode.FORBIDDEN_FILE_TYPE) {
                HotfixOverlayManager.installFromStream(ByteArrayInputStream(forbiddenZip), baseDir = base)
            }
        }

        // Gate 3a: 在线源缺失 SHA-256 拒绝
        assertRejected(HotfixRejectionCode.ARCHIVE_SHA256_MISSING) {
            HotfixOverlayManager.installFromStream(
                input = ByteArrayInputStream(healthyBytes),
                source = HotfixSource.GITHUB,
                expectedArchiveSha256 = null,
                baseDir = base,
            )
        }

        // Gate 3b: 全包 SHA-256 不匹配拒绝
        assertRejected(HotfixRejectionCode.ARCHIVE_SHA256_MISMATCH) {
            HotfixOverlayManager.installFromStream(
                input = ByteArrayInputStream(healthyBytes),
                source = HotfixSource.GITHUB,
                expectedArchiveSha256 = "0".repeat(64),
                baseDir = base,
            )
        }

        // Gate 3c: hotfix.json 子文件 SHA-256 篡改拒绝
        val badChildHashZip = buildHotfixZip(
            version = "0.3.13",
            payloadFiles = mapOf("resource/pipeline/main.json" to """{"v":2}"""),
            tamperManifestEntries = { entries -> entries.map { it.copy(sha256 = "f".repeat(64)) } },
        )
        assertRejected(HotfixRejectionCode.FILE_MISSING_OR_HASH_MISMATCH) {
            HotfixOverlayManager.installFromStream(ByteArrayInputStream(badChildHashZip), baseDir = base)
        }

        // Gate 3d: hotfix.json 声明文件缺失拒绝
        val missingChildZip = buildHotfixZip(
            version = "0.3.13",
            payloadFiles = mapOf("resource/pipeline/main.json" to """{"v":2}"""),
            tamperManifestEntries = { entries ->
                entries + HotfixFileEntry("resource/pipeline/missing.json", 2L, "a".repeat(64))
            },
        )
        assertRejected(HotfixRejectionCode.FILE_MISSING_OR_HASH_MISMATCH) {
            HotfixOverlayManager.installFromStream(ByteArrayInputStream(missingChildZip), baseDir = base)
        }

        // Gate 3e: hotfix.json 声明负 size 显式拒绝
        val negSizeZip = buildHotfixZip(
            version = "0.3.13",
            payloadFiles = mapOf("resource/pipeline/main.json" to """{"v":2}"""),
            tamperManifestEntries = { entries -> entries.map { it.copy(size = -1L) } },
        )
        assertRejected(HotfixRejectionCode.INVALID_MANIFEST) {
            HotfixOverlayManager.installFromStream(ByteArrayInputStream(negSizeZip), baseDir = base)
        }

        // Gate 3f: 归档夹带未在 hotfix.json 声明的多余负载文件拒绝
        val declaredOnlyBytes = """{"v":2}""".toByteArray(Charsets.UTF_8)
        val extraManifest = HotfixPackageManifest(
            schemaVersion = 1,
            hotfixVersion = "0.3.13",
            minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
            files = listOf(HotfixFileEntry("resource/pipeline/main.json", declaredOnlyBytes.size.toLong(), sha256Hex(declaredOnlyBytes))),
        )
        val extraFileZip = makeTextZip(
            mapOf(
                HotfixConstants.HOTFIX_MANIFEST_FILE_NAME to AppJson.DefaultEncoded.encodeToString(HotfixPackageManifest.serializer(), extraManifest),
                "resource/pipeline/main.json" to """{"v":2}""",
                "resource/pipeline/smuggled.json" to """{"evil":true}""",
            ),
        )
        assertRejected(HotfixRejectionCode.FILE_MISSING_OR_HASH_MISMATCH) {
            HotfixOverlayManager.installFromStream(ByteArrayInputStream(extraFileZip), baseDir = base)
        }

        // Gate 4a: min_agent_abi_rev 高于当前 APK 拒绝
        val futureAbiZip = buildHotfixZip(
            version = "0.3.13",
            minAgentAbiRev = 9999_99_99_99L,
            payloadFiles = mapOf("resource/pipeline/main.json" to """{"v":2}"""),
        )
        assertRejected(HotfixRejectionCode.AGENT_ABI_TOO_OLD) {
            HotfixOverlayManager.installFromStream(
                input = ByteArrayInputStream(futureAbiZip),
                baseDir = base,
                policy = HotfixInstallPolicy(currentAgentAbiRev = 2026122208L),
            )
        }

        // Gate 4b: required_custom_actions 与 required_custom_recognitions 不在白名单拒绝
        val unknownActionZip = buildHotfixZip(
            version = "0.3.13",
            requiredActions = listOf("PetitFutureNonExistentAction"),
            payloadFiles = mapOf("resource/pipeline/main.json" to """{"v":2}"""),
        )
        assertRejected(HotfixRejectionCode.UNSUPPORTED_CUSTOM_CAPABILITY) {
            HotfixOverlayManager.installFromStream(ByteArrayInputStream(unknownActionZip), baseDir = base)
        }
        val unknownRecZip = buildHotfixZip(
            version = "0.3.13",
            requiredRecognitions = listOf("PetitFutureCustomRecognition"),
            payloadFiles = mapOf("resource/pipeline/main.json" to """{"v":2}"""),
        )
        assertRejected(HotfixRejectionCode.UNSUPPORTED_CUSTOM_CAPABILITY) {
            HotfixOverlayManager.installFromStream(ByteArrayInputStream(unknownRecZip), baseDir = base)
        }

        // Gate 5a: interface_version != 2 拒绝
        val badVerInterface = buildHotfixZip(
            version = "0.3.13",
            payloadFiles = mapOf("interface.json" to """{"interface_version":1,"name":"old"}"""),
        )
        assertRejected(HotfixRejectionCode.INVALID_INTERFACE_JSON) {
            HotfixOverlayManager.installFromStream(ByteArrayInputStream(badVerInterface), baseDir = base)
        }

        // Gate 5b: 恶意 HTTP 外链拒绝
        val httpUrlInterface = buildHotfixZip(
            version = "0.3.13",
            payloadFiles = mapOf(
                "interface.json" to """{"interface_version":2,"description":"visit http://evil.example.com"}""",
            ),
        )
        assertRejected(HotfixRejectionCode.DISALLOWED_INTERFACE_URL) {
            HotfixOverlayManager.installFromStream(ByteArrayInputStream(httpUrlInterface), baseDir = base)
        }

        // Gate 5c: 回环、第三方任意公网 Sentry DSN 或省略 failure_attachments_sample_rate 一律拒绝
        val badDsnInterface = buildHotfixZip(
            version = "0.3.13",
            payloadFiles = mapOf(
                "interface.json" to """
                    {"interface_version":2,"telemetry":{"sentry":{"dsn":"https://0123456789abcdef0123456789abcdef@127.0.0.1/1","failure_attachments_sample_rate":"0.0"}}}
                """.trimIndent(),
            ),
        )
        assertRejected(HotfixRejectionCode.DISALLOWED_INTERFACE_URL) {
            HotfixOverlayManager.installFromStream(ByteArrayInputStream(badDsnInterface), baseDir = base)
        }
        val thirdPartyDsnInterface = buildHotfixZip(
            version = "0.3.13",
            payloadFiles = mapOf(
                "interface.json" to validHotfixInterface(
                    version = "0.3.13",
                    dsn = "https://pmk_fedcba9876543210fedcba9876543210@evil-sentry.example.com/99",
                ),
            ),
        )
        assertRejected(HotfixRejectionCode.DISALLOWED_INTERFACE_URL) {
            HotfixOverlayManager.installFromStream(ByteArrayInputStream(thirdPartyDsnInterface), baseDir = base)
        }
        val omittedSampleRateInterface = buildHotfixZip(
            version = "0.3.13",
            payloadFiles = mapOf(
                "interface.json" to """{"interface_version":2,"telemetry":{"sentry":{"dsn":""}}}""",
            ),
        )
        assertRejected(HotfixRejectionCode.DISALLOWED_INTERFACE_URL) {
            HotfixOverlayManager.installFromStream(ByteArrayInputStream(omittedSampleRateInterface), baseDir = base)
        }

        // installFromStagedLocked 显式复核总字节上限（封堵 ResourcePackManager 1 GiB 绕过）
        val oversizedStage = temp.newFolder("oversized_stage").apply {
            File(this, "resource/big.json").apply {
                parentFile!!.mkdirs()
                writeBytes(ByteArray(2048) { 'a'.code.toByte() })
            }
        }
        assertRejected(HotfixRejectionCode.UNSAFE_ZIP_ENTRY) {
            HotfixOverlayManager.installFromStagedLocked(
                payloadRoot = oversizedStage,
                archiveSha256 = "e".repeat(64),
                source = HotfixSource.LOCAL_ZIP,
                expectedArchiveSha256 = null,
                baseDir = base,
                baseBundledManifestSha256 = null,
                policy = HotfixInstallPolicy(maxTotalBytes = 1024L),
            )
        }

        // 无残留 staging/backup 目录
        val stale = base.listFiles { f -> f.name.startsWith("pi.hotfix.") }.orEmpty()
        assertTrue("No staging/backup residue expected, found: ${stale.map { it.name }}", stale.isEmpty())
    }

    @Test
    fun `rollback restores clean bundled baseline and bundled upgrade retires superseded hotfix`() {
        val base = temp.newFolder("ext_lifecycle")
        val (installerV1, piRoot) = setupBundledPiWithModels(base, version = "0.3.11-beta.1", versionCode = 10)
        val bundledShaV1 = installerV1.resourceManager.bundledManifest().manifestSha256

        // 安装 v0.3.12 热更
        val hotfixV12 = buildHotfixZip(
            version = "0.3.12",
            payloadFiles = mapOf("resource/pipeline/main.json" to """{"patched":12}"""),
        )
        HotfixOverlayManager.installFromStream(
            input = ByteArrayInputStream(hotfixV12),
            source = HotfixSource.LOCAL_ZIP,
            baseDir = base,
            baseBundledManifestSha256 = bundledShaV1,
        )
        assertNotNull(HotfixOverlayManager.readInstalledMeta(base))

        // PiInstaller 保护 hotfix/ 不被同版本 inspect/cleanup 误判为废弃文件
        assertTrue("hotfix" in PiInstaller.PROTECTED_ROOT_ENTRIES)
        val report = installerV1.resourceManager.inspect()
        assertTrue(report.obsoleteFiles.isEmpty())
        assertTrue("hotfix" in report.protectedEntriesPresent)

        // 1. 一键回滚毫秒删除 pi/hotfix/
        assertTrue(HotfixOverlayManager.rollbackToBundled(base))
        assertFalse("Hotfix directory must be deleted on rollback", File(piRoot, "hotfix").exists())
        assertNull(HotfixOverlayManager.readInstalledMeta(base))
        assertNull(HotfixOverlayManager.currentFingerprint(piRoot))
        assertFalse(HotfixOverlayManager.rollbackToBundled(base))
        assertEquals(64L, File(piRoot, "resource/model/fish_det.onnx").length())

        // 2. 重新装上 v0.3.12 热更，验证 APK 升级自动退场策略
        HotfixOverlayManager.installFromStream(
            input = ByteArrayInputStream(hotfixV12),
            source = HotfixSource.LOCAL_ZIP,
            baseDir = base,
            baseBundledManifestSha256 = bundledShaV1,
        )
        // 同 SHA 不退场
        assertFalse(HotfixOverlayManager.retireIfSupersededByBundled(base, bundledShaV1, "0.3.12"))
        assertNotNull(HotfixOverlayManager.readInstalledMeta(base))
        // 新 SHA 但内置版本仍低于热更版本 -> 不退场
        assertFalse(HotfixOverlayManager.retireIfSupersededByBundled(base, "b".repeat(64), "0.3.11"))
        assertNotNull(HotfixOverlayManager.readInstalledMeta(base))

        // 模拟 APK 升级到内置 0.3.12 -> PiInstaller.ensureInstalled() 自动清理过期热更
        val (_, _) = setupBundledPiWithModels(base, version = "0.3.12", versionCode = 11)
        assertNull("Superseded hotfix must be retired automatically on bundled upgrade", HotfixOverlayManager.readInstalledMeta(base))
        assertFalse(File(piRoot, "hotfix").exists())
        assertEquals("""{"user_calib":true}""", File(piRoot, "overrides/profiles/1280x720.json").readText())

        // 3. 无 hotfix.json 且无版本号的合成 lite-<hash> 热更在内置 SHA 变更时自动退场
        val syntheticLite = makeTextZip(mapOf("resource/pipeline/lite_only.json" to """{"lite":1}"""))
        val syntheticRes = HotfixOverlayManager.installFromStream(
            input = ByteArrayInputStream(syntheticLite),
            source = HotfixSource.LOCAL_ZIP,
            baseDir = base,
            baseBundledManifestSha256 = "c".repeat(64),
        )
        assertTrue(syntheticRes.meta.hotfixVersion.startsWith("lite-"))
        assertFalse(HotfixOverlayManager.retireIfSupersededByBundled(base, "c".repeat(64), "0.3.13"))
        assertTrue(HotfixOverlayManager.retireIfSupersededByBundled(base, "d".repeat(64), "0.3.13"))
        assertFalse(File(piRoot, "hotfix").exists())

        // 4. baseBundledManifestSha256 为 null 时仅严格大于（bundledVer > hotfixVer）退场，同版本不误清
        val noBaseDir = temp.newFolder("ext_nobase")
        HotfixOverlayManager.installFromStream(
            input = ByteArrayInputStream(hotfixV12),
            source = HotfixSource.LOCAL_ZIP,
            baseDir = noBaseDir,
            baseBundledManifestSha256 = null,
        )
        assertNull(HotfixOverlayManager.readInstalledMeta(noBaseDir)!!.baseBundledManifestSha256)
        assertFalse(HotfixOverlayManager.retireIfSupersededByBundled(noBaseDir, "e".repeat(64), "0.3.12"))
        assertTrue(HotfixOverlayManager.retireIfSupersededByBundled(noBaseDir, "e".repeat(64), "0.3.13"))
        assertFalse(File(noBaseDir, "pi/hotfix").exists())
    }

    @Test
    fun `HotfixOverlayProjectSource prefers hotfix overlay and safely falls back on corrupted interface json`() {
        val base = temp.newFolder("ext_source")
        val (_, piRoot) = setupBundledPiWithModels(base, version = "0.3.11-beta.1")

        // 安装正常热更 interface.json -> 优先读 hotfix
        val hotfixBytes = buildHotfixZip(
            version = "0.3.12",
            payloadFiles = mapOf(
                "interface.json" to validHotfixInterface("0.3.12"),
                "resource/notes.txt" to "from-hotfix",
            ),
        )
        HotfixOverlayManager.installFromStream(ByteArrayInputStream(hotfixBytes), baseDir = base)

        val source = HotfixOverlayProjectSource(piRoot)
        val loadedHotfix = ProjectLoader(source).load() as ProjectLoadResult.Ready
        assertEquals("0.3.12", loadedHotfix.definition.version)
        assertEquals(listOf("HotfixTask"), loadedHotfix.definition.tasks.map { it.name })
        assertEquals("from-hotfix", source.read("resource/notes.txt"))

        // 模拟 hotfix/interface.json 被异常截断损坏 -> 必须安全回退至内置 interface.json 不把 App 锁死（含 ././ 与 foo/../ 路径规范化）
        File(piRoot, "hotfix/interface.json").writeText("{corrupted-json")
        val loadedFallback = ProjectLoader(source).load() as ProjectLoadResult.Ready
        assertEquals("0.3.11-beta.1", loadedFallback.definition.version)
        assertEquals(listOf("BundledTask"), loadedFallback.definition.tasks.map { it.name })
        for (aliasPath in listOf("././interface.json", "foo/../interface.json")) {
            val fallbackText = source.tryReadText(aliasPath).getOrThrow()
            assertNotNull("Expected bundled fallback for $aliasPath", fallbackText)
            assertTrue("Alias path $aliasPath must fall back to bundled interface.json", fallbackText!!.contains("BundledTask"))
        }
    }

    @Test
    fun `PetitAgentEnv layer ordering env vars PiMirror and MaaRunner fingerprint rebuild are consistent`() {
        val base = temp.newFolder("ext_env")
        val (_, piRoot) = setupBundledPiWithModels(base)

        val bundledRes = File(piRoot, "resource").absolutePath
        val bundled1080 = File(piRoot, "resource_1080p").absolutePath
        val hotfixRes = File(piRoot, "hotfix/resource").apply { mkdirs() }
        val hotfix1080 = File(piRoot, "hotfix/resource_1080p").apply { mkdirs() }
        val overridesRes = File(piRoot, "overrides/resource").apply {
            File(this, "pipeline/custom.json").apply {
                parentFile!!.mkdirs()
                writeText("{}")
            }
        }
        File(hotfixRes, "pipeline/fix.json").apply {
            parentFile!!.mkdirs()
            writeText("""{"fix":1}""")
        }
        File(hotfix1080, "image/mail.png").apply {
            parentFile!!.mkdirs()
            writeText("hotfix-1080")
        }

        // 1. 1080p 场景：strict order bundled -> 1080p -> hotfix/resource -> hotfix/resource_1080p -> overrides
        val with1080 = PetitAgentEnv.appendOverridesLayer(piRoot, listOf(bundledRes, bundled1080))
        assertEquals(
            listOf(
                bundledRes,
                bundled1080,
                hotfixRes.absolutePath,
                hotfix1080.absolutePath,
                overridesRes.absolutePath,
            ),
            with1080,
        )
        // 幂等性
        assertEquals(with1080, PetitAgentEnv.appendOverridesLayer(piRoot, with1080))

        // 2. 仅 720p 场景：不注入 hotfix/resource_1080p
        val only720 = PetitAgentEnv.appendOverridesLayer(piRoot, listOf(bundledRes))
        assertEquals(
            listOf(
                bundledRes,
                hotfixRes.absolutePath,
                overridesRes.absolutePath,
            ),
            only720,
        )

        // 3. C++ 环境变量注入 PETIT_HOTFIX_DIR 与 PETIT_HOTFIX_1080P_DIR
        val env = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
        )
        assertEquals(hotfixRes.absolutePath, env[PetitAgentEnv.KEY_HOTFIX_DIR])
        assertEquals(hotfix1080.absolutePath, env[PetitAgentEnv.KEY_HOTFIX_1080P_DIR])

        // 4. PiMirror 纳入 hotfix/ 且感知热更内容变化；镜像模式路径正确映射至 effectivePiRoot
        val fpBefore = PiMirror.computeFingerprint(piRoot)
        val archiveOut = ByteArrayOutputStream()
        PiMirror.writeArchive(piRoot, archiveOut)
        val mirrorBase = temp.newFolder("mirror_base")
        val staged = PiMirror.stageFromStream(
            input = ByteArrayInputStream(archiveOut.toByteArray()),
            mirrorBaseDir = mirrorBase,
            fingerprint = fpBefore,
            currentUid = 2000,
        )
        assertTrue(File(staged, "hotfix/resource/pipeline/fix.json").isFile)
        assertTrue(File(staged, "hotfix/resource_1080p/image/mail.png").isFile)

        // 修改热更文件后指纹必须变化
        File(hotfixRes, "pipeline/fix.json").writeText("""{"fix":2}""")
        assertNotEquals(fpBefore, PiMirror.computeFingerprint(piRoot))

        val mirroredRoot = File(temp.root, "sim_tmp/pi")
        val mirroredPaths = resolveEffectiveResourcePaths(
            localPiRoot = piRoot,
            effectivePiRoot = mirroredRoot,
            planBundlePaths = listOf("resource", "resource_1080p"),
        )
        assertEquals(
            listOf(
                File(mirroredRoot, "resource").absolutePath,
                File(mirroredRoot, "resource_1080p").absolutePath,
                File(mirroredRoot, "hotfix/resource").absolutePath,
                File(mirroredRoot, "hotfix/resource_1080p").absolutePath,
                File(mirroredRoot, "overrides/resource").absolutePath,
            ),
            mirroredPaths,
        )

        // 5. MaaRunner 即使路径完全一致，热更指纹变化也必须强制重建 MaaResource
        assertFalse(
            shouldRebuildMaaResource(
                hasResource = true,
                loadedResourcePaths = with1080,
                effectiveResourcePaths = with1080,
                loadedHotfixFingerprint = "sha-v1",
                currentHotfixFingerprint = "sha-v1",
            ),
        )
        assertTrue(
            shouldRebuildMaaResource(
                hasResource = true,
                loadedResourcePaths = with1080,
                effectiveResourcePaths = with1080,
                loadedHotfixFingerprint = "sha-v1",
                currentHotfixFingerprint = "sha-v2",
            ),
        )
        assertTrue(
            shouldRebuildMaaResource(
                hasResource = true,
                loadedResourcePaths = with1080,
                effectiveResourcePaths = with1080,
                loadedHotfixFingerprint = "sha-v1",
                currentHotfixFingerprint = null,
            ),
        )
    }

    @Test
    fun `default hotfix capability allowlist matches Phase H3 custom actions and recognitions`() {
        assertEquals(62, HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS.size)
        assertTrue("PetitBackpackScan" in HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS)
        assertTrue("PetitShopItemScan" in HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS)
        assertTrue("PetitFurnitureDyeing" in HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS)
        assertTrue("PetitGlenSellDishes" in HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS)
        assertTrue("PetitNeighborPreferenceScan" in HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS)
        assertTrue("PetitValueCook" in HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS)
        assertTrue("PetitCookingInventoryScan" in HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS)
        assertTrue("PetitCookingRecipeScan" in HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS)
        assertTrue("PetitRecipeExplore" in HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS)
        assertTrue("PetitCraftQueue" in HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS)
        assertTrue("PetitMusicPlay" in HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS)
        assertTrue("PetitIslandHdStitch" in HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS)
        assertTrue("PetitWoodcutPickup" in HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS)
        assertTrue("PetitSixPondFishing" in HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS)
        assertFalse("PetitSixPondCalibrate" in HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS)
        assertTrue("PetitGuardInterruptAction" in HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS)
        assertTrue("PetitMaskedInputAction" in HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS)
        assertEquals(
            setOf(
                "PetitSafeClaimButtonReco",
                "PetitGiftBadgeReco",
                "PetitMeteorItemReco",
            ),
            HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_RECOGNITIONS,
        )

        val base = temp.newFolder("ext_h3_caps")
        setupBundledPiWithModels(base)

        // 默认白名单必须放行 Phase H3 新增的 2 个 CustomAction 与 3 个 CustomRecognition
        val h3HotfixZip = buildHotfixZip(
            version = "0.3.14",
            requiredActions = listOf("PetitGuardInterruptAction", "PetitMaskedInputAction"),
            requiredRecognitions = listOf(
                "PetitSafeClaimButtonReco",
                "PetitGiftBadgeReco",
                "PetitMeteorItemReco",
            ),
            payloadFiles = mapOf(
                "interface.json" to validHotfixInterface("0.3.14"),
                "resource/pipeline/h3_native.json" to """{"ClaimMailNative":{"action":"DoNothing"}}""",
            ),
        )
        val installed = HotfixOverlayManager.installFromStream(
            input = ByteArrayInputStream(h3HotfixZip),
            source = HotfixSource.LOCAL_ZIP,
            baseDir = base,
        )
        assertEquals("0.3.14", installed.meta.hotfixVersion)
        assertEquals(
            listOf("PetitGuardInterruptAction", "PetitMaskedInputAction"),
            installed.meta.requiredCustomActions,
        )
        assertEquals(
            listOf("PetitSafeClaimButtonReco", "PetitGiftBadgeReco", "PetitMeteorItemReco"),
            installed.meta.requiredCustomRecognitions,
        )

        // 未知 CustomRecognition 仍必须被默认能力门禁严格拒绝
        val unknownRecZip = buildHotfixZip(
            version = "0.3.15",
            requiredRecognitions = listOf("PetitSafeClaimButtonReco", "PetitUnknownFutureReco"),
            payloadFiles = mapOf("resource/pipeline/h3_bad.json" to """{"v":1}"""),
        )
        val thrown = try {
            HotfixOverlayManager.installFromStream(ByteArrayInputStream(unknownRecZip), baseDir = base)
            null
        } catch (e: HotfixValidationException) {
            e
        }
        assertNotNull("Expected UNSUPPORTED_CUSTOM_CAPABILITY for unknown custom recognition", thrown)
        assertEquals(HotfixRejectionCode.UNSUPPORTED_CUSTOM_CAPABILITY, thrown!!.code)
    }

    private companion object {
        const val TEST_BUNDLED_SENTRY_DSN = "https://pmk_0123456789abcdef0123456789abcdef@sentry.example.com/42"
    }
}
