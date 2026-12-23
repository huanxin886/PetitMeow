package com.aliothmoon.maafw.config.backup

import android.content.ContentResolver
import android.content.Context
import android.net.Uri
import com.aliothmoon.maafw.blueprint.BlueprintPackImportResult
import com.aliothmoon.maafw.blueprint.BlueprintPackSource
import com.aliothmoon.maafw.blueprint.BlueprintPackStore
import com.aliothmoon.maafw.blueprint.DeclarativeBlueprintSpec
import com.aliothmoon.maafw.blueprint.DeclarativeRectSpec
import com.aliothmoon.maafw.config.InMemoryUserConfigurationStore
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.project.FakeProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.RunnerState
import com.aliothmoon.maafw.schedule.ScheduleAlarmManager
import com.aliothmoon.maafw.schedule.ScheduleStrategy
import com.aliothmoon.maafw.schedule.ScheduleStrategyStore
import com.aliothmoon.maafw.settings.AppSettingsManager
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorCode
import io.github.huanxin886.petitmeow.core.storage.StorageLayout
import io.mockk.coEvery
import io.mockk.coVerify
import io.mockk.every
import io.mockk.just
import io.mockk.mockk
import io.mockk.runs
import io.mockk.verify
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.nio.file.Files
import java.time.DayOfWeek
import java.time.LocalTime
import java.util.zip.ZipEntry
import java.util.zip.ZipInputStream
import java.util.zip.ZipOutputStream
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.jsonObject
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test

/**
 * 阶段 M1 全量数据备份（.zip）端到端单测：
 * 1. 全量 ZIP（含配置 + 统计 + 蓝图 + 二进制 PNG/JPEG/WebP 实机框选图）导出/读取/恢复无损往返；
 * 2. 安全拦截（journal.json、含 UID 的 packId、路径穿越、symlink、伪造图片魔数、非法扩展名、account_salt.bin）；
 * 3. 分层上限（纯文本 8 MiB、压缩 ZIP 32 MiB、单 JSON 4 MiB、单图片 8 MiB、总解压 64 MiB、条目 1024）；
 * 4. 事务回滚（蓝图与二进制图片新建撤销 + 既有主文件与 .bak 零污染复原）；
 * 5. BlueprintPackStore 主备双损坏阻断后经 onFullDataRestored -> loadIndex() 自动解除写阻断；
 * 6. 旧版纯配置 JSON、内嵌 fullData JSON、旧版 manifest-only ZIP 与平铺 ZIP 全部向后兼容且不误覆盖三表。
 */
class FullBackupZipAndAssetsTest {

    private fun tempDir(prefix: String): File = Files.createTempDirectory(prefix).toFile()

    private fun samplePng(tag: Int = 1): ByteArray = byteArrayOf(
        0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
        0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
        tag.toByte(), 0x11, 0x22, 0x33, 0x7F, 0x80.toByte(), 0xFE.toByte(), 0xFF.toByte(),
    )

    private fun sampleJpeg(tag: Int = 2): ByteArray = byteArrayOf(
        0xFF.toByte(), 0xD8.toByte(), 0xFF.toByte(), 0xE0.toByte(),
        0x00, 0x10, 0x4A, 0x46, 0x49, 0x46, tag.toByte(), 0xFF.toByte(), 0xD9.toByte(),
    )

    private fun sampleWebp(tag: Int = 3): ByteArray = byteArrayOf(
        0x52, 0x49, 0x46, 0x46, 0x10, 0x00, 0x00, 0x00,
        0x57, 0x45, 0x42, 0x50, 0x56, 0x50, 0x38, tag.toByte(),
    )

    private fun makeRawZip(entries: List<Pair<String, ByteArray>>): ByteArray {
        val bos = ByteArrayOutputStream()
        ZipOutputStream(bos).use { zos ->
            for ((name, bytes) in entries) {
                zos.putNextEntry(ZipEntry(name))
                zos.write(bytes)
                zos.closeEntry()
            }
        }
        return bos.toByteArray()
    }

    private fun createDeclarativePack(
        store: BlueprintPackStore,
        packId: String,
        name: String,
        activate: Boolean = true,
    ): BlueprintPackImportResult.Success {
        val res = store.upsertDeclarativePack(
            spec = DeclarativeBlueprintSpec(
                packId = packId,
                name = name,
                islandType = "island_meadow",
                description = "Backup test blueprint",
                rects = listOf(
                    DeclarativeRectSpec(
                        id = "plaza_1",
                        gx = 0,
                        gz = 0,
                        width = 2,
                        height = 2,
                        operation = BlueprintPackStore.OP_PLACE_TILE,
                        terrainTag = "paved",
                    ),
                ),
            ),
            source = BlueprintPackSource.USER_UPLOAD,
            activate = activate,
        )
        assertTrue("Expected blueprint upsert success, got $res", res is BlueprintPackImportResult.Success)
        return res as BlueprintPackImportResult.Success
    }

    private fun buildService(
        configStore: InMemoryUserConfigurationStore,
        resolver: ContentResolver,
        layout: StorageLayout?,
        scheduleStore: ScheduleStrategyStore = mockk {
            every { isLoaded } returns MutableStateFlow(true)
            every { strategies } returns MutableStateFlow(emptyList())
            coEvery { replaceAll(any()) } just runs
            coEvery { addAll(any()) } just runs
        },
        alarms: ScheduleAlarmManager = mockk(relaxed = true),
        appSettings: AppSettingsManager = mockk {
            coEvery { portableSettings() } returns mapOf("theme" to "dark")
            coEvery { importPortableSettings(any()) } just runs
        },
        onFullDataRestored: () -> Unit = {},
    ): ConfigBackupService = ConfigBackupService(
        context = mockk<Context> { every { contentResolver } returns resolver },
        configurationStore = configStore,
        scheduleStore = scheduleStore,
        alarms = alarms,
        appSettings = appSettings,
        projectRepository = FakeProjectRepository(ProjectState.Ready(BackupFixtures.definition, emptyList())),
        runnerPort = mockk<RunnerPort> { every { state } returns MutableStateFlow(RunnerState()) },
        storeReadyTimeoutMs = 50L,
        clock = { 1_766_390_400_000L },
        storageLayoutProvider = { layout },
        onFullDataRestored = onFullDataRestored,
    )

    @Test
    fun `full ZIP round-trips config, stats, blueprints, and binary ROI images losslessly while excluding secrets and journal`() = runTest {
        val srcExt = tempDir("m1-zip-src-ext-")
        val srcInt = tempDir("m1-zip-src-int-")
        val dstExt = tempDir("m1-zip-dst-ext-")
        val dstInt = tempDir("m1-zip-dst-int-")
        try {
            val srcLayout = StorageLayout(externalRoot = srcExt, internalFilesDir = srcInt)
            val dstLayout = StorageLayout(externalRoot = dstExt, internalFilesDir = dstInt)

            // 1. 准备统计、工作台、自定义序列、校准、蓝图与二进制实机框选图（PNG/JPEG/WebP + 多级目录）
            val fishJson = """{"schemaVersion":1,"updatedAtMs":100,"sessions":[]}"""
            val flowerJson = """{"inventory":{"lily_white":8},"ledger":{},"journal":[],"collected":["lily_white"]}"""
            val seqJson = """{"schemaVersion":1,"id":"seq_1","name":"Route","steps":[]}"""
            val profileJson = """{"schemaVersion":1,"name":"1280x720","points":{},"rois":{}}"""
            AtomicFileStore.writeTextAtomic(File(srcLayout.legacyFishingStatsDir, "ledger.json"), fishJson)
            AtomicFileStore.writeTextAtomic(File(srcInt, FullDataBackupHelper.FLOWER_WORKBENCH_REL_PATH), flowerJson)
            AtomicFileStore.writeTextAtomic(File(srcLayout.customSequencesDir, "seq_1.json"), seqJson)
            AtomicFileStore.writeTextAtomic(File(srcLayout.calibrationProfilesDir, "1280x720.json"), profileJson)

            val srcBlueprintStore = BlueprintPackStore(srcLayout.piDir)
            createDeclarativePack(srcBlueprintStore, packId = "meadow_garden_v1", name = "Meadow Garden")
            // 埋入本机施工防重锁 journal.json 与非法 UID 蓝图文件，采集时必须排除
            AtomicFileStore.writeTextAtomic(File(srcLayout.blueprintsDir, BlueprintPackStore.FILE_JOURNAL), """{"entries":[{"id":"lock-1"}]}""")
            AtomicFileStore.writeTextAtomic(File(srcLayout.blueprintsDir, "uid_123456.json"), """{"leak":true}""")

            val pngBytes = samplePng(0x41)
            val jpgBytes = sampleJpeg(0x42)
            val webpBytes = sampleWebp(0x43)
            val deepValidPng = samplePng(0x44)
            AtomicFileStore.writeBytesAtomic(File(srcLayout.calibrationImagesDir, "fishing/bite_icon.png"), pngBytes)
            AtomicFileStore.writeBytesAtomic(File(srcLayout.calibrationImagesDir, "ui/toast.jpg"), jpgBytes)
            AtomicFileStore.writeBytesAtomic(File(srcLayout.calibrationImagesDir, "nav/beacon.webp"), webpBytes)
            // 深度为 4 的合法子目录（a/b/c/d/ok.png）应被纳入；深度为 5 应被排除
            AtomicFileStore.writeBytesAtomic(File(srcLayout.calibrationImagesDir, "a/b/c/d/ok.png"), deepValidPng)
            AtomicFileStore.writeBytesAtomic(File(srcLayout.calibrationImagesDir, "a/b/c/d/e/too_deep.png"), samplePng(0x45))
            // 伪装魔数图片与非白名单扩展名、本地盐必须被采集排除
            AtomicFileStore.writeBytesAtomic(File(srcLayout.calibrationImagesDir, "fishing/fake.png"), "not-a-real-png".toByteArray())
            AtomicFileStore.writeBytesAtomic(File(srcLayout.calibrationImagesDir, "fishing/evil.sh"), "#!/bin/sh\necho hi".toByteArray())
            AtomicFileStore.writeTextAtomic(srcLayout.accountSaltFile, "SECRET_SALT_NEVER_IN_ZIP")

            val cfgId = RunConfigurationId("c_zip")
            val srcConfig = UserConfiguration(
                initialized = true,
                configurations = listOf(RunConfiguration(cfgId, "ZIP主方案")),
                activeConfigurationId = cfgId,
            )
            val exportedOut = ByteArrayOutputStream()
            val exportUri = mockk<Uri>()
            val importUri = mockk<Uri>()
            val resolver = mockk<ContentResolver>(relaxed = true) {
                every { openOutputStream(exportUri, "wt") } returns exportedOut
            }
            val exportService = buildService(
                configStore = InMemoryUserConfigurationStore(srcConfig),
                resolver = resolver,
                layout = srcLayout,
            )

            assertTrue(exportService.suggestedZipFileName().matches(Regex("^MaaEnd-full-backup-\\d{8}-\\d{6}\\.zip$")))
            val exportRes = exportService.exportFullZipDetailed(exportUri)
            assertTrue("Expected Success, got $exportRes", exportRes is ConfigExportResult.Success)
            val zipBytes = exportedOut.toByteArray()
            assertTrue(FullDataBackupZipCodec.isZipMagic(zipBytes))

            // 2. 检查 ZIP 内部结构：config_backup.json 的 fullData 必须为 null，且不再写双份 full_data_bundle.json；敏感项与 journal 零出现
            val entries = LinkedHashMap<String, ByteArray>()
            ZipInputStream(ByteArrayInputStream(zipBytes)).use { zis ->
                while (true) {
                    val e = zis.nextEntry ?: break
                    entries[e.name] = zis.readBytes()
                    zis.closeEntry()
                }
            }
            assertTrue(FullDataBackupZipCodec.ZIP_CONFIG_BACKUP_ENTRY in entries)
            assertFalse(
                "Full backup ZIP must not duplicate JSON into full_data_bundle.json",
                FullDataBackupZipCodec.ZIP_BUNDLE_ENTRY in entries,
            )
            assertTrue("fishing_stats/ledger.json" in entries)
            assertTrue("internal/flower_workbench_state.json" in entries)
            assertTrue("custom_sequences/seq_1.json" in entries)
            assertTrue("pi/overrides/profiles/1280x720.json" in entries)
            val configJsonObj = Json.parseToJsonElement(
                entries.getValue(FullDataBackupZipCodec.ZIP_CONFIG_BACKUP_ENTRY).decodeToString(),
            ).jsonObject
            assertTrue(
                "config_backup.json inside ZIP must keep fullData null to avoid duplicate storage",
                configJsonObj["fullData"] == null || configJsonObj["fullData"] is JsonNull,
            )
            assertArrayEquals(pngBytes, entries["pi/overrides/images/fishing/bite_icon.png"])
            assertArrayEquals(jpgBytes, entries["pi/overrides/images/ui/toast.jpg"])
            assertArrayEquals(webpBytes, entries["pi/overrides/images/nav/beacon.webp"])
            assertArrayEquals(deepValidPng, entries["pi/overrides/images/a/b/c/d/ok.png"])
            assertFalse("journal.json must be excluded", entries.keys.any { "journal.json" in it })
            assertFalse("UID blueprint must be excluded", entries.keys.any { "uid_123456" in it })
            assertFalse("depth-5 image must be excluded", entries.keys.any { "too_deep.png" in it })
            assertFalse("fake.png must be excluded", entries.keys.any { "fake.png" in it })
            assertFalse("evil.sh must be excluded", entries.keys.any { "evil.sh" in it })
            assertFalse("account_salt.bin must be excluded", entries.keys.any { "account_salt" in it })

            // 3. 通过 ConfigBackupService.read + apply 还原至全新目录
            every { resolver.openInputStream(importUri) } returns ByteArrayInputStream(zipBytes)
            val dstConfigStore = InMemoryUserConfigurationStore(UserConfiguration(initialized = true))
            val dstBlueprintStore = BlueprintPackStore(dstLayout.piDir)
            var reloaded = false
            val importService = buildService(
                configStore = dstConfigStore,
                resolver = resolver,
                layout = dstLayout,
                onFullDataRestored = {
                    dstBlueprintStore.loadIndex()
                    reloaded = true
                },
            )
            val readRes = importService.read(importUri)
            assertTrue("Expected Ready, got $readRes", readRes is ConfigReadResult.Ready)
            val restore = (readRes as ConfigReadResult.Ready).import as ConfigImport.Restore
            assertFalse(restore.dataOnly)
            assertEquals(2, restore.backup.fullData!!.blueprintFiles.size)
            assertEquals(4, restore.calibrationImages.size)

            assertEquals(ConfigApplyResult.Applied, importService.apply(restore))
            assertTrue(reloaded)
            assertEquals("ZIP主方案", dstConfigStore.current.configurations.single().name)

            // 逐字节验证 4 份核心 JSON 与二进制裁剪图无损恢复
            assertEquals(fishJson, File(dstLayout.legacyFishingStatsDir, "ledger.json").readText(Charsets.UTF_8))
            assertEquals(flowerJson, File(dstInt, FullDataBackupHelper.FLOWER_WORKBENCH_REL_PATH).readText(Charsets.UTF_8))
            assertEquals(seqJson, File(dstLayout.customSequencesDir, "seq_1.json").readText(Charsets.UTF_8))
            assertEquals(profileJson, File(dstLayout.calibrationProfilesDir, "1280x720.json").readText(Charsets.UTF_8))
            assertArrayEquals(pngBytes, File(dstLayout.calibrationImagesDir, "fishing/bite_icon.png").readBytes())
            assertArrayEquals(jpgBytes, File(dstLayout.calibrationImagesDir, "ui/toast.jpg").readBytes())
            assertArrayEquals(webpBytes, File(dstLayout.calibrationImagesDir, "nav/beacon.webp").readBytes())
            assertArrayEquals(deepValidPng, File(dstLayout.calibrationImagesDir, "a/b/c/d/ok.png").readBytes())
            assertFalse(File(dstLayout.blueprintsDir, BlueprintPackStore.FILE_JOURNAL).exists())

            // 验证蓝图可由 BlueprintPackStore 正常加载并通过结构校验
            val loadedPack = dstBlueprintStore.loadPack("meadow_garden_v1")
            assertNotNull("Restored blueprint pack should load cleanly", loadedPack)
            assertTrue(loadedPack!!.validation.valid)
            assertEquals("Meadow Garden", loadedPack.meta.name)
            assertEquals("meadow_garden_v1", dstBlueprintStore.getActivePackId())

            // 核验 exportFullZipTo 布尔快捷方法同样成功
            val boolOut = ByteArrayOutputStream()
            val boolUri = mockk<Uri>()
            every { resolver.openOutputStream(boolUri, "wt") } returns boolOut
            assertTrue(exportService.exportFullZipTo(boolUri))
            assertTrue(FullDataBackupZipCodec.isZipMagic(boolOut.toByteArray()))
        } finally {
            srcExt.deleteRecursively()
            srcInt.deleteRecursively()
            dstExt.deleteRecursively()
            dstInt.deleteRecursively()
        }
    }

    @Test
    fun `security guard rejects journal, UID packId, traversal, symlinks, spoofed image magic, bad extensions, and salt without touching disk`() = runTest {
        val dstExt = tempDir("m1-sec-dst-")
        val outside = tempDir("m1-sec-outside-")
        try {
            val dstLayout = StorageLayout(externalRoot = dstExt)
            val sentinelFile = File(dstLayout.blueprintsDir, "index.json")
            val sentinelContent = """{"schemaVersion":1,"activePackId":null,"packs":[]}"""
            AtomicFileStore.writeTextAtomic(sentinelFile, sentinelContent)

            // 1. 直接调用 restoreWithRollback 拦截所有恶意载荷
            val maliciousPayloads = listOf(
                FullDataBackupPayload(FullDataBackupBundle(blueprintFiles = mapOf("pi/overrides/blueprints/journal.json" to """{"entries":[]}"""))),
                FullDataBackupPayload(FullDataBackupBundle(blueprintFiles = mapOf("pi/overrides/blueprints/Journal.json" to """{"entries":[]}"""))),
                FullDataBackupPayload(FullDataBackupBundle(blueprintFiles = mapOf("pi/overrides/blueprints/uid_123456.json" to """{"x":1}"""))),
                FullDataBackupPayload(FullDataBackupBundle(blueprintFiles = mapOf("pi/overrides/blueprints/bp_uid987654.json" to """{"x":1}"""))),
                FullDataBackupPayload(FullDataBackupBundle(blueprintFiles = mapOf("pi/overrides/blueprints/../escape.json" to """{"x":1}"""))),
                FullDataBackupPayload(FullDataBackupBundle(blueprintFiles = mapOf("pi/overrides/blueprints/sub/nested.json" to """{"x":1}"""))),
                FullDataBackupPayload(FullDataBackupBundle(blueprintFiles = mapOf("pi/overrides/blueprints/evil.sh" to """{"x":1}"""))),
                FullDataBackupPayload(FullDataBackupBundle(statsFiles = mapOf("account_stats/account_salt.bin" to """{"x":1}"""))),
                FullDataBackupPayload(
                    FullDataBackupBundle(),
                    calibrationImages = mapOf("pi/overrides/images/../escape.png" to samplePng()),
                ),
                FullDataBackupPayload(
                    FullDataBackupBundle(),
                    calibrationImages = mapOf("pi/overrides/images/a/b/c/d/e/deep.png" to samplePng()),
                ),
                FullDataBackupPayload(
                    FullDataBackupBundle(),
                    calibrationImages = mapOf("pi/overrides/images/fishing/evil.sh" to samplePng()),
                ),
                FullDataBackupPayload(
                    FullDataBackupBundle(),
                    calibrationImages = mapOf("pi/overrides/images/fishing/fake.png" to "not a png header".toByteArray()),
                ),
                FullDataBackupPayload(
                    FullDataBackupBundle(),
                    calibrationImages = mapOf("pi/overrides/images/fishing/jpeg_as_png.png" to sampleJpeg()),
                ),
                FullDataBackupPayload(
                    FullDataBackupBundle(),
                    calibrationImages = mapOf("pi/overrides/images/fishing/bad.webp" to "RIFF1234XXXX".toByteArray()),
                ),
            )
            for (bad in maliciousPayloads) {
                try {
                    FullDataBackupHelper.restoreWithRollback(dstLayout, bad)
                    fail("Should have rejected unsafe payload: $bad")
                } catch (e: IOException) {
                    assertTrue("Expected PATH_UNSAFE, got: ${e.message}", e.message.orEmpty().contains(StorageErrorCode.PATH_UNSAFE))
                }
            }

            // 2. 通过 ZIP + ConfigBackupService.read 拦截恶意条目（含重复条目与伪装魔数）
            val maliciousZips = listOf(
                makeRawZip(listOf("pi/overrides/blueprints/journal.json" to """{"entries":[]}""".toByteArray())),
                makeRawZip(listOf("pi/overrides/blueprints/uid_123456.json" to """{"x":1}""".toByteArray())),
                makeRawZip(listOf("pi/overrides/images/fishing/fake.png" to "plain text".toByteArray())),
                makeRawZip(listOf("pi/overrides/images/fishing/evil.sh" to "#!/bin/sh".toByteArray())),
                makeRawZip(listOf("account_stats/account_salt.bin" to "salt".toByteArray())),
                makeRawZip(listOf("../escape.json" to """{"x":1}""".toByteArray())),
                makeRawZip(
                    listOf(
                        "pi/overrides/images/fishing/dup.png" to samplePng(1),
                        "./pi/overrides/images/fishing/dup.png" to samplePng(2),
                    ),
                ),
            )
            val resolver = mockk<ContentResolver>(relaxed = true)
            val service = buildService(
                configStore = InMemoryUserConfigurationStore(UserConfiguration(initialized = true)),
                resolver = resolver,
                layout = dstLayout,
            )
            for (badZip in maliciousZips) {
                val uri = mockk<Uri>()
                every { resolver.openInputStream(uri) } returns ByteArrayInputStream(badZip)
                assertEquals(ConfigReadResult.Failed(ConfigImportError.Unrecognized), service.read(uri))
            }

            // 3. 符号链接防御（若当前宿主环境允许非提权创建符号链接则全链路实测采集与恢复拒绝）
            val linkTarget = File(outside, "target.png").apply { writeBytes(samplePng(9)) }
            dstLayout.calibrationImagesDir.mkdirs()
            val linkFile = File(dstLayout.calibrationImagesDir, "linked.png")
            val symlinkSupported = runCatching {
                Files.createSymbolicLink(linkFile.toPath(), linkTarget.toPath())
                true
            }.getOrDefault(false)
            if (symlinkSupported) {
                // 采集阶段必须跳过符号链接图片
                val collected = FullDataBackupHelper.collectPayload(dstLayout)
                assertFalse("Symlink image must be skipped during collect", "pi/overrides/images/linked.png" in collected.calibrationImages)
                // 恢复阶段遇到符号链接目标必须直接拒绝并报错
                try {
                    FullDataBackupHelper.restoreWithRollback(
                        dstLayout,
                        FullDataBackupPayload(
                            FullDataBackupBundle(),
                            calibrationImages = mapOf("pi/overrides/images/linked.png" to samplePng(7)),
                        ),
                    )
                    fail("Should reject restoring over symlink target")
                } catch (e: IOException) {
                    assertTrue(e.message.orEmpty().contains(StorageErrorCode.PATH_UNSAFE))
                }
                assertArrayEquals(samplePng(9), linkTarget.readBytes())
            }

            // 所有被拦截操作均未触碰既有磁盘文件
            assertEquals(sentinelContent, sentinelFile.readText(Charsets.UTF_8))
        } finally {
            dstExt.deleteRecursively()
            outside.deleteRecursively()
        }
    }

    @Test
    fun `tiered size and entry limits stop oversized text, oversized ZIP streams, oversized entries, total bytes, and entry counts`() = runTest {
        val resolver = mockk<ContentResolver>(relaxed = true)
        val service = buildService(
            configStore = InMemoryUserConfigurationStore(UserConfiguration(initialized = true)),
            resolver = resolver,
            layout = null,
        )

        // 1. 纯文本流 > 8 MiB 仍早停返回 TooLarge
        var textServed = 0L
        val endlessText = object : InputStream() {
            override fun read(): Int = '{'.code.also { textServed++ }
            override fun read(b: ByteArray, off: Int, len: Int): Int {
                b.fill('{'.code.toByte(), off, off + len)
                textServed += len
                return len
            }
        }
        val textUri = mockk<Uri>()
        every { resolver.openInputStream(textUri) } returns endlessText
        assertEquals(ConfigReadResult.TooLarge, service.read(textUri))
        assertTrue("Text stream should stop near 8 MiB, served=$textServed", textServed <= 8L * 1024 * 1024 + 16 * 1024)

        // 2. ZIP 魔数开头压缩流 > 32 MiB 早停返回 TooLarge
        var zipServed = 0L
        val zipHeader = byteArrayOf(0x50, 0x4B, 0x03, 0x04)
        val endlessZip = object : InputStream() {
            override fun read(): Int = 0.also { zipServed++ }
            override fun read(b: ByteArray, off: Int, len: Int): Int {
                val start = zipServed
                for (i in 0 until len) {
                    val idx = start + i
                    b[off + i] = if (idx < zipHeader.size) zipHeader[idx.toInt()] else 0
                }
                zipServed += len
                return len
            }
        }
        val bigZipUri = mockk<Uri>()
        every { resolver.openInputStream(bigZipUri) } returns endlessZip
        assertEquals(ConfigReadResult.TooLarge, service.read(bigZipUri))
        assertTrue("ZIP stream should stop near 32 MiB, served=$zipServed", zipServed <= 32L * 1024 * 1024 + 16 * 1024)

        // 3. 单 JSON 条目超 4 MiB 拒绝
        val hugeJsonPayload = ("{\"pad\":\"" + "a".repeat(4 * 1024 * 1024 + 64) + "\"}").toByteArray()
        val hugeJsonZip = makeRawZip(listOf("fishing_stats/ledger.json" to hugeJsonPayload))
        val hugeJsonUri = mockk<Uri>()
        every { resolver.openInputStream(hugeJsonUri) } returns ByteArrayInputStream(hugeJsonZip)
        assertEquals(ConfigReadResult.TooLarge, service.read(hugeJsonUri))

        // 4. 单图片条目超 8 MiB 拒绝（合法 PNG 魔数 + 零填充）
        val hugePng = ByteArray(8 * 1024 * 1024 + 64).also { arr ->
            samplePng().copyInto(arr, destinationOffset = 0)
        }
        val hugeImgZip = makeRawZip(listOf("pi/overrides/images/fishing/huge.png" to hugePng))
        val hugeImgUri = mockk<Uri>()
        every { resolver.openInputStream(hugeImgUri) } returns ByteArrayInputStream(hugeImgZip)
        assertEquals(ConfigReadResult.TooLarge, service.read(hugeImgUri))

        // 5. 总解压超 64 MiB（9 张合法 7.5 MiB PNG = 67.5 MiB，压缩体积极小）拒绝
        val chunkPng = ByteArray(7 * 1024 * 1024 + 512 * 1024).also { arr ->
            samplePng().copyInto(arr, destinationOffset = 0)
        }
        val totalBombZip = makeRawZip((1..9).map { idx -> "pi/overrides/images/bomb_$idx.png" to chunkPng })
        assertTrue("Compressed zip bomb should stay well below 32 MiB", totalBombZip.size < 1024 * 1024)
        val totalBombUri = mockk<Uri>()
        every { resolver.openInputStream(totalBombUri) } returns ByteArrayInputStream(totalBombZip)
        assertEquals(ConfigReadResult.TooLarge, service.read(totalBombUri))

        // 6. 条目数超 1024 拒绝
        val tinyPng = samplePng()
        val tooManyEntriesZip = makeRawZip((1..1025).map { idx -> "pi/overrides/images/item_$idx.png" to tinyPng })
        val entriesUri = mockk<Uri>()
        every { resolver.openInputStream(entriesUri) } returns ByteArrayInputStream(tooManyEntriesZip)
        assertEquals(ConfigReadResult.TooLarge, service.read(entriesUri))
    }

    @Test
    fun `alarm failure rolls back newly written blueprints and images while keeping original primary and bak unpolluted`() = runTest {
        val dstExt = tempDir("m1-rb-dst-")
        try {
            val dstLayout = StorageLayout(externalRoot = dstExt)
            val existingIndex = File(dstLayout.blueprintsDir, BlueprintPackStore.FILE_INDEX)
            val existingIndexBak = AtomicFileStore.backupFileFor(existingIndex)
            val v0IndexBak = """{"schemaVersion":1,"activePackId":"v0","packs":[]}"""
            val v1IndexPrimary = """{"schemaVersion":1,"activePackId":"v1","packs":[]}"""
            AtomicFileStore.writeTextAtomic(existingIndex, v0IndexBak, maintainBackup = true)
            AtomicFileStore.writeTextAtomic(existingIndex, v1IndexPrimary, maintainBackup = true, existingValidator = { it.isNotBlank() })
            assertEquals(v1IndexPrimary, existingIndex.readText(Charsets.UTF_8))
            assertEquals(v0IndexBak, existingIndexBak.readText(Charsets.UTF_8))

            val existingImg = File(dstLayout.calibrationImagesDir, "fishing/bite.png")
            val existingImgBak = AtomicFileStore.backupFileFor(existingImg)
            val v0ImgBak = samplePng(0x10)
            val v1ImgPrimary = samplePng(0x20)
            AtomicFileStore.writeBytesAtomic(existingImg, v0ImgBak, maintainBackup = true)
            AtomicFileStore.writeBytesAtomic(existingImg, v1ImgPrimary, maintainBackup = true)
            assertArrayEquals(v1ImgPrimary, existingImg.readBytes())
            assertArrayEquals(v0ImgBak, existingImgBak.readBytes())

            val origCfgId = RunConfigurationId("keep_cfg")
            val origConfig = UserConfiguration(
                initialized = true,
                configurations = listOf(RunConfiguration(origCfgId, "保留原方案")),
                activeConfigurationId = origCfgId,
            )
            val configStore = InMemoryUserConfigurationStore(origConfig)
            val failingAlarms = mockk<ScheduleAlarmManager>(relaxed = true) {
                every { rescheduleAll(any()) } throws IllegalStateException("alarm switch failed")
            }
            val service = buildService(
                configStore = configStore,
                resolver = mockk(relaxed = true),
                layout = dstLayout,
                alarms = failingAlarms,
            )

            val backup = ConfigBackupCodec.export(
                config = UserConfiguration(
                    initialized = true,
                    configurations = listOf(RunConfiguration(RunConfigurationId("aborted"), "中止方案")),
                ),
                definition = BackupFixtures.definition,
                schedules = emptyList(),
                appSettings = mapOf("theme" to "light"),
                app = BackupAppInfo("com.example", "1.0"),
                exportedAt = 99L,
                fullData = FullDataBackupBundle(
                    blueprintFiles = mapOf(
                        "pi/overrides/blueprints/index.json" to """{"schemaVersion":1,"activePackId":"aborted","packs":[]}""",
                        "pi/overrides/blueprints/new_pack.json" to """{"schema_version":1,"blueprint_id":"new_pack"}""",
                    ),
                ),
            )
            val restore = ConfigImport.Restore(
                backup = backup,
                calibrationImages = mapOf(
                    "pi/overrides/images/fishing/bite.png" to samplePng(0x77),
                    "pi/overrides/images/ui/new_crop.jpg" to sampleJpeg(0x88),
                ),
            )

            assertEquals(ConfigApplyResult.Failed, service.apply(restore))
            // 原配置、原蓝图主备、原图片主备完好且 .bak 未被中止载荷污染；新建蓝图与新建图片彻底撤销
            assertEquals(origConfig, configStore.current)
            assertEquals(v1IndexPrimary, existingIndex.readText(Charsets.UTF_8))
            assertEquals(v0IndexBak, existingIndexBak.readText(Charsets.UTF_8))
            assertFalse(File(dstLayout.blueprintsDir, "new_pack.json").exists())
            assertArrayEquals(v1ImgPrimary, existingImg.readBytes())
            assertArrayEquals(v0ImgBak, existingImgBak.readBytes())
            assertFalse(File(dstLayout.calibrationImagesDir, "ui/new_crop.jpg").exists())
            assertFalse(AtomicFileStore.backupFileFor(File(dstLayout.calibrationImagesDir, "ui/new_crop.jpg")).exists())
        } finally {
            dstExt.deleteRecursively()
        }
    }

    @Test
    fun `BlueprintPackStore dual corruption persist block is lifted by onFullDataRestored loadIndex after full ZIP restore`() = runTest {
        val srcExt = tempDir("m1-bp-dual-src-")
        val dstExt = tempDir("m1-bp-dual-dst-")
        try {
            val srcLayout = StorageLayout(externalRoot = srcExt)
            val dstLayout = StorageLayout(externalRoot = dstExt)

            // 1. 从健康源目录导出含蓝图的全量 ZIP
            val srcBlueprintStore = BlueprintPackStore(srcLayout.piDir)
            createDeclarativePack(srcBlueprintStore, packId = "restored_plaza", name = "Restored Plaza")

            val zipOut = ByteArrayOutputStream()
            val exportUri = mockk<Uri>()
            val importUri = mockk<Uri>()
            val resolver = mockk<ContentResolver>(relaxed = true) {
                every { openOutputStream(exportUri, "wt") } returns zipOut
            }
            val exportService = buildService(
                configStore = InMemoryUserConfigurationStore(UserConfiguration(initialized = true)),
                resolver = resolver,
                layout = srcLayout,
            )
            assertTrue(exportService.exportFullZipTo(exportUri))

            // 2. 在目标目录构造 index.json 与 index.json.bak 双损坏，触发 BlueprintPackStore 写阻断
            val dstBlueprintStore = BlueprintPackStore(dstLayout.piDir)
            val dstIndexFile = File(dstLayout.blueprintsDir, BlueprintPackStore.FILE_INDEX)
            val dstIndexBak = AtomicFileStore.backupFileFor(dstIndexFile)
            dstLayout.blueprintsDir.mkdirs()
            dstIndexFile.writeText("{corrupt-primary", Charsets.UTF_8)
            dstIndexBak.writeText("{corrupt-backup", Charsets.UTF_8)

            dstBlueprintStore.loadIndex()
            assertTrue("Dual corruption must block BlueprintPackStore persists", dstBlueprintStore.isIndexPersistBlocked)
            assertNotNull(dstBlueprintStore.lastIndexStorageError.value)
            val blockedWrite = dstBlueprintStore.upsertDeclarativePack(
                spec = DeclarativeBlueprintSpec(
                    packId = "should_block",
                    name = "Blocked",
                    islandType = "island_meadow",
                    rects = listOf(DeclarativeRectSpec(gx = 0, gz = 0, width = 1, height = 1, operation = BlueprintPackStore.OP_PLACE_TILE)),
                ),
            )
            assertTrue("Writes must be rejected while dual corruption persists", blockedWrite is BlueprintPackImportResult.Failure)

            // 3. 恢复全量 ZIP 并触发与 ScheduleModule 一致的 onFullDataRestored -> loadIndex()
            every { resolver.openInputStream(importUri) } returns ByteArrayInputStream(zipOut.toByteArray())
            val importService = buildService(
                configStore = InMemoryUserConfigurationStore(UserConfiguration(initialized = true)),
                resolver = resolver,
                layout = dstLayout,
                onFullDataRestored = { dstBlueprintStore.loadIndex() },
            )
            val restore = (importService.read(importUri) as ConfigReadResult.Ready).import
            assertEquals(ConfigApplyResult.Applied, importService.apply(restore))

            assertFalse("Restoring healthy index + loadIndex must clear persist block", dstBlueprintStore.isIndexPersistBlocked)
            assertNull("Restoring healthy index + loadIndex must clear index storage error", dstBlueprintStore.lastIndexStorageError.value)
            assertNotNull(dstBlueprintStore.loadPack("restored_plaza"))
            // 解除阻断后再次写入新蓝图应恢复正常
            createDeclarativePack(dstBlueprintStore, packId = "after_unblock", name = "After Unblock", activate = false)
            assertNotNull(dstBlueprintStore.loadPack("after_unblock"))
        } finally {
            srcExt.deleteRecursively()
            dstExt.deleteRecursively()
        }
    }

    @Test
    fun `backward compatible imports handle legacy JSON, embedded fullData JSON, data-only manifest ZIP, flat ZIP, and project mismatch`() = runTest {
        val dstExt = tempDir("m1-compat-dst-")
        try {
            val dstLayout = StorageLayout(externalRoot = dstExt)
            val existingCfgId = RunConfigurationId("existing_cfg")
            val existingConfig = UserConfiguration(
                initialized = true,
                configurations = listOf(RunConfiguration(existingCfgId, "现有配置")),
                activeConfigurationId = existingCfgId,
            )
            val existingSchedule = ScheduleStrategy(
                id = "sched_keep",
                name = "现有定时",
                runConfigurationId = existingCfgId.value,
                daysOfWeek = setOf(DayOfWeek.TUESDAY),
                executionTimes = listOf(LocalTime.of(9, 0)),
            )
            val configStore = InMemoryUserConfigurationStore(existingConfig)
            val scheduleStore = mockk<ScheduleStrategyStore> {
                every { isLoaded } returns MutableStateFlow(true)
                every { strategies } returns MutableStateFlow(listOf(existingSchedule))
                coEvery { replaceAll(any()) } just runs
            }
            val alarms = mockk<ScheduleAlarmManager>(relaxed = true)
            val appSettings = mockk<AppSettingsManager> {
                coEvery { portableSettings() } returns mapOf("theme" to "system")
                coEvery { importPortableSettings(any()) } just runs
            }
            val resolver = mockk<ContentResolver>(relaxed = true)
            val service = buildService(
                configStore = configStore,
                resolver = resolver,
                layout = dstLayout,
                scheduleStore = scheduleStore,
                alarms = alarms,
                appSettings = appSettings,
            )

            // 1. 旧版纯数据平铺 ZIP（无 config_backup.json / 无 full_data_bundle.json）：恢复用户数据且绝不覆盖三表
            val flatFish = """{"schemaVersion":1,"updatedAtMs":77,"sessions":[]}"""
            val flatZip = makeRawZip(listOf("fishing_stats/ledger.json" to flatFish.toByteArray()))
            val flatUri = mockk<Uri>()
            every { resolver.openInputStream(flatUri) } returns ByteArrayInputStream(flatZip)
            val flatRead = service.read(flatUri)
            assertTrue("Expected Ready for legacy flat ZIP, got $flatRead", flatRead is ConfigReadResult.Ready)
            val flatImport = (flatRead as ConfigReadResult.Ready).import as ConfigImport.Restore
            assertTrue(flatImport.dataOnly)
            assertEquals(ConfigApplyResult.Applied, service.apply(flatImport))
            assertEquals(flatFish, File(dstLayout.legacyFishingStatsDir, "ledger.json").readText(Charsets.UTF_8))
            assertEquals(existingConfig, configStore.current)
            coVerify(exactly = 0) { scheduleStore.replaceAll(any()) }
            coVerify(exactly = 0) { appSettings.importPortableSettings(any()) }
            verify(exactly = 0) { alarms.rescheduleAll(any()) }

            // 2. 旧版仅含 full_data_bundle.json（缺少 blueprintFiles 字段）的 ZIP：同样安全恢复且不覆盖三表
            val manifestFish = """{"schemaVersion":1,"updatedAtMs":88,"sessions":[]}"""
            val oldManifestJson = """{"schemaVersion":1,"statsFiles":{"fishing_stats/ledger.json":${JsonPrimitive(manifestFish)}}}"""
            val oldManifestZip = makeRawZip(listOf(FullDataBackupZipCodec.ZIP_BUNDLE_ENTRY to oldManifestJson.toByteArray()))
            val oldManifestUri = mockk<Uri>()
            every { resolver.openInputStream(oldManifestUri) } returns ByteArrayInputStream(oldManifestZip)
            val manifestImport = (service.read(oldManifestUri) as ConfigReadResult.Ready).import as ConfigImport.Restore
            assertTrue(manifestImport.dataOnly)
            assertEquals(ConfigApplyResult.Applied, service.apply(manifestImport))
            assertEquals(manifestFish, File(dstLayout.legacyFishingStatsDir, "ledger.json").readText(Charsets.UTF_8))
            assertEquals(existingConfig, configStore.current)

            // 3. 项目名不匹配的完整 ZIP 明确返回 ProjectMismatch
            val wrongProjectConfig = """
                {
                  "format": "maafwapp-config",
                  "formatVersion": 1,
                  "exportedAt": 42,
                  "app": { "applicationId": "com.example", "versionName": "1.0" },
                  "project": { "name": "OtherProject", "version": "v1.0.0" },
                  "configuration": { "configurations": [] },
                  "schedules": [],
                  "appSettings": {}
                }
            """.trimIndent()
            val mismatchZip = makeRawZip(listOf(FullDataBackupZipCodec.ZIP_CONFIG_BACKUP_ENTRY to wrongProjectConfig.toByteArray()))
            val mismatchUri = mockk<Uri>()
            every { resolver.openInputStream(mismatchUri) } returns ByteArrayInputStream(mismatchZip)
            assertEquals(
                ConfigReadResult.Failed(ConfigImportError.ProjectMismatch("OtherProject", "MaaEnd")),
                service.read(mismatchUri),
            )

            // 4. 旧版内嵌 fullData JSON（不含 blueprintFiles 字段）仍可导入恢复
            val embeddedFish = """{"schemaVersion":1,"updatedAtMs":99,"sessions":[]}"""
            val embeddedJson = """
                {
                  "format": "maafwapp-config",
                  "formatVersion": 1,
                  "exportedAt": 42,
                  "app": { "applicationId": "com.example", "versionName": "1.0" },
                  "project": { "name": "MaaEnd", "version": "v1.0.0" },
                  "configuration": { "configurations": [{ "id": "legacy_emb", "name": "旧内嵌方案", "tasks": [] }] },
                  "schedules": [],
                  "appSettings": {},
                  "fullData": {
                    "schemaVersion": 1,
                    "statsFiles": { "fishing_stats/ledger.json": ${JsonPrimitive(embeddedFish)} }
                  }
                }
            """.trimIndent()
            val embeddedUri = mockk<Uri>()
            every { resolver.openInputStream(embeddedUri) } returns ByteArrayInputStream(embeddedJson.toByteArray())
            val embeddedImport = (service.read(embeddedUri) as ConfigReadResult.Ready).import as ConfigImport.Restore
            assertFalse(embeddedImport.dataOnly)
            assertEquals(ConfigApplyResult.Applied, service.apply(embeddedImport))
            assertEquals("旧内嵌方案", configStore.current.configurations.single().name)
            assertEquals(embeddedFish, File(dstLayout.legacyFishingStatsDir, "ledger.json").readText(Charsets.UTF_8))

            // 5. 旧版纯配置 JSON（无 fullData）仍可导入恢复
            val plainLegacyJson = """
                {
                  "format": "maafwapp-config",
                  "formatVersion": 1,
                  "exportedAt": 43,
                  "app": { "applicationId": "com.example", "versionName": "1.0" },
                  "project": { "name": "MaaEnd", "version": "v1.0.0" },
                  "configuration": { "configurations": [{ "id": "legacy_plain", "name": "旧纯配置", "tasks": [] }] },
                  "schedules": [],
                  "appSettings": {}
                }
            """.trimIndent()
            val plainUri = mockk<Uri>()
            every { resolver.openInputStream(plainUri) } returns ByteArrayInputStream(plainLegacyJson.toByteArray())
            val plainImport = (service.read(plainUri) as ConfigReadResult.Ready).import as ConfigImport.Restore
            assertNull(plainImport.backup.fullData)
            assertEquals(ConfigApplyResult.Applied, service.apply(plainImport))
            assertEquals("旧纯配置", configStore.current.configurations.single().name)
        } finally {
            dstExt.deleteRecursively()
        }
    }
}
