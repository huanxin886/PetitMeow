package com.aliothmoon.maafw.remote

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.ByteArrayOutputStream
import java.io.File
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class AgentInstallerCleanupTest {

    @get:Rule
    val temp = TemporaryFolder()

    private fun buildFakeApk(fingerprint: String, abis: Map<String, Map<String, String>>): File {
        val innerBundle = ByteArrayOutputStream().use { bos ->
            ZipOutputStream(bos).use { zos ->
                abis.forEach { (abi, files) ->
                    files.forEach { (rel, content) ->
                        zos.putNextEntry(ZipEntry("$abi/$rel"))
                        zos.write(content.toByteArray(Charsets.UTF_8))
                        zos.closeEntry()
                    }
                }
            }
            bos.toByteArray()
        }

        val apk = temp.newFile("fake-${fingerprint}.apk")
        ZipOutputStream(apk.outputStream()).use { zos ->
            zos.putNextEntry(ZipEntry("assets/agent.fingerprint"))
            zos.write(fingerprint.toByteArray(Charsets.UTF_8))
            zos.closeEntry()

            zos.putNextEntry(ZipEntry("assets/agent/bundle.zip"))
            zos.write(innerBundle)
            zos.closeEntry()
        }
        return apk
    }

    @Test
    fun `ensureInstalled removes stale ABI dirs and whitelisted legacy package dir while preserving unrelated dirs`() {
        val agentRoot = temp.newFolder("maafw-agent")
        val activePkgDir = File(agentRoot, "io.github.huanxin886.petitmeow").apply { mkdirs() }
        val legacyPkgDir = File(agentRoot, "io.github.huanxin886.petitmeow.next").apply {
            mkdirs()
            File(this, "arm64-v8a/agent_bin").apply { parentFile!!.mkdirs(); writeText("legacy") }
        }
        val unrelatedPkgDir = File(agentRoot, "com.example.otherapp").apply {
            mkdirs()
            File(this, "arm64-v8a/bin").apply { parentFile!!.mkdirs(); writeText("keep-other") }
        }
        val staleAbiDir = File(activePkgDir, "armeabi-v7a").apply {
            mkdirs()
            File(this, "old_agent").writeText("old-abi")
        }
        val staleX86Dir = File(activePkgDir, "x86_64").apply {
            mkdirs()
            File(this, "old_x86").writeText("old-x86")
        }

        val apk = buildFakeApk(
            fingerprint = "fp-001",
            abis = mapOf(
                "arm64-v8a" to mapOf("petit_agent" to "elf-arm64"),
                "x86_64" to mapOf("petit_agent" to "elf-x86"),
            ),
        )

        val installer = AgentInstaller(
            apkPath = apk.absolutePath,
            uid = 2000,
            supportedAbis = listOf("arm64-v8a", "x86_64"),
            agentRootDir = agentRoot,
            agentDir = activePkgDir,
            elapsedRealtimeMs = { 100L },
        )

        val target = installer.ensureInstalled()
        assertEquals(File(activePkgDir, "arm64-v8a"), target)
        assertTrue(File(target, "petit_agent").isFile)
        assertFalse("stale armeabi-v7a dir must be deleted", staleAbiDir.exists())
        assertFalse("stale x86_64 dir must be deleted", staleX86Dir.exists())
        assertFalse("whitelisted legacy package dir must be deleted", legacyPkgDir.exists())
        assertTrue("unrelated package dir must never be deleted", File(unrelatedPkgDir, "arm64-v8a/bin").isFile)

        // 快路径再次调用同样自动清理新出现的旧 ABI / 旧包名残留
        val newStaleAbi = File(activePkgDir, "x86").apply { mkdirs(); File(this, "a").writeText("1") }
        val newLegacy = File(agentRoot, "io.github.huanxin886.petitmeow.next").apply {
            mkdirs()
            File(this, "stale").writeText("2")
        }
        val secondTarget = installer.ensureInstalled()
        assertEquals(target, secondTarget)
        assertFalse(newStaleAbi.exists())
        assertFalse(newLegacy.exists())
        assertTrue(File(unrelatedPkgDir, "arm64-v8a/bin").isFile)
    }
}
