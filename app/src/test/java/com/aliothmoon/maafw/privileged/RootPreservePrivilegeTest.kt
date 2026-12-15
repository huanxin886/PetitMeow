package com.aliothmoon.maafw.privileged

import android.content.Context
import android.content.pm.ApplicationInfo
import android.os.Process
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.root.RootServiceBootstrapProvider
import com.aliothmoon.maafw.settings.AppSettings
import com.aliothmoon.maafw.settings.AppSettingsManager
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkStatic
import io.mockk.unmockkStatic
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

/**
 * 核验云手机 Root 保权兼容模式（--preserve-root）4 处联动契约与设置隔离：
 * 1. launcher.c 支持 --preserve-root 跳过降权，同时保留默认降权与 Shizuku 直 exec；
 * 2. RootServiceBootstrapProvider 同步放行 Process.ROOT_UID(0) 与 Process.SHELL_UID(2000)；
 * 3. SuSpawner 保权模式下不降 runcon u:r:shell:s0；
 * 4. ProcessServiceConnectorBackend 下发 --preserve-root 时仍保留 externalFilesRepairCommand 属主修复；
 * 5. AppSettings 默认关闭且绝不进入跨机 PORTABLE_SETTINGS。
 */
class RootPreservePrivilegeTest {

    @get:Rule
    val tempDir = TemporaryFolder()

    @Test
    fun `launcher_c parses preserve-root flag and skips uid demotion only when preserve_root and uid 0`() {
        val launcher = File("src/main/native/launcher.c").takeIf { it.isFile }
            ?: File("app/src/main/native/launcher.c")
        val source = launcher.readText()

        assertTrue(source.contains("bool preserve_root;"))
        assertTrue(source.contains("""strcmp(argv[i], "--preserve-root") == 0"""))
        assertTrue(source.contains("if (args.preserve_root && getuid() == 0)"))
        val preserveIdx = source.indexOf("if (args.preserve_root && getuid() == 0)")
        val demoteIdx = source.indexOf("apply_shell_groups();", startIndex = source.indexOf("if (child == 0)"))
        assertTrue("preserve_root check must run before shell demotion", preserveIdx in 1 until demoteIdx)
    }

    @Test
    fun `bootstrap provider allows shell and root callers while rejecting app uids`() {
        assertTrue(RootServiceBootstrapProvider.isAllowedBootstrapCallerUid(Process.SHELL_UID))
        assertTrue(RootServiceBootstrapProvider.isAllowedBootstrapCallerUid(Process.ROOT_UID))
        assertFalse(RootServiceBootstrapProvider.isAllowedBootstrapCallerUid(1000))
        assertFalse(RootServiceBootstrapProvider.isAllowedBootstrapCallerUid(10343))
        assertFalse(RootServiceBootstrapProvider.isAllowedBootstrapCallerUid(-1))
    }

    @Test
    fun `SuSpawner omits u_r_shell_s0 downgrade when preserveRoot is enabled`() {
        val defaultCmd = SuSpawner.wrapCommand("/x/liblauncher.so", "'/x/liblauncher.so' --token='t'", preserveRoot = false)
        assertTrue(defaultCmd.contains("for dom in u:r:magisk:s0 u:r:su:s0 u:r:shell:s0; do"))

        val preserveCmd = SuSpawner.wrapCommand("/x/liblauncher.so", "'/x/liblauncher.so' --token='t'", preserveRoot = true)
        assertTrue(preserveCmd.contains("for dom in u:r:magisk:s0 u:r:su:s0; do"))
        assertFalse(preserveCmd.contains("u:r:shell:s0"))
    }

    @Test
    fun `ProcessServiceConnectorBackend passes preserve-root flag and keeps external files repair command`() {
        val nativeDir = tempDir.newFolder("lib")
        val launcher = File(nativeDir, "liblauncher.so").apply { writeText("stub") }
        val logFile = File(tempDir.root, "root_launch_debug.log")
        val filesRoot = tempDir.newFolder("files")
        val cacheRoot = tempDir.newFolder("cache")

        val appInfo = ApplicationInfo().apply {
            nativeLibraryDir = nativeDir.absolutePath
            sourceDir = "/data/app/base.apk"
            uid = 10343
        }
        val context = mockk<Context>(relaxed = true).apply {
            every { applicationContext } returns this
            every { applicationInfo } returns appInfo
            every { packageName } returns "com.example.petit"
            every { getExternalFilesDir(null) } returns filesRoot
            every { filesDir } returns filesRoot
            every { cacheDir } returns cacheRoot
        }
        AppPaths.init(context)

        var capturedPreserveFlag: Boolean? = null
        val spawner = object : ProcessSpawner {
            override fun wrapCommand(launcherPath: String, invocation: String): String =
                wrapCommand(launcherPath, invocation, false)

            override fun wrapCommand(launcherPath: String, invocation: String, preserveRoot: Boolean): String {
                capturedPreserveFlag = preserveRoot
                return SuSpawner.wrapCommand(launcherPath, invocation, preserveRoot)
            }

            override fun spawn(command: String): SpawnHandle? = null
            override fun run(command: String): List<String> = emptyList()
        }

        class TestRootConnector(private val preserve: Boolean) : ProcessServiceConnectorBackend(spawner) {
            override val backend = RemoteBackend.ROOT
            override val eventPrefix = "ROOT"
            override val processNameSuffix = "root_service"
            override val serviceClass: Class<*> = Any::class.java
            override val logFileName = "root_launch_debug.log"
            override fun shouldPreserveRoot(): Boolean = preserve
            fun buildCmdForTest(token: String, log: File): String = buildStartCommand(token, log)
        }

        mockkStatic(Process::class)
        try {
            every { Process.myUid() } returns 10343
            assertTrue(launcher.exists())

            val preserved = TestRootConnector(preserve = true).apply { initialize(context) }
            val cmdPreserve = preserved.buildCmdForTest("tok-1", logFile)
            assertEquals(true, capturedPreserveFlag)
            assertTrue(cmdPreserve.contains("--preserve-root"))
            assertTrue(cmdPreserve.contains("/data/media/0/Android/data/com.example.petit/files"))
            assertFalse(cmdPreserve.contains("u:r:shell:s0"))

            val normal = TestRootConnector(preserve = false).apply { initialize(context) }
            val cmdNormal = normal.buildCmdForTest("tok-2", logFile)
            assertEquals(false, capturedPreserveFlag)
            assertFalse(cmdNormal.contains("--preserve-root"))
            assertTrue(cmdNormal.contains("u:r:shell:s0"))
        } finally {
            unmockkStatic(Process::class)
        }
    }

    @Test
    fun `preserveRootPrivilege defaults to false and is excluded from portable export whitelist`() {
        assertEquals("false", AppSettings().preserveRootPrivilege)
        assertFalse(
            "preserveRootPrivilege is device-specific and must not be exported across devices",
            "preserveRootPrivilege" in AppSettingsManager.portableSettingKeyNames(),
        )
    }
}
