package com.aliothmoon.maafw.wallpaper

import android.content.ContentResolver
import android.content.Context
import android.net.Uri
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.settings.AppSettingsManager
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.unmockkObject
import java.io.ByteArrayInputStream
import java.io.File
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.runTest
import org.junit.After
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class WallpaperStoreSessionIsolationTest {

    @get:Rule
    val temp = TemporaryFolder()

    @Before
    fun setUp() {
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.IO } returns Dispatchers.Unconfined
    }

    @After
    fun tearDown() {
        unmockkObject(MaaDispatchers)
    }

    @Test
    fun `prepareSource isolates each session by UUID so old cleanup never deletes new pick`() = runTest {
        val cacheDir = temp.newFolder("cache")
        val filesDir = temp.newFolder("files")
        val uriA = mockk<Uri>()
        val uriB = mockk<Uri>()
        val resolver = mockk<ContentResolver>()
        every { resolver.openInputStream(uriA) } answers { ByteArrayInputStream("img-A".toByteArray()) }
        every { resolver.openInputStream(uriB) } answers { ByteArrayInputStream("img-B".toByteArray()) }

        val context = mockk<Context>()
        every { context.cacheDir } returns cacheDir
        every { context.filesDir } returns filesDir
        every { context.contentResolver } returns resolver

        val settings = mockk<AppSettingsManager>()
        every { settings.wallpaper } returns MutableStateFlow(WallpaperSettings())

        val store = WallpaperStore(context, settings)
        val pathA = store.prepareSource(uriA)
        val pathB = store.prepareSource(uriB)

        assertNotNull(pathA)
        assertNotNull(pathB)
        assertNotEquals("每次选图必须写入独立 UUID 路径", pathA, pathB)
        assertTrue(File(pathA!!).isFile)
        assertTrue(File(pathB!!).isFile)

        // 旧会话清理只删 pathA，绝对不误删新选原图 pathB（Astra U08）
        assertTrue(store.deleteSessionSourceFile(pathA))
        assertFalse(File(pathA).exists())
        assertTrue(File(pathB).exists())

        // 拒绝删除目录外任意文件（路径隔离防护）
        val outside = File(filesDir, "keep_me.txt").apply { writeText("keep") }
        assertFalse(store.deleteSessionSourceFile(outside.absolutePath))
        assertTrue(outside.exists())

        // 过期孤儿文件按 TTL 清理，新文件保留
        val oldOrphan = File(File(cacheDir, "wallpaper_sources"), "bg_src_stale.tmp").apply {
            writeText("stale")
            setLastModified(1_000L)
        }
        store.pruneExpiredOrphansLocked(nowMs = 10_000_000L, maxAgeMs = 60_000L)
        assertFalse(oldOrphan.exists())
        assertTrue(File(pathB).exists())
    }
}
