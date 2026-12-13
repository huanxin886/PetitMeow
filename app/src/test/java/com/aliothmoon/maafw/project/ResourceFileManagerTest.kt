package com.aliothmoon.maafw.project

import com.aliothmoon.maafw.constant.AppPaths
import io.mockk.every
import io.mockk.mockkObject
import io.mockk.unmockkObject
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.ByteArrayInputStream
import java.io.File
import java.io.InputStream
import java.util.concurrent.atomic.AtomicInteger

class ResourceFileManagerTest {

    @get:Rule
    val temp = TemporaryFolder()

    @Before
    fun setup() {
        mockkObject(AppPaths)
    }

    @After
    fun tearDown() {
        unmockkObject(AppPaths)
    }

    private class ManifestZipPiPackage(
        files: Map<String, String>,
        includeManifest: Boolean = true,
    ) : PiPackage {
        private val archiveBytes = zipBytes(files)
        private val manifestJson: String? = if (includeManifest) {
            val entries = files.entries
                .filterNot { it.key.substringBefore('/') in PiInstaller.PROTECTED_ROOT_ENTRIES }
                .map { (path, content) ->
                    val bytes = content.toByteArray(Charsets.UTF_8)
                    PiManifestEntry(path = path, size = bytes.size.toLong(), sha256 = PiManifest.sha256OfBytes(bytes))
                }
            PiManifest.toJson(PiManifest.fromEntries(entries))
        } else {
            null
        }
        val archiveOpenCount = AtomicInteger(0)

        override fun manifest(): List<String> = emptyList()
        override fun open(path: String): InputStream = error("unused")
        override fun openArchive(): InputStream {
            archiveOpenCount.incrementAndGet()
            return ByteArrayInputStream(archiveBytes)
        }
        override fun archiveCrc(): Long = crc32Of(archiveBytes)
        override fun openManifest(): InputStream? = manifestJson?.byteInputStream(Charsets.UTF_8)
    }

    @Test
    fun `manifest round-trips deterministically and excludes overrides`() {
        val m1 = PiManifest.fromEntries(
            listOf(
                PiManifestEntry("resource/z.json", 2, PiManifest.sha256OfBytes("{}".toByteArray())),
                PiManifestEntry("interface.json", 2, PiManifest.sha256OfBytes("{}".toByteArray())),
                PiManifestEntry("overrides/profiles/1280x720.json", 2, PiManifest.sha256OfBytes("{}".toByteArray())),
            ),
        )
        assertEquals(listOf("interface.json", "resource/z.json"), m1.entries.map { it.path })

        val encoded = PiManifest.toJson(m1)
        val parsed = PiManifest.parseJson(encoded)
        assertEquals(m1.manifestSha256, parsed.manifestSha256)
        assertEquals(m1.entries, parsed.entries)
    }

    @Test
    fun `bundled startup cleans stale temps heals missing files and removes obsolete files without rewriting unchanged`() {
        val base = temp.newFolder("ext_bundled")
        every { AppPaths.ROOT } returns base

        val v1Files = mapOf(
            "interface.json" to """{"interface_version":2,"version":"1.0"}""",
            "resource/pipeline/keep.json" to """{"keep":true}""",
            "resource/image/old_template.png" to "old-img-bytes",
            "resource_1080p/legacy/obsolete.json" to """{"legacy":1}""",
        )
        val pkgV1 = ManifestZipPiPackage(v1Files)
        val installerV1 = PiInstaller(pkgV1, versionCode = 10)
        val piRoot = installerV1.ensureInstalled()
        assertEquals(1, pkgV1.archiveOpenCount.get())
        assertTrue(File(base, PiManifest.INSTALLED_MANIFEST_NAME).isFile)

        // 用户受保护目录与非受管数据目录
        val overrideFile = File(piRoot, "overrides/profiles/2400x1080.json").apply {
            parentFile!!.mkdirs()
            writeText("""{"override":1}""")
        }
        val debugRecord = File(piRoot, "debug/record/state.json").apply {
            parentFile!!.mkdirs()
            writeText("""{"rec":1}""")
        }
        val configUser = File(piRoot, "config/local.json").apply {
            parentFile!!.mkdirs()
            writeText("""{"cfg":1}""")
        }
        val mapCache = File(piRoot, "map/island.json").apply {
            parentFile!!.mkdirs()
            writeText("""{"map":1}""")
        }

        // 构造临时残留
        val stagingDir = File(base, "pi.staging.12345").apply { mkdirs(); File(this, "x.tmp").writeText("a") }
        val backupDir = File(base, "pi.backup.12345").apply { mkdirs(); File(this, "y.tmp").writeText("b") }
        val legacyFp = File(base, "pi.fingerprint").apply { writeText("deadbeef") }

        // 健康快路径：清临时残留且不重复打开 pi.zip
        installerV1.ensureInstalled()
        assertEquals("healthy fast path must not reopen archive", 1, pkgV1.archiveOpenCount.get())
        assertFalse(stagingDir.exists())
        assertFalse(backupDir.exists())
        assertFalse(legacyFp.exists())

        // 模拟缺失文件 + 废弃旧文件，同版本启动自动自愈
        assertTrue(File(piRoot, "resource/pipeline/keep.json").delete())
        val strayObsolete = File(piRoot, "resource/stale/orphan.png").apply {
            parentFile!!.mkdirs()
            writeText("orphan")
        }
        installerV1.ensureInstalled()
        assertTrue(File(piRoot, "resource/pipeline/keep.json").isFile)
        assertFalse(strayObsolete.exists())
        assertFalse("empty parent dir must be pruned", File(piRoot, "resource/stale").exists())

        // 升级到 v2：keep.json 内容未变（校验 mtime 不被重写），新增 new.json，移除 old_template.png 与 obsolete.json
        val keepFile = File(piRoot, "resource/pipeline/keep.json")
        val sentinelMtime = 1_700_000_000_000L
        assertTrue(keepFile.setLastModified(sentinelMtime))

        val v2Files = mapOf(
            "interface.json" to """{"interface_version":2,"version":"2.0"}""",
            "resource/pipeline/keep.json" to """{"keep":true}""",
            "resource/pipeline/new.json" to """{"added":true}""",
        )
        val pkgV2 = ManifestZipPiPackage(v2Files)
        val installerV2 = PiInstaller(pkgV2, versionCode = 11)
        installerV2.ensureInstalled()

        assertEquals("unchanged file must skip disk rewrite", sentinelMtime, keepFile.lastModified())
        assertEquals("""{"interface_version":2,"version":"2.0"}""", File(piRoot, "interface.json").readText())
        assertEquals("""{"added":true}""", File(piRoot, "resource/pipeline/new.json").readText())
        assertFalse(File(piRoot, "resource/image/old_template.png").exists())
        assertFalse(File(piRoot, "resource_1080p/legacy/obsolete.json").exists())
        assertFalse(File(piRoot, "resource_1080p").exists())

        // 红线目录全部完好
        assertEquals("""{"override":1}""", overrideFile.readText())
        assertEquals("""{"rec":1}""", debugRecord.readText())
        assertEquals("""{"cfg":1}""", configUser.readText())
        assertEquals("""{"map":1}""", mapCache.readText())

        val report = installerV2.resourceManager.inspect(verifyHashes = true)
        assertTrue(report.isHealthyBundled)
        assertEquals(ResourceSource.BUNDLED, report.source)
        assertEquals(3, report.matchedFileCount)
        assertTrue(report.missingFiles.isEmpty())
        assertTrue(report.outdatedOrModifiedFiles.isEmpty())
        assertTrue(report.obsoleteFiles.isEmpty())
        assertTrue(report.staleTempEntries.isEmpty())
        assertEquals(listOf("overrides"), report.protectedEntriesPresent)
    }

    @Test
    fun `inspect detects same-size sha256 tamper and syncBundled heals only tampered file`() {
        val base = temp.newFolder("ext_tamper")
        every { AppPaths.ROOT } returns base

        val files = mapOf(
            "interface.json" to """{"v":"1"}""",
            "resource/pipeline/a.json" to """{"val":"AAAA"}""",
            "resource/pipeline/b.json" to """{"val":"BBBB"}""",
        )
        val installer = PiInstaller(ManifestZipPiPackage(files), versionCode = 1)
        val piRoot = installer.ensureInstalled()

        // 等长内容篡改（size 相同但 SHA-256 不同）
        File(piRoot, "resource/pipeline/a.json").writeText("""{"val":"XXXX"}""")
        val report = installer.resourceManager.inspect(verifyHashes = true)
        assertEquals(listOf("resource/pipeline/a.json"), report.outdatedOrModifiedFiles)
        assertEquals(2, report.matchedFileCount)

        val op = installer.resourceManager.syncBundled(forceAll = false)
        assertEquals(1, op.writtenFiles)
        assertEquals(2, op.skippedUnchangedFiles)
        assertEquals("""{"val":"AAAA"}""", File(piRoot, "resource/pipeline/a.json").readText())
    }

    @Test
    fun `custom pack is never overwritten on startup detects bundled update and supports mergeBundledMissing`() {
        val base = temp.newFolder("ext_custom")
        every { AppPaths.ROOT } returns base

        val v1Files = mapOf(
            "interface.json" to """{"v":"bundled-1"}""",
            "resource/pipeline/main.json" to """{"mode":"bundled"}""",
        )
        val installerV1 = PiInstaller(ManifestZipPiPackage(v1Files), versionCode = 1)
        val piRoot = installerV1.ensureInstalled()

        val overrideFile = File(piRoot, "overrides/profiles/1280x720.json").apply {
            parentFile!!.mkdirs()
            writeText("keep-override")
        }

        // 热导入自定义包（包含自定义修改与额外文件）
        val customZip = zipBytes(
            mapOf(
                "interface.json" to """{"v":"custom-1"}""",
                "resource/pipeline/main.json" to """{"mode":"custom-edit"}""",
                "resource/pipeline/custom_extra.json" to """{"extra":true}""",
            ),
        )
        val baseShaV1 = installerV1.resourceManager.bundledManifest().manifestSha256
        ResourcePackManager.importFromStream(
            input = ByteArrayInputStream(customZip),
            versionCode = 1,
            baseDir = base,
            bundledManifestSha256 = baseShaV1,
        )

        // 同一 APK 下刚导入时无内置更新提示
        val reportSameApk = installerV1.resourceManager.inspect()
        assertEquals(ResourceSource.CUSTOM, reportSameApk.source)
        assertFalse(reportSameApk.hasBundledUpdateForCustom)
        assertEquals(baseShaV1, reportSameApk.customBaseManifestSha256)

        // APK 升级到 v2（新增了 resource/pipeline/new_feature.json）+ 遗留临时目录
        val staleTemp = File(base, "pi.staging.999").apply { mkdirs(); File(this, "junk").writeText("1") }
        val v2Files = v1Files + ("resource/pipeline/new_feature.json" to """{"feature":2}""")
        val installerV2 = PiInstaller(ManifestZipPiPackage(v2Files), versionCode = 2)
        installerV2.ensureInstalled()

        // 启动绝不覆盖自定义包，但清理了临时残留并暴露 hasBundledUpdateForCustom=true
        assertFalse(staleTemp.exists())
        assertEquals("""{"mode":"custom-edit"}""", File(piRoot, "resource/pipeline/main.json").readText())
        assertTrue(File(piRoot, "resource/pipeline/custom_extra.json").isFile)
        assertFalse(File(piRoot, "resource/pipeline/new_feature.json").exists())

        val reportV2 = installerV2.resourceManager.inspect()
        assertTrue(reportV2.hasBundledUpdateForCustom)
        assertEquals(listOf("resource/pipeline/new_feature.json"), reportV2.missingFiles)
        assertTrue(
            "custom pack own file in installed_manifest should not be flagged obsolete while in custom mode",
            reportV2.obsoleteFiles.isEmpty(),
        )

        // 仅补齐内置缺失：保留用户修改与 custom_extra，仅补齐 new_feature.json
        val mergeOp = installerV2.resourceManager.mergeBundledMissing()
        assertEquals(ResourceSource.CUSTOM, mergeOp.sourceAfter)
        assertEquals(1, mergeOp.writtenFiles)
        assertEquals("""{"mode":"custom-edit"}""", File(piRoot, "resource/pipeline/main.json").readText())
        assertTrue(File(piRoot, "resource/pipeline/custom_extra.json").isFile)
        assertEquals("""{"feature":2}""", File(piRoot, "resource/pipeline/new_feature.json").readText())
        assertFalse(installerV2.resourceManager.inspect().hasBundledUpdateForCustom)

        // 切回内置同步：替换修改文件并清理 custom_extra.json，严格保留 overrides/
        val syncOp = installerV2.resourceManager.syncBundled(forceAll = false)
        assertEquals(ResourceSource.BUNDLED, syncOp.sourceAfter)
        assertEquals(1, syncOp.deletedObsoleteFiles)
        assertFalse(File(piRoot, "resource/pipeline/custom_extra.json").exists())
        assertEquals("""{"mode":"bundled"}""", File(piRoot, "resource/pipeline/main.json").readText())
        assertEquals("keep-override", overrideFile.readText())
    }

    @Test
    fun `cleanupObsolete deletes obsolete files temps and expired logs while preserving overrides and user data`() {
        val base = temp.newFolder("ext_cleanup")
        every { AppPaths.ROOT } returns base
        val fixedNow = 1_800_000_000_000L
        val eightDaysMs = 8L * 24 * 60 * 60 * 1000

        val files = mapOf(
            "interface.json" to """{"interface_version":2}""",
            "resource/pipeline/a.json" to "{}",
        )
        val installer = PiInstaller(
            pkg = ManifestZipPiPackage(files),
            versionCode = 1,
            logInclude = listOf("debug/**/*.log"),
            now = { fixedNow },
        )
        val piRoot = installer.ensureInstalled()

        val obsolete = File(piRoot, "resource/deprecated/old.png").apply {
            parentFile!!.mkdirs()
            writeText("0123456789")
        }
        val overrideFile = File(piRoot, "overrides/images/custom.png").apply {
            parentFile!!.mkdirs()
            writeText("override-img")
        }
        val staleLog = File(piRoot, "debug/agent.log").apply {
            parentFile!!.mkdirs()
            writeText("old-log")
            setLastModified(fixedNow - eightDaysMs)
        }
        val freshLog = File(piRoot, "debug/recent.log").apply {
            writeText("new-log")
            setLastModified(fixedNow - 1000L)
        }
        val staleTemp = File(base, "pi.backup.777").apply {
            mkdirs()
            File(this, "part").writeText("backup-data")
        }

        val op = installer.resourceManager.cleanupObsolete()
        assertEquals(1, op.deletedObsoleteFiles)
        assertEquals(1, op.deletedTempEntries)
        assertEquals(1, op.prunedEmptyDirs)
        assertEquals(1, op.prunedStaleLogs)
        assertTrue(op.freedBytes > 0)

        assertFalse(obsolete.exists())
        assertFalse(File(piRoot, "resource/deprecated").exists())
        assertFalse(staleTemp.exists())
        assertFalse(staleLog.exists())
        assertTrue(freshLog.isFile)
        assertTrue(overrideFile.isFile)
        assertNotNull(PiManifest.readFileOrNull(File(base, PiManifest.INSTALLED_MANIFEST_NAME)))
    }
}
