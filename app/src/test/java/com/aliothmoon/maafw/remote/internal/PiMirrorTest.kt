package com.aliothmoon.maafw.remote.internal

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.PipedInputStream
import java.io.PipedOutputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.Files
import java.util.concurrent.atomic.AtomicReference
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class PiMirrorTest {

    @get:Rule
    val temp = TemporaryFolder()

    private fun createSamplePiRoot(): File {
        val root = temp.newFolder("pi_src")
        File(root, "interface.json").writeText("""{"name":"demo","version":"1.0"}""")
        File(root, "resource/pipeline/main.json").apply {
            parentFile!!.mkdirs()
            writeText("""{"Start":{"next":[]}}""")
        }
        File(root, "custom/pack/extra.json").apply {
            parentFile!!.mkdirs()
            writeText("""{"custom":true}""")
        }
        File(root, "overrides/profiles/1280x720.json").apply {
            parentFile!!.mkdirs()
            writeText("""{"anchors":{"ok":[10,20]}}""")
        }
        File(root, "overrides/blueprints/island_a.json").apply {
            parentFile!!.mkdirs()
            writeText("""{"cells":[1,2,3]}""")
        }
        // 大体积纯输出与缓存目录必须被显式跳过
        File(root, "debug/maafw.log").apply {
            parentFile!!.mkdirs()
            writeText("huge debug log")
        }
        File(root, "logs/old.log").apply {
            parentFile!!.mkdirs()
            writeText("old log")
        }
        File(root, "cache/blob.bin").apply {
            parentFile!!.mkdirs()
            writeBytes(ByteArray(1024) { 0x42 })
        }
        File(root, "scratch.tmp").writeText("temp junk")
        return root
    }

    private fun packToBytes(piRoot: File): ByteArray {
        val out = ByteArrayOutputStream()
        PiMirror.writeArchive(piRoot, out)
        return out.toByteArray()
    }

    private fun buildRawZip(entries: List<Triple<String, ByteArray, ByteArray?>>): ByteArray {
        val out = ByteArrayOutputStream()
        ZipOutputStream(out).use { zip ->
            for ((name, bytes, extra) in entries) {
                val entry = ZipEntry(name).apply {
                    if (extra != null) this.extra = extra
                }
                zip.putNextEntry(entry)
                zip.write(bytes)
                zip.closeEntry()
            }
        }
        return out.toByteArray()
    }

    @Test
    fun syncExcludesOutputAndCacheDirsPreservesOverridesAndCreatesEmptyDebugDir() {
        val src = createSamplePiRoot()
        val mirrorBase = temp.newFolder("mirror_base")
        val fp = PiMirror.computeFingerprint(src)
        assertTrue(PiMirror.isValidFingerprint(fp))

        val archive = packToBytes(src)
        val active = PiMirror.stageFromStream(
            input = ByteArrayInputStream(archive),
            mirrorBaseDir = mirrorBase,
            fingerprint = fp,
            currentUid = 2000,
        )

        assertEquals(File(mirrorBase, "pi").canonicalFile, active.canonicalFile)
        assertTrue(File(active, "interface.json").isFile)
        assertTrue(File(active, "resource/pipeline/main.json").isFile)
        assertTrue(File(active, "custom/pack/extra.json").isFile)
        assertTrue(File(active, "overrides/profiles/1280x720.json").isFile)
        assertTrue(File(active, "overrides/blueprints/island_a.json").isFile)

        // 跳过目录不拷贝历史文件，但目标根会自动建空 debug/ 供运行期落日志
        assertTrue(File(active, "debug").isDirectory)
        assertFalse(File(active, "debug/maafw.log").exists())
        assertFalse(File(active, "logs").exists())
        assertFalse(File(active, "cache").exists())
        assertFalse(File(active, "scratch.tmp").exists())

        // 无残留 staging/backup 临时目录
        val children = mirrorBase.listFiles().orEmpty().map { it.name }.sorted()
        assertEquals(listOf(PiMirror.FINGERPRINT_FILE_NAME, PiMirror.ACTIVE_DIR_NAME), children)
    }

    @Test
    fun fingerprintIsDeterministicDetectsSameLengthSameMtimeOverridesEditAndReusesWhenMatched() {
        val src = createSamplePiRoot()
        val mirrorBase = temp.newFolder("mirror_reuse")

        val fp1 = PiMirror.computeFingerprint(src)
        val fp2 = PiMirror.computeFingerprint(src)
        assertEquals(fp1, fp2)

        val active = PiMirror.stageFromStream(
            input = ByteArrayInputStream(packToBytes(src)),
            mirrorBaseDir = mirrorBase,
            fingerprint = fp1,
            currentUid = 2000,
        )
        // 指纹与 uid 均一致：0 拷贝直接命中复用
        assertEquals(
            active.canonicalFile,
            PiMirror.findMatchingMirror(mirrorBase, fp1, currentUid = 2000)?.canonicalFile,
        )
        // uid 变更（跨后端身份）：不复用旧目录
        assertNull(PiMirror.findMatchingMirror(mirrorBase, fp1, currentUid = 0))

        // 即使同长度且人为保持完全相同的 lastModified，overrides 内容变更也必须改变指纹
        val overrideFile = File(src, "overrides/profiles/1280x720.json")
        val originalMtime = overrideFile.lastModified()
        val originalText = overrideFile.readText()
        val editedText = originalText.replace("10", "11")
        assertEquals(originalText.length, editedText.length)
        overrideFile.writeText(editedText)
        overrideFile.setLastModified(originalMtime)

        val fp3 = PiMirror.computeFingerprint(src)
        assertNotEquals("overrides 内容修改必须改变指纹", fp1, fp3)
        assertNull(PiMirror.findMatchingMirror(mirrorBase, fp3, currentUid = 2000))

        // 仅修改被跳过的 debug/ 日志不得触发重新同步
        File(src, "debug/maafw.log").writeText("more debug output that must not affect fingerprint")
        assertEquals(fp3, PiMirror.computeFingerprint(src))
    }

    @Test
    fun atomicSwapReplacesOldFilesAndFailedStageCleansStagingPreservingHealthyMirror() {
        val src = createSamplePiRoot()
        val mirrorBase = temp.newFolder("mirror_atomic")
        val fpV1 = PiMirror.computeFingerprint(src)
        val activeV1 = PiMirror.stageFromStream(
            input = ByteArrayInputStream(packToBytes(src)),
            mirrorBaseDir = mirrorBase,
            fingerprint = fpV1,
            currentUid = 2000,
        )
        assertTrue(File(activeV1, "custom/pack/extra.json").isFile)

        // 模拟恶意的失败同步（Zip Slip）：必须抛异常、清零 staging，且原健康镜像与指纹丝毫无损
        val maliciousZip = buildRawZip(
            listOf(
                Triple("interface.json", """{"ok":true}""".toByteArray(), null),
                Triple("../escape.txt", "pwn".toByteArray(), null),
            ),
        )
        var threw = false
        try {
            PiMirror.stageFromStream(
                input = ByteArrayInputStream(maliciousZip),
                mirrorBaseDir = mirrorBase,
                fingerprint = "v1:badarchive",
                currentUid = 2000,
            )
        } catch (_: PiMirrorSecurityException) {
            threw = true
        }
        assertTrue("恶意归档必须被拦截", threw)
        // 无任何 staging 残留，原 v1 镜像仍可 0 拷贝命中
        assertEquals(
            listOf(PiMirror.FINGERPRINT_FILE_NAME, PiMirror.ACTIVE_DIR_NAME),
            mirrorBase.listFiles().orEmpty().map { it.name }.sorted(),
        )
        assertNotNull(PiMirror.findMatchingMirror(mirrorBase, fpV1, currentUid = 2000))
        assertTrue(File(activeV1, "custom/pack/extra.json").isFile)

        // 合法 v2 升级：删除 custom/pack/extra.json 并新增 resource/v2.txt，原子切换后旧文件消失
        assertTrue(File(src, "custom/pack/extra.json").delete())
        File(src, "resource/v2.txt").writeText("v2")
        val fpV2 = PiMirror.computeFingerprint(src)
        val activeV2 = PiMirror.stageFromStream(
            input = ByteArrayInputStream(packToBytes(src)),
            mirrorBaseDir = mirrorBase,
            fingerprint = fpV2,
            currentUid = 2000,
        )
        assertFalse(File(activeV2, "custom/pack/extra.json").exists())
        assertTrue(File(activeV2, "resource/v2.txt").isFile)
        assertNotNull(PiMirror.findMatchingMirror(mirrorBase, fpV2, currentUid = 2000))
        assertEquals(
            listOf(PiMirror.FINGERPRINT_FILE_NAME, PiMirror.ACTIVE_DIR_NAME),
            mirrorBase.listFiles().orEmpty().map { it.name }.sorted(),
        )
    }

    @Test
    fun concurrentPipeStreamingStagesLargePayloadWithoutDeadlock() {
        val src = createSamplePiRoot()
        // 写入大于典型 64KB 管道缓冲区的测试数据，验证并发流式写读不死锁
        File(src, "resource/model/weights.bin").apply {
            parentFile!!.mkdirs()
            writeBytes(ByteArray(256 * 1024) { (it % 251).toByte() })
        }
        val fp = PiMirror.computeFingerprint(src)
        val mirrorBase = temp.newFolder("mirror_pipe")

        val pipeIn = PipedInputStream(8 * 1024)
        val pipeOut = PipedOutputStream(pipeIn)
        val writerError = AtomicReference<Throwable?>(null)
        val writer = Thread {
            try {
                PiMirror.writeArchive(src, pipeOut)
            } catch (t: Throwable) {
                writerError.set(t)
            }
        }
        writer.start()

        val active = PiMirror.stageFromStream(
            input = pipeIn,
            mirrorBaseDir = mirrorBase,
            fingerprint = fp,
            currentUid = 2000,
        )
        writer.join(5_000L)

        assertFalse("写线程必须正常退出", writer.isAlive)
        assertNull("写线程不得出错: ${writerError.get()}", writerError.get())
        assertEquals(256 * 1024L, File(active, "resource/model/weights.bin").length())
    }

    @Test
    fun securityGuardsRejectTraversalAbsolutePathsControlCharsDuplicatesLimitsAndSymlinks() {
        // 1. 路径穿越与绝对路径、盘符、NUL/控制字符
        val badNames = listOf(
            "../evil.json",
            "a/../../evil.json",
            "/etc/passwd",
            "\\windows\\system.ini",
            "C:/evil.json",
            "bad\u0000name.json",
            "bad\nname.json",
        )
        for (bad in badNames) {
            val zip = buildRawZip(
                listOf(
                    Triple("interface.json", "{}".toByteArray(), null),
                    Triple(bad, "x".toByteArray(), null),
                ),
            )
            assertSecurityRejected("entry=$bad", zip)
        }

        // 2. 规范化后碰撞的重复条目（绕过标准 ZipOutputStream 字面查重，验证解包端规范名查重）
        val dupZip = buildRawZip(
            listOf(
                Triple("interface.json", "{}".toByteArray(), null),
                Triple("resource/a.txt", "1".toByteArray(), null),
                Triple("resource/./a.txt", "2".toByteArray(), null),
            ),
        )
        assertSecurityRejected("duplicate normalized entry", dupZip)

        // 3. 带 ASi Unix S_IFLNK extra 的符号链接条目
        val asiSymlinkExtra = ByteBuffer.allocate(4 + 14).order(ByteOrder.LITTLE_ENDIAN).apply {
            putShort(0x756E.toShort()) // ASi Unix header id
            putShort(14.toShort()) // data size
            putInt(0) // crc placeholder
            putShort(0xA1FF.toShort()) // S_IFLNK (0120000) | 0777
            putInt(0) // size
            putShort(0) // uid
            putShort(0) // gid
        }.array()
        val symlinkZip = buildRawZip(
            listOf(
                Triple("interface.json", "{}".toByteArray(), null),
                Triple("resource/link", "/etc/hosts".toByteArray(), asiSymlinkExtra),
            ),
        )
        assertSecurityRejected("unix symlink extra", symlinkZip)

        // 4. 单文件大小超限（按实际解压流实时计数拦截）
        val singleOversizeZip = buildRawZip(
            listOf(
                Triple("interface.json", "{}".toByteArray(), null),
                Triple("resource/big.bin", ByteArray(2048) { 1 }, null),
            ),
        )
        assertSecurityRejected(
            "single file limit",
            singleOversizeZip,
            limits = PiMirror.Limits(maxEntries = 100, maxSingleFileBytes = 1024L, maxTotalBytes = 10_000L),
        )

        // 5. 总解压大小超限
        val totalOversizeZip = buildRawZip(
            listOf(
                Triple("interface.json", "{}".toByteArray(), null),
                Triple("resource/f1.bin", ByteArray(800) { 1 }, null),
                Triple("resource/f2.bin", ByteArray(800) { 2 }, null),
            ),
        )
        assertSecurityRejected(
            "total size limit",
            totalOversizeZip,
            limits = PiMirror.Limits(maxEntries = 100, maxSingleFileBytes = 1024L, maxTotalBytes = 1200L),
        )

        // 6. 最大条目数超限
        val tooManyEntriesZip = buildRawZip(
            listOf(
                Triple("interface.json", "{}".toByteArray(), null),
                Triple("resource/a.txt", "1".toByteArray(), null),
                Triple("resource/b.txt", "2".toByteArray(), null),
                Triple("resource/c.txt", "3".toByteArray(), null),
            ),
        )
        assertSecurityRejected(
            "entry count limit",
            tooManyEntriesZip,
            limits = PiMirror.Limits(maxEntries = 3, maxSingleFileBytes = 1024L, maxTotalBytes = 10_000L),
        )

        // 7. 缺失 interface.json 或空 interface.json
        val missingEntryZip = buildRawZip(listOf(Triple("resource/a.txt", "1".toByteArray(), null)))
        assertSecurityRejected("missing interface.json", missingEntryZip)

        val emptyEntryZip = buildRawZip(listOf(Triple("interface.json", ByteArray(0), null)))
        assertSecurityRejected("empty interface.json", emptyEntryZip)

        // 8. 非法 fingerprint
        assertFalse(PiMirror.isValidFingerprint(null))
        assertFalse(PiMirror.isValidFingerprint(""))
        assertFalse(PiMirror.isValidFingerprint("v1:abc\n2000"))
        assertFalse(PiMirror.isValidFingerprint("../bad"))
    }

    @Test
    fun securityGuardRejectsPrePlantedFilesystemSymlinkWhenSupported() {
        val staging = temp.newFolder("symlink_staging")
        val outside = temp.newFolder("outside_target")
        val linkDir = File(staging, "resource")
        val symlinkCreated = runCatching {
            Files.createSymbolicLink(linkDir.toPath(), outside.toPath())
            true
        }.getOrDefault(false)
        if (!symlinkCreated) {
            // 部分无开发者模式权限的 Windows 环境不支持非提权建符号链接，直接跳过文件系统软链创建项
            return
        }
        val zip = buildRawZip(
            listOf(
                Triple("interface.json", "{}".toByteArray(), null),
                Triple("resource/pwn.txt", "escape".toByteArray(), null),
            ),
        )
        var rejected = false
        try {
            PiMirror.extractArchiveSafely(ByteArrayInputStream(zip), staging)
        } catch (_: PiMirrorSecurityException) {
            rejected = true
        }
        assertTrue("预先植入的目录符号链接必须被拒绝", rejected)
        assertFalse(File(outside, "pwn.txt").exists())
    }

    private fun assertSecurityRejected(
        label: String,
        zipBytes: ByteArray,
        limits: PiMirror.Limits = PiMirror.Limits(),
    ) {
        val base = temp.newFolder()
        var rejected = false
        try {
            PiMirror.stageFromStream(
                input = ByteArrayInputStream(zipBytes),
                mirrorBaseDir = base,
                fingerprint = "v1:testfp",
                currentUid = 2000,
                limits = limits,
            )
        } catch (_: PiMirrorSecurityException) {
            rejected = true
        }
        assertTrue("Expected PiMirrorSecurityException for $label", rejected)
        assertTrue(
            "失败后不得残留 staging 目录 ($label)",
            base.listFiles().orEmpty().none { it.name.startsWith("pi.staging.") },
        )
    }
}
