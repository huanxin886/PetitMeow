package com.aliothmoon.maafw.config.backup

import android.content.ContentResolver
import android.content.Context
import android.net.Uri
import com.aliothmoon.maafw.config.InMemoryUserConfigurationStore
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.project.FakeProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.RunnerState
import com.aliothmoon.maafw.schedule.ScheduleAlarmManager
import com.aliothmoon.maafw.schedule.ScheduleStrategyStore
import com.aliothmoon.maafw.settings.AppSettingsManager
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorCode
import io.github.huanxin886.petitmeow.core.storage.StorageLayout
import io.mockk.coEvery
import io.mockk.every
import io.mockk.just
import io.mockk.mockk
import io.mockk.runs
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.nio.charset.StandardCharsets
import java.nio.file.Files
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.JsonPrimitive
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test

/**
 * 阶段 M1 盲审回归单测：
 * 1. 多份大 JSON 合计超 4 MiB（如 2 × 2.5 MiB 蓝图）无双份冗余导出再导入 + 旧版 >4 MiB 聚合 manifest 兼容；
 * 2. 混拼 ZIP（`full_data_bundle.json` + 平铺 JSON / `config_backup.json` 内嵌 `fullData` + 平铺 JSON）同内容合并、冲突拒收；
 * 3. 非 UTF-8 条目名 ZIP 触发 `IllegalArgumentException` 安全返回 `Unrecognized`；
 * 4. `storageLayoutProvider == null` 时全量导出与带全量载荷恢复显式失败（不静默成功）；
 * 5. 孤儿 `.bak` 保护、新建空子目录回滚清理、0 字节既有文件回滚复原与悬空 `.bak` 软链拦截；
 * 6. 根路径经符号链接目录访问时合法文件采集不被误杀，根目录内部符号链接仍 100% 拦截；
 * 7. 采集侧单图/总张数/总字节上限显式抛异常阻止 OOM。
 */
class FullBackupZipSecurityAndRollbackTest {

    private fun tempDir(prefix: String): File = Files.createTempDirectory(prefix).toFile()

    private fun samplePng(tag: Int = 1): ByteArray = byteArrayOf(
        0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
        0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
        tag.toByte(), 0x22, 0x33, 0x44,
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

    private fun buildService(
        configStore: InMemoryUserConfigurationStore,
        resolver: ContentResolver,
        layout: StorageLayout?,
        alarms: ScheduleAlarmManager = mockk(relaxed = true),
    ): ConfigBackupService = ConfigBackupService(
        context = mockk<Context> { every { contentResolver } returns resolver },
        configurationStore = configStore,
        scheduleStore = mockk<ScheduleStrategyStore> {
            every { isLoaded } returns MutableStateFlow(true)
            every { strategies } returns MutableStateFlow(emptyList())
            coEvery { replaceAll(any()) } just runs
            coEvery { addAll(any()) } just runs
        },
        alarms = alarms,
        appSettings = mockk<AppSettingsManager> {
            coEvery { portableSettings() } returns mapOf("theme" to "dark")
            coEvery { importPortableSettings(any()) } just runs
        },
        projectRepository = FakeProjectRepository(ProjectState.Ready(BackupFixtures.definition, emptyList())),
        runnerPort = mockk<RunnerPort> { every { state } returns MutableStateFlow(RunnerState()) },
        storeReadyTimeoutMs = 50L,
        clock = { 1_766_390_400_000L },
        storageLayoutProvider = { layout },
    )

    @Test
    fun `aggregate JSON over 4 MiB round-trips via full ZIP without self-rejection and legacy large manifest still imports`() = runTest {
        val srcExt = tempDir("m1-big-src-")
        val dstExt = tempDir("m1-big-dst-")
        val legacyDstExt = tempDir("m1-big-legacy-dst-")
        try {
            val srcLayout = StorageLayout(externalRoot = srcExt)
            val dstLayout = StorageLayout(externalRoot = dstExt)
            val legacyDstLayout = StorageLayout(externalRoot = legacyDstExt)

            // 2 份各 ~2.5 MiB 的合法蓝图 JSON（单文件 <= 4 MiB，合计 ~5 MiB > 4 MiB）
            val padA = "a".repeat(2_500_000)
            val padB = "b".repeat(2_500_000)
            val bpA = """{"schema_version":1,"blueprint_id":"big_pack_a","blob":"$padA"}"""
            val bpB = """{"schema_version":1,"blueprint_id":"big_pack_b","blob":"$padB"}"""
            AtomicFileStore.writeTextAtomic(File(srcLayout.blueprintsDir, "big_pack_a.json"), bpA)
            AtomicFileStore.writeTextAtomic(File(srcLayout.blueprintsDir, "big_pack_b.json"), bpB)

            val exportedOut = ByteArrayOutputStream()
            val exportUri = mockk<Uri>()
            val importUri = mockk<Uri>()
            val resolver = mockk<ContentResolver>(relaxed = true) {
                every { openOutputStream(exportUri, "wt") } returns exportedOut
            }
            val exportService = buildService(
                configStore = InMemoryUserConfigurationStore(UserConfiguration(initialized = true)),
                resolver = resolver,
                layout = srcLayout,
            )
            val exportRes = exportService.exportFullZipDetailed(exportUri)
            assertTrue("Expected export success for >4 MiB total JSON, got $exportRes", exportRes is ConfigExportResult.Success)

            every { resolver.openInputStream(importUri) } returns ByteArrayInputStream(exportedOut.toByteArray())
            val importService = buildService(
                configStore = InMemoryUserConfigurationStore(UserConfiguration(initialized = true)),
                resolver = resolver,
                layout = dstLayout,
            )
            val readRes = importService.read(importUri)
            assertTrue("Expected Ready for >4 MiB aggregate full ZIP, got $readRes", readRes is ConfigReadResult.Ready)
            assertEquals(ConfigApplyResult.Applied, importService.apply((readRes as ConfigReadResult.Ready).import))
            assertEquals(bpA, File(dstLayout.blueprintsDir, "big_pack_a.json").readText(Charsets.UTF_8))
            assertEquals(bpB, File(dstLayout.blueprintsDir, "big_pack_b.json").readText(Charsets.UTF_8))

            // 旧版含 >4 MiB（~5 MiB <= 16 MiB）full_data_bundle.json 的 ZIP 也能向后兼容导入
            val legacyManifest = """
                {
                  "schemaVersion": 1,
                  "blueprintFiles": {
                    "pi/overrides/blueprints/big_pack_a.json": ${JsonPrimitive(bpA)},
                    "pi/overrides/blueprints/big_pack_b.json": ${JsonPrimitive(bpB)}
                  }
                }
            """.trimIndent()
            assertTrue(legacyManifest.toByteArray(Charsets.UTF_8).size > 4 * 1024 * 1024)
            val legacyZip = makeRawZip(listOf(FullDataBackupZipCodec.ZIP_BUNDLE_ENTRY to legacyManifest.toByteArray(Charsets.UTF_8)))
            FullDataBackupHelper.restoreZipWithRollback(legacyDstLayout, legacyZip)
            assertEquals(bpA, File(legacyDstLayout.blueprintsDir, "big_pack_a.json").readText(Charsets.UTF_8))
            assertEquals(bpB, File(legacyDstLayout.blueprintsDir, "big_pack_b.json").readText(Charsets.UTF_8))
        } finally {
            srcExt.deleteRecursively()
            dstExt.deleteRecursively()
            legacyDstExt.deleteRecursively()
        }
    }

    @Test
    fun `mixed ZIP merges non-overlapping and identical entries cleanly while rejecting conflicting duplicates`() = runTest {
        val dstExt = tempDir("m1-mix-dst-")
        try {
            val dstLayout = StorageLayout(externalRoot = dstExt)
            val resolver = mockk<ContentResolver>(relaxed = true)
            val service = buildService(
                configStore = InMemoryUserConfigurationStore(UserConfiguration(initialized = true)),
                resolver = resolver,
                layout = dstLayout,
            )

            val fishSame = """{"schemaVersion":1,"updatedAtMs":10,"sessions":[]}"""
            val fishConflict = """{"schemaVersion":1,"updatedAtMs":99,"sessions":[]}"""
            val seqOnlyFlat = """{"schemaVersion":1,"id":"flat_seq","name":"Flat","steps":[]}"""
            val bpOnlyManifest = """{"schema_version":1,"blueprint_id":"manifest_bp"}"""

            // 1. manifest + flat 同内容去重、不重叠条目全保留
            val manifestJson = """
                {
                  "schemaVersion": 1,
                  "statsFiles": { "fishing_stats/ledger.json": ${JsonPrimitive(fishSame)} },
                  "blueprintFiles": { "pi/overrides/blueprints/manifest_bp.json": ${JsonPrimitive(bpOnlyManifest)} }
                }
            """.trimIndent()
            val mergedManifestZip = makeRawZip(
                listOf(
                    FullDataBackupZipCodec.ZIP_BUNDLE_ENTRY to manifestJson.toByteArray(Charsets.UTF_8),
                    "fishing_stats/ledger.json" to fishSame.toByteArray(Charsets.UTF_8),
                    "custom_sequences/flat_seq.json" to seqOnlyFlat.toByteArray(Charsets.UTF_8),
                ),
            )
            val mergeUri = mockk<Uri>()
            every { resolver.openInputStream(mergeUri) } returns ByteArrayInputStream(mergedManifestZip)
            val mergeRead = service.read(mergeUri)
            assertTrue("Expected Ready on valid mixed manifest+flat ZIP, got $mergeRead", mergeRead is ConfigReadResult.Ready)
            val mergedBundle = ((mergeRead as ConfigReadResult.Ready).import as ConfigImport.Restore).backup.fullData!!
            assertEquals(fishSame, mergedBundle.statsFiles["fishing_stats/ledger.json"])
            assertEquals(bpOnlyManifest, mergedBundle.blueprintFiles["pi/overrides/blueprints/manifest_bp.json"])
            assertEquals(seqOnlyFlat, mergedBundle.customSequenceFiles["custom_sequences/flat_seq.json"])

            // 2. manifest + flat 同路径内容冲突必须拒收
            val conflictManifestZip = makeRawZip(
                listOf(
                    FullDataBackupZipCodec.ZIP_BUNDLE_ENTRY to manifestJson.toByteArray(Charsets.UTF_8),
                    "fishing_stats/ledger.json" to fishConflict.toByteArray(Charsets.UTF_8),
                ),
            )
            val conflictUri1 = mockk<Uri>()
            every { resolver.openInputStream(conflictUri1) } returns ByteArrayInputStream(conflictManifestZip)
            assertEquals(ConfigReadResult.Failed(ConfigImportError.Unrecognized), service.read(conflictUri1))

            // 3. config_backup.json 内嵌 fullData + ZIP 平铺条目：无冲突完整合并，冲突拒收
            val configWithEmbedded = """
                {
                  "format": "maafwapp-config",
                  "formatVersion": 1,
                  "exportedAt": 42,
                  "app": { "applicationId": "com.example", "versionName": "1.0" },
                  "project": { "name": "MaaEnd", "version": "v1.0.0" },
                  "configuration": { "configurations": [] },
                  "schedules": [],
                  "appSettings": {},
                  "fullData": {
                    "schemaVersion": 1,
                    "statsFiles": { "fishing_stats/ledger.json": ${JsonPrimitive(fishSame)} }
                  }
                }
            """.trimIndent()
            val mergedEmbeddedZip = makeRawZip(
                listOf(
                    FullDataBackupZipCodec.ZIP_CONFIG_BACKUP_ENTRY to configWithEmbedded.toByteArray(Charsets.UTF_8),
                    "fishing_stats/ledger.json" to fishSame.toByteArray(Charsets.UTF_8),
                    "custom_sequences/flat_seq.json" to seqOnlyFlat.toByteArray(Charsets.UTF_8),
                ),
            )
            val embeddedMergeUri = mockk<Uri>()
            every { resolver.openInputStream(embeddedMergeUri) } returns ByteArrayInputStream(mergedEmbeddedZip)
            val embeddedRead = service.read(embeddedMergeUri)
            assertTrue("Expected Ready on valid embedded+flat ZIP, got $embeddedRead", embeddedRead is ConfigReadResult.Ready)
            val embeddedMergedBundle = ((embeddedRead as ConfigReadResult.Ready).import as ConfigImport.Restore).backup.fullData!!
            assertEquals(fishSame, embeddedMergedBundle.statsFiles["fishing_stats/ledger.json"])
            assertEquals(seqOnlyFlat, embeddedMergedBundle.customSequenceFiles["custom_sequences/flat_seq.json"])

            val conflictEmbeddedZip = makeRawZip(
                listOf(
                    FullDataBackupZipCodec.ZIP_CONFIG_BACKUP_ENTRY to configWithEmbedded.toByteArray(Charsets.UTF_8),
                    "fishing_stats/ledger.json" to fishConflict.toByteArray(Charsets.UTF_8),
                ),
            )
            val conflictUri2 = mockk<Uri>()
            every { resolver.openInputStream(conflictUri2) } returns ByteArrayInputStream(conflictEmbeddedZip)
            assertEquals(ConfigReadResult.Failed(ConfigImportError.Unrecognized), service.read(conflictUri2))
        } finally {
            dstExt.deleteRecursively()
        }
    }

    @Test
    fun `non-UTF8 ZIP entry names safely return Unrecognized instead of throwing IllegalArgumentException`() = runTest {
        // 用 ISO_8859_1 写出非 UTF-8 高字节条目名（清除 UTF-8 标志位），JDK ZipInputStream(UTF-8) 解码必抛 IllegalArgumentException
        val bos = ByteArrayOutputStream()
        ZipOutputStream(bos, StandardCharsets.ISO_8859_1).use { zos ->
            zos.putNextEntry(ZipEntry("\u00B2\u00E2\u00CA\u00D4.json"))
            zos.write("""{"x":1}""".toByteArray(StandardCharsets.UTF_8))
            zos.closeEntry()
        }
        val uri = mockk<Uri>()
        val resolver = mockk<ContentResolver>(relaxed = true) {
            every { openInputStream(uri) } returns ByteArrayInputStream(bos.toByteArray())
        }
        val service = buildService(
            configStore = InMemoryUserConfigurationStore(UserConfiguration(initialized = true)),
            resolver = resolver,
            layout = null,
        )
        assertEquals(ConfigReadResult.Failed(ConfigImportError.Unrecognized), service.read(uri))
    }

    @Test
    fun `null storageLayoutProvider explicitly fails full ZIP export and full-payload restore without silent success`() = runTest {
        val origId = RunConfigurationId("keep_me")
        val origConfig = UserConfiguration(
            initialized = true,
            configurations = listOf(RunConfiguration(origId, "原方案")),
            activeConfigurationId = origId,
        )
        val configStore = InMemoryUserConfigurationStore(origConfig)
        val resolver = mockk<ContentResolver>(relaxed = true)
        val service = buildService(
            configStore = configStore,
            resolver = resolver,
            layout = null,
        )

        // 1. 全量 ZIP 导出在 layout 不可用时显式返回 WriteFailed(ERROR_STORAGE_UNAVAILABLE)
        val exportUri = mockk<Uri>()
        val exportRes = service.exportFullZipDetailed(exportUri)
        assertTrue("Expected WriteFailed when storageLayoutProvider is null, got $exportRes", exportRes is ConfigExportResult.WriteFailed)
        assertEquals(ConfigBackupService.ERROR_STORAGE_UNAVAILABLE, (exportRes as ConfigExportResult.WriteFailed).errorCode)
        assertFalse(service.exportFullZipTo(exportUri))

        // 2. 携带非空 fullData 的完整恢复在 layout 不可用时显式失败并回滚配置
        val withFullData = ConfigBackupCodec.export(
            config = UserConfiguration(initialized = true, configurations = listOf(RunConfiguration(RunConfigurationId("new"), "新"))),
            definition = BackupFixtures.definition,
            schedules = emptyList(),
            appSettings = emptyMap(),
            app = BackupAppInfo("com.example", "1.0"),
            exportedAt = 10L,
            fullData = FullDataBackupBundle(
                blueprintFiles = mapOf("pi/overrides/blueprints/index.json" to """{"schemaVersion":1,"packs":[]}"""),
            ),
        )
        assertEquals(ConfigApplyResult.Failed, service.apply(ConfigImport.Restore(withFullData)))
        assertEquals(origConfig, configStore.current)

        // 3. 仅携带二进制 calibrationImages 的恢复在 layout 不可用时同样显式失败并回滚
        val withImageOnly = ConfigBackupCodec.export(
            config = UserConfiguration(initialized = true, configurations = listOf(RunConfiguration(RunConfigurationId("new2"), "新2"))),
            definition = BackupFixtures.definition,
            schedules = emptyList(),
            appSettings = emptyMap(),
            app = BackupAppInfo("com.example", "1.0"),
            exportedAt = 11L,
            fullData = null,
        )
        assertEquals(
            ConfigApplyResult.Failed,
            service.apply(
                ConfigImport.Restore(
                    backup = withImageOnly,
                    calibrationImages = mapOf("pi/overrides/images/fishing/bite.png" to samplePng()),
                ),
            ),
        )
        assertEquals(origConfig, configStore.current)
    }

    @Test
    fun `rollback preserves orphan bak, cleans newly created empty subdirs, restores 0-byte files, and blocks dangling bak symlink`() {
        val dstExt = tempDir("m1-rb-edge-")
        try {
            val dstLayout = StorageLayout(externalRoot = dstExt)

            // 场景 A：孤儿 .bak（无主文件）+ 既有 0 字节文件 + 全新深层子目录图片
            val orphanPrimary = File(dstLayout.customSequencesDir, "orphan_seq.json")
            val orphanBak = AtomicFileStore.backupFileFor(orphanPrimary)
            dstLayout.customSequencesDir.mkdirs()
            val orphanBakContent = """{"schemaVersion":1,"id":"orphan","name":"KeepOrphanBak","steps":[]}"""
            orphanBak.writeText(orphanBakContent, Charsets.UTF_8)
            assertFalse(orphanPrimary.exists())

            val zeroBytePrimary = File(dstLayout.calibrationProfilesDir, "empty_existing.json")
            dstLayout.calibrationProfilesDir.mkdirs()
            zeroBytePrimary.writeBytes(ByteArray(0))
            assertTrue(zeroBytePrimary.isFile && zeroBytePrimary.length() == 0L)

            val newDeepImg = File(dstLayout.calibrationImagesDir, "fresh_dir/nested/crop.png")
            assertFalse(dstLayout.calibrationImagesDir.exists())

            val tx = FullDataBackupHelper.restoreWithRollback(
                dstLayout,
                FullDataBackupPayload(
                    bundle = FullDataBackupBundle(
                        customSequenceFiles = mapOf(
                            "custom_sequences/orphan_seq.json" to """{"schemaVersion":1,"id":"orphan","name":"AbortedNew","steps":[]}""",
                        ),
                        calibrationFiles = mapOf(
                            "pi/overrides/profiles/empty_existing.json" to """{"schemaVersion":1,"name":"filled"}""",
                        ),
                    ),
                    calibrationImages = mapOf(
                        "pi/overrides/images/fresh_dir/nested/crop.png" to samplePng(5),
                    ),
                ),
            )
            assertTrue(orphanPrimary.isFile)
            assertTrue(zeroBytePrimary.length() > 0L)
            assertTrue(newDeepImg.isFile)

            tx.rollback()

            // 1. 孤儿 .bak 完好保留，且新建主文件被删除
            assertFalse("Newly created primary must be deleted on rollback", orphanPrimary.exists())
            assertTrue("Orphan .bak must be preserved on rollback", orphanBak.isFile)
            assertEquals(orphanBakContent, orphanBak.readText(Charsets.UTF_8))

            // 2. 0 字节既有文件精准恢复为 0 字节且清理新建 .bak
            assertTrue("0-byte original file must still exist after rollback", zeroBytePrimary.isFile)
            assertEquals(0L, zeroBytePrimary.length())
            assertFalse(AtomicFileStore.backupFileFor(zeroBytePrimary).exists())

            // 3. 本次新建的空子目录链被从深到浅清理
            assertFalse(newDeepImg.exists())
            assertFalse(File(dstLayout.calibrationImagesDir, "fresh_dir/nested").exists())
            assertFalse(File(dstLayout.calibrationImagesDir, "fresh_dir").exists())
            assertFalse(dstLayout.calibrationImagesDir.exists())

            // 场景 B：悬空 .bak 符号链接拦截（宿主允许建软链时实测）
            val targetWithDanglingBak = File(dstLayout.customSequencesDir, "dangling_target.json")
            val danglingBak = AtomicFileStore.backupFileFor(targetWithDanglingBak)
            val nonExistentTarget = File(dstExt, "does_not_exist_target.bin")
            val created = runCatching {
                Files.createSymbolicLink(danglingBak.toPath(), nonExistentTarget.toPath())
                true
            }.getOrDefault(false)
            if (created) {
                assertFalse("Dangling symlink exists() is false on JVM", danglingBak.exists())
                assertTrue(Files.isSymbolicLink(danglingBak.toPath()))
                try {
                    FullDataBackupHelper.restoreWithRollback(
                        dstLayout,
                        FullDataBackupBundle(
                            customSequenceFiles = mapOf("custom_sequences/dangling_target.json" to """{"ok":true}"""),
                        ),
                    )
                    fail("Should reject dangling .bak symlink")
                } catch (e: IOException) {
                    assertTrue(e.message.orEmpty().contains(StorageErrorCode.PATH_UNSAFE))
                }
            }
        } finally {
            dstExt.deleteRecursively()
        }
    }

    @Test
    fun `symlinked storage root collects legitimate user data while still blocking interior symlinks`() {
        val wrapper = tempDir("m1-symroot-")
        val outside = tempDir("m1-symroot-outside-")
        try {
            val realExt = File(wrapper, "real_ext").apply { mkdirs() }
            val realInt = File(wrapper, "real_int").apply { mkdirs() }
            val linkExt = File(wrapper, "link_ext")
            val linkInt = File(wrapper, "link_int")
            val rootLinked = runCatching {
                Files.createSymbolicLink(linkExt.toPath(), realExt.toPath())
                Files.createSymbolicLink(linkInt.toPath(), realInt.toPath())
                true
            }.getOrDefault(false)
            if (!rootLinked) {
                // 部分无开发者模式权限的 Windows 环境不支持非提权建符号链接
                return
            }

            val realLayout = StorageLayout(externalRoot = realExt, internalFilesDir = realInt)
            val fishJson = """{"schemaVersion":1,"updatedAtMs":1,"sessions":[]}"""
            val flowerJson = """{"inventory":{},"ledger":{},"journal":[],"collected":[]}"""
            val bpJson = """{"schema_version":1,"blueprint_id":"sym_ok"}"""
            val goodPng = samplePng(0x31)
            AtomicFileStore.writeTextAtomic(File(realLayout.legacyFishingStatsDir, "ledger.json"), fishJson)
            AtomicFileStore.writeTextAtomic(File(realInt, FullDataBackupHelper.FLOWER_WORKBENCH_REL_PATH), flowerJson)
            AtomicFileStore.writeTextAtomic(File(realLayout.blueprintsDir, "sym_ok.json"), bpJson)
            AtomicFileStore.writeBytesAtomic(File(realLayout.calibrationImagesDir, "fishing/ok.png"), goodPng)

            // 在根目录内部植入指向外部文件的符号链接：必须仍被拦截
            val outsidePng = File(outside, "secret.png").apply { writeBytes(samplePng(0x99)) }
            val interiorLink = File(realLayout.calibrationImagesDir, "fishing/evil_link.png")
            Files.createSymbolicLink(interiorLink.toPath(), outsidePng.toPath())

            // 通过符号链接根目录（模拟 Android /sdcard、/data/data）执行采集
            val symlinkedLayout = StorageLayout(externalRoot = linkExt, internalFilesDir = linkInt)
            val payload = FullDataBackupHelper.collectPayload(symlinkedLayout)

            assertEquals(fishJson, payload.bundle.statsFiles["fishing_stats/ledger.json"])
            assertEquals(flowerJson, payload.bundle.internalUserFiles[FullDataBackupHelper.FLOWER_WORKBENCH_REL_PATH])
            assertEquals(bpJson, payload.bundle.blueprintFiles["pi/overrides/blueprints/sym_ok.json"])
            assertArrayEquals(goodPng, payload.calibrationImages["pi/overrides/images/fishing/ok.png"])
            assertFalse("Interior symlink must remain blocked", "pi/overrides/images/fishing/evil_link.png" in payload.calibrationImages)
        } finally {
            wrapper.deleteRecursively()
            outside.deleteRecursively()
        }
    }

    @Test
    fun `image collection enforces single-image and total-size limits explicitly without OOM`() = runTest {
        val srcExt = tempDir("m1-cap-src-")
        try {
            val srcLayout = StorageLayout(externalRoot = srcExt)
            // 放入 1 张合法 PNG 头但超过 8 MiB 的图片：采集侧立即抛 BackupZipLimitException
            val oversizedPng = ByteArray(8 * 1024 * 1024 + 64).also { arr ->
                samplePng().copyInto(arr, destinationOffset = 0)
            }
            AtomicFileStore.writeBytesAtomic(File(srcLayout.calibrationImagesDir, "fishing/too_big.png"), oversizedPng)

            try {
                FullDataBackupHelper.collectPayload(srcLayout)
                fail("Should throw BackupZipLimitException for oversized calibration image")
            } catch (e: BackupZipLimitException) {
                assertTrue(e.message.orEmpty().contains("exceeds single-entry limit"))
            }

            val resolver = mockk<ContentResolver>(relaxed = true)
            val service = buildService(
                configStore = InMemoryUserConfigurationStore(UserConfiguration(initialized = true)),
                resolver = resolver,
                layout = srcLayout,
            )
            val res = service.exportFullZipDetailed(mockk<Uri>())
            assertTrue("Oversized export must fail explicitly, got $res", res is ConfigExportResult.WriteFailed)
        } finally {
            srcExt.deleteRecursively()
        }
    }
}
