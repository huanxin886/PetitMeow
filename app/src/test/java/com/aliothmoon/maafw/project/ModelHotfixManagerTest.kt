package com.aliothmoon.maafw.project

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.remote.internal.PiMirror
import com.aliothmoon.maafw.remote.shouldRebuildMaaResource
import com.aliothmoon.maafw.runner.AiModelIds
import com.aliothmoon.maafw.runner.ModelPrecision
import com.aliothmoon.maafw.runner.ModelVariantScanner
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.runner.resolveEffectiveResourcePaths
import io.github.huanxin886.petitmeow.core.crypto.sha256Hex
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.mockk.every
import io.mockk.mockkObject
import io.mockk.unmockkObject
import org.junit.After
import org.junit.Assert.assertArrayEquals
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
import java.io.IOException
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class ModelHotfixManagerTest {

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

    /** 构造带合法 ONNX ModelProto 顶层字段头（field 1 ir_version=8 + field 2 producer_name）的确定性测试字节。 */
    private fun validOnnxBytes(tag: String): ByteArray {
        val payload = tag.toByteArray(Charsets.UTF_8)
        require(payload.size < 120)
        return byteArrayOf(
            0x08, 0x08, // field 1 (ir_version, varint) = 8
            0x12, payload.size.toByte(), // field 2 (producer_name, length-delimited)
        ) + payload
    }

    /** 构造标准 14+ 字节 BMP 文件头（`"BM"` + little-endian 文件总字节数 + 4 字节保留 0）。 */
    private fun canonicalBmpDisguisedAsOnnx(totalSize: Int = 64): ByteArray {
        val bytes = ByteArray(totalSize)
        bytes[0] = 0x42 // 'B'
        bytes[1] = 0x4D // 'M'
        bytes[2] = (totalSize and 0xFF).toByte()
        bytes[3] = ((totalSize ushr 8) and 0xFF).toByte()
        bytes[4] = ((totalSize ushr 16) and 0xFF).toByte()
        bytes[5] = ((totalSize ushr 24) and 0xFF).toByte()
        // bytes[6..9] = 0 (reserved)
        bytes[10] = 54
        return bytes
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

    private fun setupBasePi(base: File): File {
        every { AppPaths.ROOT } returns base
        val piRoot = File(base, "pi").apply { mkdirs() }
        File(piRoot, "interface.json").writeText("""{"interface_version":2,"name":"PetitMeow","version":"0.3.11-beta.1"}""")
        File(piRoot, "resource/model/coastal/coastal_seg_int8.onnx").apply {
            parentFile!!.mkdirs()
            writeBytes(validOnnxBytes("bundled-coastal-v1"))
        }
        File(piRoot, "resource/model/coastal/beach_seg_int8.onnx").apply {
            parentFile!!.mkdirs()
            writeBytes(validOnnxBytes("bundled-beach-v1"))
        }
        File(piRoot, "hotfix/resource/pipeline/fix.json").apply {
            parentFile!!.mkdirs()
            writeText("""{"cfg_hotfix":true}""")
        }
        File(piRoot, "overrides/profiles/1280x720.json").apply {
            parentFile!!.mkdirs()
            writeText("""{"override":true}""")
        }
        return piRoot
    }

    @Test
    fun `built-in model catalog matches 4 groups with 11 standard and 8 optional fp32 entries without retired reticle_cls`() {
        assertEquals(19, BuiltInModelCatalog.ENTRIES.size)
        assertEquals(11, BuiltInModelCatalog.STANDARD_ENTRIES.size)
        assertEquals(8, BuiltInModelCatalog.ENTRIES.count { it.isOptionalFp32 })
        assertEquals(setOf("fishing", "woodcutting", "explore", "ocr"), BuiltInModelCatalog.ENTRIES.map { it.group.wire }.toSet())
        assertEquals("beach_seg_int8", BuiltInModelCatalog.findByFileName("petitmeow-model-beach_seg_int8-v0.3.12.onnx")?.id)
        assertEquals("ocr_keys", BuiltInModelCatalog.findByFileName("keys.txt")?.id)
        assertNull(BuiltInModelCatalog.findById("reticle_cls_int8"))
        assertNull(BuiltInModelCatalog.findById("reticle_cls"))
    }

    @Test
    fun `single model install and rollback keep sibling hotfix models bundled models config hotfix and overrides intact`() {
        val base = temp.newFolder("model_single")
        val piRoot = setupBasePi(base)

        val coastalV2 = File(base, "coastal_v2.onnx").apply { writeBytes(validOnnxBytes("hotfix-coastal-v2")) }
        val beachV2 = File(base, "beach_v2.onnx").apply { writeBytes(validOnnxBytes("hotfix-beach-v2")) }

        val e1 = ModelHotfixManager.installSingleModelFile(
            sourceFile = coastalV2,
            relativePath = "model/coastal/coastal_seg_int8.onnx",
            version = "0.3.12",
            expectedSha256 = sha256Hex(coastalV2.readBytes()),
            source = HotfixSource.GITHUB,
            baseDir = base,
        )
        val e2 = ModelHotfixManager.installSingleModelFile(
            sourceFile = beachV2,
            relativePath = "model/coastal/beach_seg_int8.onnx",
            version = "0.3.12",
            expectedSha256 = sha256Hex(beachV2.readBytes()),
            source = HotfixSource.GITHUB,
            baseDir = base,
        )

        assertEquals("coastal_seg_int8", e1.id)
        assertEquals("fishing", e1.group)
        assertEquals("beach_seg_int8", e2.id)
        assertTrue(File(piRoot, "model-hotfix/model/coastal/coastal_seg_int8.onnx").isFile)
        assertTrue(File(piRoot, "model-hotfix/model/coastal/beach_seg_int8.onnx").isFile)
        val fpBoth = ModelHotfixManager.currentFingerprint(piRoot)
        assertNotNull(fpBoth)

        // 仅回滚 coastal_seg_int8：beach_seg_int8、配置热更、overrides 与内置模型全部不受影响
        assertTrue(ModelHotfixManager.rollbackSingleModel("coastal_seg_int8", base))
        assertFalse(File(piRoot, "model-hotfix/model/coastal/coastal_seg_int8.onnx").exists())
        assertTrue(File(piRoot, "model-hotfix/model/coastal/beach_seg_int8.onnx").isFile)
        assertTrue(File(piRoot, "hotfix/resource/pipeline/fix.json").isFile)
        assertTrue(File(piRoot, "overrides/profiles/1280x720.json").isFile)
        assertTrue(File(piRoot, "resource/model/coastal/coastal_seg_int8.onnx").isFile)
        val fpOne = ModelHotfixManager.currentFingerprint(piRoot)
        assertNotNull(fpOne)
        assertNotEquals(fpBoth, fpOne)

        // 回滚最后一个模型：自动清理空 pi/model-hotfix/ 且指纹回到 null
        assertTrue(ModelHotfixManager.rollbackSingleModel("beach_seg_int8", base))
        assertFalse(File(piRoot, "model-hotfix").exists())
        assertNull(ModelHotfixManager.currentFingerprint(piRoot))
        assertFalse(ModelHotfixManager.rollbackSingleModel("beach_seg_int8", base))
    }

    @Test
    fun `batch pack supports selectedModelIds subset and isolates partial model failures`() {
        val base = temp.newFolder("model_batch")
        val piRoot = setupBasePi(base)

        val chopTileBytes = validOnnxBytes("chop-tile-v2")
        val chopViewBytes = canonicalBmpDisguisedAsOnnx(64) // 恶意 BMP 伪装头
        val fishBytes = validOnnxBytes("fish-det-v2")

        val manifest = ModelPackManifest(
            schemaVersion = 1,
            version = "0.3.12",
            minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
            scope = "batch-test",
            models = listOf(
                ModelPackManifestEntry(
                    id = "chop_tile_seg_int8",
                    role = "chop_tile_segmenter_int8",
                    group = "woodcutting",
                    path = "model/tree/chop_tile_seg_int8.onnx",
                    precision = "int8",
                    version = "0.3.12",
                    size = chopTileBytes.size.toLong(),
                    sha256 = sha256Hex(chopTileBytes),
                    minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                ),
                ModelPackManifestEntry(
                    id = "chop_viewgen_seg_int8",
                    role = "chop_viewgen_segmenter_int8",
                    group = "woodcutting",
                    path = "model/tree/chop_viewgen_seg_int8.onnx",
                    precision = "int8",
                    version = "0.3.12",
                    size = chopViewBytes.size.toLong(),
                    sha256 = sha256Hex(chopViewBytes),
                    minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                ),
                ModelPackManifestEntry(
                    id = "fish_det_int8",
                    role = "fish_shadow_detector_int8",
                    group = "fishing",
                    path = "model/detect/fishing/fish_det_int8.onnx",
                    precision = "int8",
                    version = "0.3.12",
                    size = fishBytes.size.toLong(),
                    sha256 = sha256Hex(fishBytes),
                    minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                ),
            ),
        )
        val packBytes = makeZip(
            mapOf(
                ModelHotfixConstants.MODEL_PACK_MANIFEST_FILE_NAME to AppJson.DefaultEncoded
                    .encodeToString(ModelPackManifest.serializer(), manifest)
                    .toByteArray(Charsets.UTF_8),
                "model/tree/chop_tile_seg_int8.onnx" to chopTileBytes,
                "model/tree/chop_viewgen_seg_int8.onnx" to chopViewBytes,
                "model/detect/fishing/fish_det_int8.onnx" to fishBytes,
            ),
        )
        val packFile = File(base, "woodcutting-pack.zip").apply { writeBytes(packBytes) }

        // 仅选中 woodcutting 两个模型（跳过 fish_det_int8）；其中一个 BMP 伪装头失败，另一个合法模型仍必须提交成功！
        val report = ModelHotfixManager.installModelPackZip(
            zipFile = packFile,
            expectedArchiveSha256 = sha256Hex(packBytes),
            selectedModelIds = setOf("chop_tile_seg_int8", "chop_viewgen_seg_int8"),
            source = HotfixSource.GITHUB,
            baseDir = base,
        )

        assertEquals(listOf("chop_tile_seg_int8"), report.succeeded.map { it.id })
        assertEquals(1, report.failed.size)
        assertEquals("chop_viewgen_seg_int8", report.failed.single().modelId)
        assertEquals(ModelHotfixRejectionCode.INVALID_ONNX_HEADER, report.failed.single().code)
        assertEquals(listOf("fish_det_int8"), report.skipped)

        assertTrue(File(piRoot, "model-hotfix/model/tree/chop_tile_seg_int8.onnx").isFile)
        assertFalse(File(piRoot, "model-hotfix/model/tree/chop_viewgen_seg_int8.onnx").exists())
        assertFalse(File(piRoot, "model-hotfix/model/detect/fishing/fish_det_int8.onnx").exists())
    }

    @Test
    fun `security gates reject bmp spoof bad sha traversal forbidden extensions high abi and invalid keys`() {
        val base = temp.newFolder("model_gates")
        setupBasePi(base)

        fun assertRejected(expected: ModelHotfixRejectionCode, block: () -> Unit) {
            val thrown = try {
                block()
                null
            } catch (e: ModelHotfixValidationException) {
                e
            }
            assertNotNull("Expected ModelHotfixValidationException($expected)", thrown)
            assertEquals(expected, thrown!!.code)
        }

        // 1. BMP 伪装头拦截
        val bmpFile = File(base, "fake.onnx").apply { writeBytes(canonicalBmpDisguisedAsOnnx(96)) }
        assertRejected(ModelHotfixRejectionCode.INVALID_ONNX_HEADER) {
            ModelHotfixManager.installSingleModelFile(bmpFile, "model/coastal/coastal_seg_int8.onnx", baseDir = base)
        }

        // 2. 随机坏字节流（非 ONNX ModelProto varint tag）拦截
        val junkFile = File(base, "junk.onnx").apply { writeBytes(byteArrayOf(0xFF.toByte(), 0xFE.toByte(), 0x00, 0x01)) }
        assertRejected(ModelHotfixRejectionCode.INVALID_ONNX_HEADER) {
            ModelHotfixManager.installSingleModelFile(junkFile, "model/coastal/coastal_seg_int8.onnx", baseDir = base)
        }

        // 3. 坏 SHA-256 与在线源缺失 SHA-256 拦截
        val goodFile = File(base, "good.onnx").apply { writeBytes(validOnnxBytes("good-model")) }
        assertRejected(ModelHotfixRejectionCode.SHA256_MISMATCH) {
            ModelHotfixManager.installSingleModelFile(
                sourceFile = goodFile,
                relativePath = "model/coastal/coastal_seg_int8.onnx",
                expectedSha256 = "0".repeat(64),
                source = HotfixSource.GITHUB,
                baseDir = base,
            )
        }
        assertRejected(ModelHotfixRejectionCode.SHA256_MISSING) {
            ModelHotfixManager.installSingleModelFile(
                sourceFile = goodFile,
                relativePath = "model/coastal/coastal_seg_int8.onnx",
                expectedSha256 = null,
                source = HotfixSource.GITHUB,
                baseDir = base,
            )
        }

        // 4. 路径穿越与非法扩展名（.so / .dex / .apk / 非 keys.txt）拦截
        assertRejected(ModelHotfixRejectionCode.INVALID_RELATIVE_PATH) {
            ModelHotfixManager.installSingleModelFile(goodFile, "../escape.onnx", baseDir = base)
        }
        assertRejected(ModelHotfixRejectionCode.INVALID_RELATIVE_PATH) {
            ModelHotfixManager.installSingleModelFile(goodFile, "other/coastal_seg_int8.onnx", baseDir = base)
        }
        for (badPath in listOf("model/evil.so", "model/evil.dex", "model/evil.apk", "model/coastal/readme.txt")) {
            assertRejected(ModelHotfixRejectionCode.FORBIDDEN_FILE_TYPE) {
                ModelHotfixManager.installSingleModelFile(goodFile, badPath, baseDir = base)
            }
        }

        // 5. min_agent_abi_rev 高于当前 APK 拦截
        assertRejected(ModelHotfixRejectionCode.AGENT_ABI_TOO_OLD) {
            ModelHotfixManager.installSingleModelFile(
                sourceFile = goodFile,
                relativePath = "model/coastal/coastal_seg_int8.onnx",
                minAgentAbiRev = 9999_99_99_99L,
                baseDir = base,
                policy = ModelHotfixInstallPolicy(currentAgentAbiRev = 2026122208L),
            )
        }

        // 6. OCR keys.txt：合法 UTF-8 放行，无效 UTF-8 与超 4 MiB 一律拦截
        val badKeys = File(base, "bad_keys.txt").apply { writeBytes(byteArrayOf(0xC3.toByte(), 0x28)) }
        assertRejected(ModelHotfixRejectionCode.INVALID_KEYS_FILE) {
            ModelHotfixManager.installSingleModelFile(badKeys, ModelHotfixConstants.OCR_KEYS_RELATIVE_PATH, baseDir = base)
        }
        val oversizedKeys = File(base, "huge_keys.txt").apply {
            writeBytes(ByteArray((ModelHotfixConstants.MAX_OCR_KEYS_BYTES + 1L).toInt()) { 'a'.code.toByte() })
        }
        assertRejected(ModelHotfixRejectionCode.INVALID_KEYS_FILE) {
            ModelHotfixManager.installSingleModelFile(oversizedKeys, ModelHotfixConstants.OCR_KEYS_RELATIVE_PATH, baseDir = base)
        }
        val goodKeys = File(base, "keys.txt").apply { writeText("a\nb\nc\n", Charsets.UTF_8) }
        val keysEntry = ModelHotfixManager.installSingleModelFile(
            goodKeys,
            ModelHotfixConstants.OCR_KEYS_RELATIVE_PATH,
            baseDir = base,
        )
        assertEquals("ocr_keys", keysEntry.id)
        assertEquals("ocr", keysEntry.group)
    }

    @Test
    fun `metadata write failure restores previous model file or removes newly written file without backup residue`() {
        val base = temp.newFolder("model_meta_fail")
        val piRoot = setupBasePi(base)

        val v1Bytes = validOnnxBytes("coastal-v1")
        val v2Bytes = validOnnxBytes("coastal-v2-fail")
        val brandNewBytes = validOnnxBytes("chop-new-fail")
        val v1File = File(base, "v1.onnx").apply { writeBytes(v1Bytes) }
        val v2File = File(base, "v2.onnx").apply { writeBytes(v2Bytes) }
        val newFile = File(base, "new.onnx").apply { writeBytes(brandNewBytes) }

        ModelHotfixManager.installSingleModelFile(v1File, "model/coastal/coastal_seg_int8.onnx", baseDir = base)
        val installedTarget = File(piRoot, "model-hotfix/model/coastal/coastal_seg_int8.onnx")
        assertArrayEquals(v1Bytes, installedTarget.readBytes())

        mockkObject(AtomicFileStore)
        try {
            every { AtomicFileStore.writeTextAtomicOrThrow(any(), any(), any()) } throws IOException("simulated disk full")

            // 1. 覆写已有模型时写元数据失败 -> 必须恢复旧模型字节
            val overwriteErr = runCatching {
                ModelHotfixManager.installSingleModelFile(v2File, "model/coastal/coastal_seg_int8.onnx", baseDir = base)
            }.exceptionOrNull()
            assertTrue(overwriteErr is IOException)
            assertArrayEquals("Old model bytes must be restored on metadata write failure", v1Bytes, installedTarget.readBytes())

            // 2. 全新安装模型时写元数据失败 -> 必须删除新落盘文件及空父目录
            val freshErr = runCatching {
                ModelHotfixManager.installSingleModelFile(newFile, "model/tree/chop_tile_seg_int8.onnx", baseDir = base)
            }.exceptionOrNull()
            assertTrue(freshErr is IOException)
            assertFalse(File(piRoot, "model-hotfix/model/tree/chop_tile_seg_int8.onnx").exists())
            assertFalse(File(piRoot, "model-hotfix/model/tree").exists())
        } finally {
            unmockkObject(AtomicFileStore)
        }

        val staleBak = base.listFiles { f -> f.name.startsWith("pi.model-hotfix.backup.") }.orEmpty()
        assertTrue("No backup temp file residue expected", staleBak.isEmpty())
    }

    @Test
    fun `deduplicates same relativePath across different modelIds and prunes empty parent subdirs on non-last rollback`() {
        val base = temp.newFolder("model_dedup_prune")
        val piRoot = setupBasePi(base)

        val coastalA = File(base, "coastal_a.onnx").apply { writeBytes(validOnnxBytes("coastal-alias")) }
        val coastalB = File(base, "coastal_b.onnx").apply { writeBytes(validOnnxBytes("coastal-canonical")) }
        val fishFile = File(base, "fish.onnx").apply { writeBytes(validOnnxBytes("fish-nested")) }

        // 1. 同一 relativePath 先后以不同 modelId 安装 -> 旧别名条目必须被去重移除
        ModelHotfixManager.installSingleModelFile(
            sourceFile = coastalA,
            relativePath = "model/coastal/coastal_seg_int8.onnx",
            modelId = "legacy_coastal_alias",
            baseDir = base,
        )
        ModelHotfixManager.installSingleModelFile(
            sourceFile = coastalB,
            relativePath = "model/coastal/coastal_seg_int8.onnx",
            modelId = "coastal_seg_int8",
            baseDir = base,
        )
        val afterDedup = ModelHotfixManager.readInstalledMeta(base)!!
        assertEquals(setOf("coastal_seg_int8"), afterDedup.installedModels.keys)

        // 2. 跨子目录安装第二个深层嵌套模型，回滚非末项时自动清理多级空父目录（fishing/ 与 detect/）
        ModelHotfixManager.installSingleModelFile(
            sourceFile = fishFile,
            relativePath = "model/detect/fishing/fish_det_int8.onnx",
            baseDir = base,
        )
        assertTrue(File(piRoot, "model-hotfix/model/detect/fishing/fish_det_int8.onnx").isFile)
        assertTrue(ModelHotfixManager.rollbackSingleModel("fish_det_int8", base))
        assertFalse(File(piRoot, "model-hotfix/model/detect/fishing").exists())
        assertFalse(File(piRoot, "model-hotfix/model/detect").exists())
        assertTrue(File(piRoot, "model-hotfix/model/coastal/coastal_seg_int8.onnx").isFile)

        // 3. 若历史元数据中存在双条目引用同一 relativePath，回滚其一时绝不误删磁盘文件
        val currentMeta = ModelHotfixManager.readInstalledMeta(base)!!
        val existingEntry = currentMeta.installedModels.getValue("coastal_seg_int8")
        val dupMeta = currentMeta.copy(
            installedModels = currentMeta.installedModels + ("alias_dup" to existingEntry.copy(id = "alias_dup")),
        )
        ModelHotfixManager.metaFile(piRoot).writeText(
            AppJson.DefaultEncoded.encodeToString(ModelHotfixInstalledMeta.serializer(), dupMeta),
            Charsets.UTF_8,
        )
        assertTrue(ModelHotfixManager.rollbackSingleModel("alias_dup", base))
        assertTrue("Shared disk file must remain while another entry references it", File(piRoot, "model-hotfix/model/coastal/coastal_seg_int8.onnx").isFile)
        assertEquals(setOf("coastal_seg_int8"), ModelHotfixManager.readInstalledMeta(base)!!.installedModels.keys)
    }

    @Test
    fun `five-layer overlay priority env vars PiMirror scanner and combined fingerprint work end-to-end`() {
        val base = temp.newFolder("model_5layer")
        val piRoot = setupBasePi(base)

        val bundledRes = File(piRoot, "resource").absolutePath
        val bundled1080 = File(piRoot, "resource_1080p").apply { mkdirs() }.absolutePath
        val hotfixRes = File(piRoot, "hotfix/resource")
        val hotfix1080 = File(piRoot, "hotfix/resource_1080p").apply { mkdirs() }
        val overridesRes = File(piRoot, "overrides/resource").apply {
            File(this, "pipeline/user.json").apply {
                parentFile!!.mkdirs()
                writeText("{}")
            }
        }

        // 安装一个 FP32 单模型到 pi/model-hotfix/
        val fp32Model = File(base, "coastal_seg.onnx").apply { writeBytes(validOnnxBytes("hotfix-fp32-coastal")) }
        ModelHotfixManager.installSingleModelFile(
            sourceFile = fp32Model,
            relativePath = "model/coastal/coastal_seg.onnx",
            version = "0.3.12",
            baseDir = base,
        )
        val modelHotfixDir = File(piRoot, "model-hotfix")

        // 1. 严格五层叠加序：bundled -> 1080p -> hotfix/resource -> hotfix/resource_1080p -> model-hotfix -> overrides
        val layered = PetitAgentEnv.appendOverridesLayer(piRoot, listOf(bundledRes, bundled1080))
        assertEquals(
            listOf(
                bundledRes,
                bundled1080,
                hotfixRes.absolutePath,
                hotfix1080.absolutePath,
                modelHotfixDir.absolutePath,
                overridesRes.absolutePath,
            ),
            layered,
        )
        assertEquals(layered, PetitAgentEnv.appendOverridesLayer(piRoot, layered))

        // 2. PETIT_MODEL_HOTFIX_DIR 环境变量注入
        val env = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
        )
        assertEquals(modelHotfixDir.absolutePath, env[PetitAgentEnv.KEY_MODEL_HOTFIX_DIR])
        assertTrue("model-hotfix" in PiInstaller.PROTECTED_ROOT_ENTRIES)

        // 3. ModelVariantScanner 自动发现 pi/model-hotfix 下的 FP32 变体
        val scanned = ModelVariantScanner.scanModel(piRoot, ModelVariantScanner.specFor(AiModelIds.COASTAL_SEG)!!)
        assertTrue(ModelPrecision.FP32 in scanned.availablePrecisions)
        assertTrue(ModelPrecision.INT8 in scanned.availablePrecisions)

        // 4. PiMirror 包含 model-hotfix/ 且镜像模式重映射至 effectivePiRoot
        val fpBefore = PiMirror.computeFingerprint(piRoot)
        val archive = ByteArrayOutputStream().also { PiMirror.writeArchive(piRoot, it) }.toByteArray()
        val staged = PiMirror.stageFromStream(
            input = ByteArrayInputStream(archive),
            mirrorBaseDir = temp.newFolder("mirror_model"),
            fingerprint = fpBefore,
            currentUid = 2000,
        )
        assertTrue(File(staged, "model-hotfix/model/coastal/coastal_seg.onnx").isFile)
        assertTrue(File(staged, "model-hotfix/model-hotfix-meta.json").isFile)

        val mirroredRoot = File(temp.root, "sim_mirror/pi")
        val mirroredPaths = resolveEffectiveResourcePaths(
            localPiRoot = piRoot,
            effectivePiRoot = mirroredRoot,
            planBundlePaths = listOf("resource", "resource_1080p"),
        )
        val expectedMirroredOrder = listOf(
            File(mirroredRoot, "resource").absolutePath,
            File(mirroredRoot, "resource_1080p").absolutePath,
            File(mirroredRoot, "hotfix/resource").absolutePath,
            File(mirroredRoot, "hotfix/resource_1080p").absolutePath,
            File(mirroredRoot, "model-hotfix").absolutePath,
            File(mirroredRoot, "overrides/resource").absolutePath,
        )
        assertEquals(expectedMirroredOrder, mirroredPaths)
        // planBundlePaths 预存 overrides/resource 时仍必须先抽离并置尾，维持 6 层顺序自洽
        assertEquals(
            expectedMirroredOrder,
            resolveEffectiveResourcePaths(
                localPiRoot = piRoot,
                effectivePiRoot = mirroredRoot,
                planBundlePaths = listOf("resource", "resource_1080p", "overrides/resource"),
            ),
        )

        // 5. 组合热更指纹感知模型热更变化并触发 MaaRunner 重建 MaaResource
        val combinedBefore = HotfixOverlayManager.combinedOverlayFingerprint(piRoot)
        assertNotNull(combinedBefore)
        ModelHotfixManager.rollbackAllModels(base)
        val combinedAfter = HotfixOverlayManager.combinedOverlayFingerprint(piRoot)
        assertNotEquals(combinedBefore, combinedAfter)
        assertTrue(
            shouldRebuildMaaResource(
                hasResource = true,
                loadedResourcePaths = layered,
                effectiveResourcePaths = layered,
                loadedHotfixFingerprint = combinedBefore,
                currentHotfixFingerprint = combinedAfter,
            ),
        )
    }
}
