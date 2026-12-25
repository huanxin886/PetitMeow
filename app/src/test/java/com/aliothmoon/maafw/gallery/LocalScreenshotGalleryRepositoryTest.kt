package com.aliothmoon.maafw.gallery

import com.aliothmoon.maafw.ui.gallery.LocalGalleryViewModel
import java.io.File
import java.nio.file.Files
import java.time.ZoneId
import java.time.ZonedDateTime
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class LocalScreenshotGalleryRepositoryTest {

    private val shanghai = ZoneId.of("Asia/Shanghai")

    private fun tempDir(prefix: String): File =
        Files.createTempDirectory(prefix).toFile().apply { deleteOnExit() }

    private fun writePngStub(file: File, sizeBytes: Int = 64): File {
        file.parentFile?.mkdirs()
        file.writeBytes(ByteArray(sizeBytes) { (it % 127).toByte() })
        return file
    }

    @Test
    fun rejectsTraversalControlCharsAndSiblingPrefixSpoofing() {
        assertFalse(LocalScreenshotGalleryRepository.isSafeRelativeSubdirSpec(""))
        assertFalse(LocalScreenshotGalleryRepository.isSafeRelativeSubdirSpec("../outside"))
        assertFalse(LocalScreenshotGalleryRepository.isSafeRelativeSubdirSpec("overrides/../../etc"))
        assertFalse(LocalScreenshotGalleryRepository.isSafeRelativeSubdirSpec("/etc/passwd"))
        assertFalse(LocalScreenshotGalleryRepository.isSafeRelativeSubdirSpec("\\\\server\\share"))
        assertFalse(LocalScreenshotGalleryRepository.isSafeRelativeSubdirSpec("C:\\Windows\\System32"))
        assertFalse(LocalScreenshotGalleryRepository.isSafeRelativeSubdirSpec("shots\u0000evil"))
        assertFalse(LocalScreenshotGalleryRepository.isSafeRelativeSubdirSpec("shots/*/bad"))
        assertTrue(LocalScreenshotGalleryRepository.isSafeRelativeSubdirSpec("overrides/fishing_screenshots"))
        assertTrue(LocalScreenshotGalleryRepository.isSafeRelativeSubdirSpec("screenshots/cooking/miracle_feast"))

        val base = tempDir("gallery_prefix_check")
        val allowed = File(base, "shots").apply { mkdirs() }.canonicalFile
        val siblingSpoof = File(base, "shots_evil/leak.png").also { writePngStub(it) }.canonicalFile
        val inside = File(allowed, "sub/ok.png").also { writePngStub(it) }.canonicalFile

        assertTrue(LocalScreenshotGalleryRepository.isStrictlyWithinDirectory(inside, allowed))
        assertFalse(LocalScreenshotGalleryRepository.isStrictlyWithinDirectory(siblingSpoof, allowed))
    }

    @Test
    fun scansNativeAndMigratedDirectoriesDeduplicatesAndParsesMetadata() {
        val piRoot = tempDir("gallery_scan_root")
        // 本仓 radiant_screenshot.cpp 默认路径
        val nativeFish = writePngStub(
            File(piRoot, "overrides/fishing_screenshots/radiant_pond_20261224-183015-120_1.png"),
            sizeBytes = 256,
        )
        val speciesTagged = writePngStub(
            File(piRoot, "screenshots/fishing/radiant_coastal__Koi__20261225-091500-005_2.png"),
            sizeBytes = 512,
        )
        // 本仓 miracle_feast 默认路径 + 上游 #1588 迁移路径 + 0 字节文件（应跳过）+ 非图片文件（应跳过）
        val feastNative = writePngStub(
            File(piRoot, "overrides/cooking_screenshots/miracle_feast/radiant_miracle_feast_20261223-210000-001_3.png"),
            sizeBytes = 1024,
        )
        val feastMigrated = writePngStub(
            File(piRoot, "screenshots/cooking/miracle_feast/20261222-140000-123456-deadbeef.png"),
            sizeBytes = 128,
        )
        File(piRoot, "overrides/fishing_screenshots/empty.png").apply { createNewFile() }
        File(piRoot, "overrides/fishing_screenshots/notes.txt").writeText("ignored")

        val repo = LocalScreenshotGalleryRepository(
            piRoot = piRoot,
            extraRelativeSubdirs = listOf(
                "../escape_attempt" to GalleryCategory.RADIANT_FISH,
            ),
            zoneId = shanghai,
        )

        val items = repo.scanAll()
        assertEquals(4, items.size)
        // 默认按拍摄时间倒序：2026-12-25 -> 12-24 -> 12-23 -> 12-22
        assertEquals(speciesTagged.canonicalPath, items[0].canonicalPath)
        assertEquals("Koi", items[0].speciesHint)
        assertEquals("coastal", items[0].modeTag)
        assertEquals(GalleryCategory.RADIANT_FISH, items[0].category)
        assertEquals("2026-12-25", items[0].dayKey)

        assertEquals(nativeFish.canonicalPath, items[1].canonicalPath)
        assertEquals("pond", items[1].modeTag)
        assertEquals(GalleryCategory.RADIANT_FISH, items[1].category)

        assertEquals(feastNative.canonicalPath, items[2].canonicalPath)
        assertEquals("miracle_feast", items[2].modeTag)
        assertEquals(GalleryCategory.MIRACLE_FEAST, items[2].category)

        assertEquals(feastMigrated.canonicalPath, items[3].canonicalPath)
        assertEquals(GalleryCategory.MIRACLE_FEAST, items[3].category)
        assertEquals("2026-12-22", items[3].dayKey)

        val summary = repo.buildSummary(items)
        assertEquals(4, summary.totalCount)
        assertEquals(2, summary.radiantCount)
        assertEquals(2, summary.feastCount)

        // 按分类、关键词、时间窗、排序筛选
        val nowMs = ZonedDateTime.of(2026, 12, 25, 12, 0, 0, 0, shanghai).toInstant().toEpochMilli()
        val onlyToday = repo.filterItems(items, GalleryFilterState(timeFilter = GalleryTimeFilter.TODAY), nowMs)
        assertEquals(1, onlyToday.size)
        assertEquals("Koi", onlyToday.single().speciesHint)

        val byQuery = repo.filterItems(items, GalleryFilterState(query = "koi"), nowMs)
        assertEquals(1, byQuery.size)

        val bySize = repo.filterItems(items, GalleryFilterState(sortMode = GallerySortMode.SIZE_DESC), nowMs)
        assertEquals(1024L, bySize.first().fileSizeBytes)
    }

    @Test
    fun safeDeleteAndShareRejectOutsideTargetsAndAllowContainedShots() {
        val parent = tempDir("gallery_delete_scope")
        val piRoot = File(parent, "pi").apply { mkdirs() }
        val outsideFile = writePngStub(File(parent, "secret_outside.png"))
        val traversalRef = File(piRoot, "overrides/fishing_screenshots/../../../secret_outside.png")
        val insideFile = writePngStub(
            File(piRoot, "overrides/fishing_screenshots/radiant_spot_20261224-100000-000_1.png"),
        )

        val repo = LocalScreenshotGalleryRepository(piRoot = piRoot, zoneId = shanghai)

        // 越界文件与含 `..` 路径穿越引用均被严格拦截，外部文件保持完好
        assertTrue(repo.deleteSafely(outsideFile).isFailure)
        assertTrue(repo.deleteSafely(traversalRef).isFailure)
        assertTrue(repo.validateShareableFile(outsideFile).isFailure)
        assertTrue(outsideFile.isFile)

        // 合法目录内截图允许分享与安全删除
        assertTrue(repo.validateShareableFile(insideFile).isSuccess)
        val vm = LocalGalleryViewModel(
            repository = repo,
            clock = { ZonedDateTime.of(2026, 12, 25, 10, 0, 0, 0, shanghai).toInstant().toEpochMilli() },
            autoScan = false,
        )
        vm.refreshSync()
        assertEquals(1, vm.uiState.value.filteredItems.size)

        val target = vm.uiState.value.filteredItems.single()
        vm.openPreview(target)
        assertEquals(target.canonicalPath, vm.uiState.value.previewItem?.canonicalPath)
        assertTrue(vm.deleteItemSync(target).isSuccess)
        assertFalse(insideFile.exists())
        assertTrue(vm.uiState.value.filteredItems.isEmpty())
        assertEquals(null, vm.uiState.value.previewItem)
    }
}
