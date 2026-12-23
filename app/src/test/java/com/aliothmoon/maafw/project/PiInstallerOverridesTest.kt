package com.aliothmoon.maafw.project

import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.runner.PetitAgentEnv
import io.mockk.every
import io.mockk.mockkObject
import io.mockk.unmockkObject
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class PiInstallerOverridesTest {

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

    private fun makeZip(entries: Map<String, String>): ByteArray {
        val bos = ByteArrayOutputStream()
        ZipOutputStream(bos).use { zos ->
            entries.forEach { (name, text) ->
                zos.putNextEntry(ZipEntry(name))
                zos.write(text.toByteArray(Charsets.UTF_8))
                zos.closeEntry()
            }
        }
        return bos.toByteArray()
    }

    private fun zipPackage(entries: Map<String, String>): PiPackage {
        val bytes = makeZip(entries)
        return object : PiPackage {
            override fun manifest(): List<String> = emptyList()
            override fun open(path: String): InputStream = error("unused")
            override fun openArchive(): InputStream = ByteArrayInputStream(bytes)
        }
    }

    @Test
    fun `reinstall严格保留overrides目录并清理其他旧条目`() {
        val base = temp.newFolder("ext")
        every { AppPaths.ROOT } returns base
        val pkg = zipPackage(
            mapOf(
                "interface.json" to """{"interface_version":2,"name":"v1"}""",
                "resource/pipeline/main.json" to "{}",
            ),
        )
        val installer = PiInstaller(pkg, versionCode = 10)
        val piRoot = installer.ensureInstalled()

        val userProfile = File(piRoot, "overrides/profiles/2400x1080.json").apply {
            parentFile!!.mkdirs()
            writeText("""{"custom":true}""")
        }
        val staleFile = File(piRoot, "stale_agent_file.txt").apply { writeText("old") }

        installer.reinstall()

        assertTrue("overrides/ 必须在 reinstall 后保留", userProfile.isFile)
        assertEquals("""{"custom":true}""", userProfile.readText())
        assertFalse("非保护根级残留应随 wipe 清理", staleFile.exists())
        assertEquals(PiInstaller.SOURCE_BUNDLED, File(base, PiInstaller.PI_SOURCE_NAME).readText())
    }

    @Test
    fun `压缩包内若意外包含overrides条目也不覆盖用户本地文件`() {
        val base = temp.newFolder("ext2")
        every { AppPaths.ROOT } returns base
        val first = PiInstaller(
            zipPackage(mapOf("interface.json" to """{"interface_version":2}""")),
            versionCode = 1,
        )
        val piRoot = first.ensureInstalled()
        val local = File(piRoot, "overrides/profiles/1280x720.json").apply {
            parentFile!!.mkdirs()
            writeText("keep-me")
        }

        val second = PiInstaller(
            zipPackage(
                mapOf(
                    "interface.json" to """{"interface_version":2}""",
                    "overrides/profiles/1280x720.json" to "overwrite-attempt",
                ),
            ),
            versionCode = 2,
        )
        second.ensureInstalled()
        assertEquals("keep-me", local.readText())
    }

    @Test
    fun `ResourcePackManager热导入保留overrides并写入custom防止被内置包覆盖`() {
        val base = temp.newFolder("ext3")
        every { AppPaths.ROOT } returns base
        val bundledV1 = PiInstaller(
            zipPackage(mapOf("interface.json" to """{"version":"bundled-1"}""")),
            versionCode = 1,
        )
        val piRoot = bundledV1.ensureInstalled()
        val overrideFile = File(piRoot, "overrides/images/fishing/bite.png").apply {
            parentFile!!.mkdirs()
            writeText("png-data")
        }

        // 支持外层单一目录剥离
        val customZip = makeZip(
            mapOf(
                "petitmeow-resource/interface.json" to """{"version":"custom-2"}""",
                "petitmeow-resource/resource/pipeline/p.json" to """{"ok":true}""",
            ),
        )
        val imported = ResourcePackManager.importFromStream(ByteArrayInputStream(customZip), versionCode = 1, baseDir = base)
        assertEquals(2, imported.fileCount)
        assertTrue(ResourcePackManager.isCustomPackInstalled(base))
        assertEquals("""{"version":"custom-2"}""", File(piRoot, "interface.json").readText())
        assertEquals("png-data", overrideFile.readText())

        // APK versionCode 升级后 ensureInstalled 不覆盖自定义热导入包
        val bundledV2 = PiInstaller(
            zipPackage(mapOf("interface.json" to """{"version":"bundled-2"}""")),
            versionCode = 2,
        )
        bundledV2.ensureInstalled()
        assertEquals("""{"version":"custom-2"}""", File(piRoot, "interface.json").readText())

        // 手动恢复内置包后切回 bundled，同时继续保留 overrides/
        bundledV2.reinstall()
        assertEquals("""{"version":"bundled-2"}""", File(piRoot, "interface.json").readText())
        assertEquals("png-data", overrideFile.readText())
        assertFalse(ResourcePackManager.isCustomPackInstalled(base))
    }

    @Test
    fun `ResourcePackManager拒绝缺interfaceJson与zip-slip且保持原安装完好`() {
        val base = temp.newFolder("ext4")
        every { AppPaths.ROOT } returns base
        val installer = PiInstaller(
            zipPackage(mapOf("interface.json" to """{"version":"orig"}""")),
            versionCode = 1,
        )
        val piRoot = installer.ensureInstalled()

        val noInterface = makeZip(mapOf("resource/a.txt" to "hi"))
        assertThrows(PiUnpackException::class.java) {
            ResourcePackManager.importFromStream(ByteArrayInputStream(noInterface), 1, base)
        }
        assertEquals("""{"version":"orig"}""", File(piRoot, "interface.json").readText())

        val traversal = makeZip(mapOf("../escape.txt" to "bad", "interface.json" to "{}"))
        assertThrows(UnsafeZipEntryException::class.java) {
            ResourcePackManager.importFromStream(ByteArrayInputStream(traversal), 1, base)
        }
        assertEquals("""{"version":"orig"}""", File(piRoot, "interface.json").readText())
    }

    @Test
    fun `ResourcePackManager写元数据失败回滚文件与旧元数据并保留旧包备份`() {
        val base = temp.newFolder("ext5")
        every { AppPaths.ROOT } returns base
        val installer = PiInstaller(
            zipPackage(
                mapOf(
                    "interface.json" to """{"version":"orig"}""",
                    "resource/orig.txt" to "old-content",
                ),
            ),
            versionCode = 1,
        )
        val piRoot = installer.ensureInstalled()
        val overrideFile = File(piRoot, "overrides/keep.txt").apply {
            parentFile!!.mkdirs()
            writeText("keep-override")
        }
        val origRoots = File(base, PiInstaller.PI_ROOTS_NAME).readText()
        val origSource = File(base, PiInstaller.PI_SOURCE_NAME).readText()

        // 将 pi.version 替换为非空目录，迫使交换文件并写入前几项元数据后在写 pi.version 时抛 IOException
        val markerPath = File(base, PiInstaller.PI_MARKER_NAME)
        assertTrue(markerPath.delete())
        assertTrue(markerPath.mkdirs())
        File(markerPath, "blocker").writeText("block")

        val customZip = makeZip(
            mapOf(
                "interface.json" to """{"version":"custom-bad"}""",
                "custom_only/new.txt" to "new-content",
            ),
        )
        assertThrows(IOException::class.java) {
            ResourcePackManager.importFromStream(ByteArrayInputStream(customZip), versionCode = 2, baseDir = base)
        }

        // 文件与元数据均完整回滚，overrides 未受损
        assertEquals("""{"version":"orig"}""", File(piRoot, "interface.json").readText())
        assertEquals("old-content", File(piRoot, "resource/orig.txt").readText())
        assertFalse(File(piRoot, "custom_only").exists())
        assertEquals("keep-override", overrideFile.readText())
        assertEquals(origRoots, File(base, PiInstaller.PI_ROOTS_NAME).readText())
        assertEquals(origSource, File(base, PiInstaller.PI_SOURCE_NAME).readText())
        assertFalse(ResourcePackManager.isCustomPackInstalled(base))

        // 失败分支不得删除旧包备份，且 staging 已清理
        val backups = base.listFiles { f -> f.isDirectory && f.name.startsWith("pi.backup.") }.orEmpty()
        assertEquals(1, backups.size)
        assertEquals("""{"version":"orig"}""", File(backups.single(), "interface.json").readText())
        assertTrue(base.listFiles { f -> f.name.startsWith("pi.staging.") }.orEmpty().isEmpty())
    }

    @Test
    fun `PetitAgentEnv生成5个共享环境变量并正确追加overrides层`() {
        val piRoot = temp.newFolder("pi")
        val envVirtual = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets(90, 0, 0, 42),
        )
        assertEquals(5, envVirtual.size)
        assertEquals("shizuku", envVirtual[PetitAgentEnv.KEY_BACKEND_MODE])
        assertEquals("virtual", envVirtual[PetitAgentEnv.KEY_DISPLAY_MODE])
        assertEquals("0,0,0,0", envVirtual[PetitAgentEnv.KEY_SAFE_INSETS])
        assertEquals(File(piRoot, "overrides").absolutePath, envVirtual[PetitAgentEnv.KEY_OVERRIDES_DIR])
        assertEquals(
            PetitAgentEnv.nnapiProbeCacheFile(piRoot).absolutePath,
            envVirtual[PetitAgentEnv.KEY_NNAPI_PROBE_CACHE],
        )

        val envA11y = PetitAgentEnv.build(
            backend = RemoteBackend.ACCESSIBILITY,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets(90, 12, 0, 42),
        )
        assertEquals("accessibility", envA11y[PetitAgentEnv.KEY_BACKEND_MODE])
        assertEquals("foreground", envA11y[PetitAgentEnv.KEY_DISPLAY_MODE])
        assertEquals("90,12,0,42", envA11y[PetitAgentEnv.KEY_SAFE_INSETS])

        val base = listOf(File(piRoot, "resource").absolutePath)
        assertEquals(base, PetitAgentEnv.appendOverridesLayer(piRoot, base))

        File(piRoot, "overrides/image/test.png").apply {
            parentFile!!.mkdirs()
            writeText("x")
        }
        val withOverride = PetitAgentEnv.appendOverridesLayer(piRoot, base)
        assertEquals(2, withOverride.size)
        assertEquals(File(piRoot, "overrides").absolutePath, withOverride.last())
        // 再次调用不重复追加
        assertEquals(withOverride, PetitAgentEnv.appendOverridesLayer(piRoot, withOverride))
    }
}
