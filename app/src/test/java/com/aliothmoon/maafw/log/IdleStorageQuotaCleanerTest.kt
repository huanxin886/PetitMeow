package com.aliothmoon.maafw.log

import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.io.File
import java.nio.file.Files
import java.util.concurrent.atomic.AtomicInteger
import kotlin.io.path.createTempDirectory

class IdleStorageQuotaCleanerTest {

    private lateinit var root: File
    private val now = 1_800_000_000_000L
    private val minute = 60_000L
    private val day = 24L * 60L * 60L * 1_000L

    @Before
    fun setUp() {
        root = createTempDirectory("idle-quota-cleaner").toFile()
    }

    @After
    fun tearDown() {
        root.deleteRecursively()
    }

    private fun writeSizedFile(
        relativePath: String,
        sizeBytes: Int = 128,
        ageMs: Long = 10 * minute,
    ): File = File(root, relativePath).apply {
        parentFile?.mkdirs()
        writeBytes(ByteArray(sizeBytes) { 0x2A })
        setLastModified(now - ageMs)
    }

    @Test
    fun `aborts immediately when busy at entry and when turning busy mid-cleanup`() {
        val onError = File(root, "log/on_error")
        val f1 = writeSizedFile("log/on_error/a.png", ageMs = 10 * day)
        val f2 = writeSizedFile("log/on_error/b.png", ageMs = 9 * day)
        val f3 = writeSizedFile("log/on_error/c.png", ageMs = 8 * day)

        // 入口即忙 -> 立即中止、零删除
        val entryBusy = IdleStorageQuotaCleaner.cleanupDirectory(
            dir = onError,
            policy = IdleStorageQuotaCleaner.ON_ERROR_POLICY,
            isIdle = { false },
            nowMs = now,
        )
        assertTrue(entryBusy.abortedBecauseBusy)
        assertEquals(0, entryBusy.deletedFiles)
        assertTrue(f1.exists() && f2.exists() && f3.exists())

        // 允许进入扫描并删除第 1 个超龄文件，随后在第 2 次删前切忙 -> 立即中止
        val remainingIdleChecks = AtomicInteger(0)
        // 先跑一遍探测需要几次 check 才能进入删除阶段：直接用“已删 >= 1 个即变忙”
        val midBusy = IdleStorageQuotaCleaner.cleanupDirectory(
            dir = onError,
            policy = IdleStorageQuotaCleaner.ON_ERROR_POLICY,
            isIdle = {
                val deletedSoFar = listOf(f1, f2, f3).count { !it.exists() }
                remainingIdleChecks.incrementAndGet()
                deletedSoFar < 1
            },
            nowMs = now,
        )
        assertTrue(midBusy.abortedBecauseBusy)
        assertEquals(1, midBusy.deletedFiles)
        assertEquals(2, listOf(f1, f2, f3).count { it.exists() })
        assertTrue(remainingIdleChecks.get() >= 2)
    }

    @Test
    fun `protects files younger than 60s and non-positive mtime while counting them toward quota`() {
        val onError = File(root, "log/on_error")
        val fresh1 = writeSizedFile("log/on_error/fresh1.png", sizeBytes = 100, ageMs = 10_000L)
        val fresh2 = writeSizedFile("log/on_error/fresh2.png", sizeBytes = 100, ageMs = 59_999L)
        val zeroMtime = writeSizedFile("log/on_error/zero_mtime.png", sizeBytes = 100, ageMs = 10 * day).apply {
            setLastModified(0L)
        }
        val old1 = writeSizedFile("log/on_error/old1.png", sizeBytes = 100, ageMs = 5 * minute)
        val old2 = writeSizedFile("log/on_error/old2.png", sizeBytes = 100, ageMs = 3 * minute)
        val old3 = writeSizedFile("log/on_error/old3.png", sizeBytes = 100, ageMs = 2 * minute)
        val boundary60s = writeSizedFile("log/on_error/exact60s.png", sizeBytes = 100, ageMs = 60_000L)

        // maxFiles = 4：3 个受保护文件（fresh1/fresh2/zeroMtime）计入总占用，故 4 个可删旧文件中仅保留最新 1 个（exact60s）
        val policy = IdleStorageQuotaCleaner.QuotaPolicy(
            maxAgeMs = 7 * day,
            maxFiles = 4,
            maxTotalBytes = 1024 * 1024,
            minFileAgeMs = 60_000L,
            allowedExtensions = IdleStorageQuotaCleaner.IMAGE_EXTENSIONS,
        )
        val summary = IdleStorageQuotaCleaner.cleanupDirectory(
            dir = onError,
            policy = policy,
            isIdle = { true },
            nowMs = now,
        )

        assertFalse(summary.abortedBecauseBusy)
        assertEquals(3, summary.skippedProtectedFiles)
        assertEquals(3, summary.deletedFiles)
        assertEquals(300L, summary.freedBytes)
        assertTrue(fresh1.exists())
        assertTrue(fresh2.exists())
        assertTrue(zeroMtime.exists())
        assertTrue(boundary60s.exists())
        assertFalse(old1.exists())
        assertFalse(old2.exists())
        assertFalse(old3.exists())
    }

    @Test
    fun `rejects non-whitelisted leaf dirs and all forbidden user data path segments`() {
        val forbiddenSegments = listOf(
            "overrides",
            "fishing_screenshots",
            "cooking_screenshots",
            "radiant",
            "account_stats",
            "fishing_stats",
            "harvest_stats",
            "blueprints",
            "custom_sequences",
            "datastore",
            "storage_meta",
        )

        for (segment in forbiddenSegments) {
            // 即使末级目录名伪装成白名单 on_error / inspect，只要路径中出现受保护段也必须硬拒绝
            val disguised = File(root, "$segment/on_error")
            val precious = writeSizedFile("$segment/on_error/keep.png", ageMs = 30 * day)

            val res = IdleStorageQuotaCleaner.cleanupDirectory(
                dir = disguised,
                policy = IdleStorageQuotaCleaner.ON_ERROR_POLICY,
                isIdle = { true },
                nowMs = now,
            )
            assertEquals("Forbidden segment '$segment' must be rejected", 1, res.skippedUnsafeDirs)
            assertEquals(0, res.deletedFiles)
            assertTrue("File under '$segment' must remain intact", precious.exists())
        }

        // 非白名单叶目录名必须拒绝
        val arbitraryDir = File(root, "log/custom_shots")
        val arbitraryFile = writeSizedFile("log/custom_shots/old.png", ageMs = 30 * day)
        val arbitraryRes = IdleStorageQuotaCleaner.cleanupDirectory(
            dir = arbitraryDir,
            policy = IdleStorageQuotaCleaner.ON_ERROR_POLICY,
            isIdle = { true },
            nowMs = now,
        )
        assertEquals(1, arbitraryRes.skippedUnsafeDirs)
        assertEquals(0, arbitraryRes.deletedFiles)
        assertTrue(arbitraryFile.exists())

        // inspect 下的嵌套 overrides 子目录文件同样受保护
        val inspectDir = File(root, "debug/inspect")
        val nestedOverride = writeSizedFile("debug/inspect/overrides/keep.png", ageMs = 30 * day)
        val staleInspect = writeSizedFile("debug/inspect/sub/old.bmp", ageMs = 30 * day)
        val inspectRes = IdleStorageQuotaCleaner.cleanupDirectory(
            dir = inspectDir,
            policy = IdleStorageQuotaCleaner.INSPECT_POLICY,
            isIdle = { true },
            nowMs = now,
            maxDepth = 2,
        )
        assertEquals(1, inspectRes.deletedFiles)
        assertFalse(staleInspect.exists())
        assertTrue("Nested overrides file inside inspect must never be deleted", nestedOverride.exists())
    }

    @Test
    fun `never creates missing directories and never deletes subdirectories`() {
        val missingLogDir = File(root, "missing_log")
        val missingDebugDir = File(root, "missing_debug")
        val missingPiRoot = File(root, "missing_pi")

        val emptySummary = IdleStorageQuotaCleaner.cleanupAll(
            logDir = missingLogDir,
            debugDir = missingDebugDir,
            piRoot = missingPiRoot,
            isIdle = { true },
            nowMs = now,
        )
        assertEquals(0, emptySummary.deletedFiles)
        assertFalse(missingLogDir.exists())
        assertFalse(missingDebugDir.exists())
        assertFalse(missingPiRoot.exists())

        // on_error 下存在子目录时：maxDepth=1 不删子目录、也不触碰子目录内文件
        val onErrorSub = File(root, "log/on_error/sub_keep").apply { mkdirs() }
        val nestedInOnError = writeSizedFile("log/on_error/sub_keep/old.png", ageMs = 30 * day)
        val nonImageInOnError = writeSizedFile("log/on_error/note.txt", ageMs = 30 * day)
        val staleOnError = writeSizedFile("log/on_error/stale.webp", ageMs = 30 * day)

        // debug/inspect 下存在子目录：maxDepth=2 只删子目录内旧文件，保留空子目录本身
        val inspectSub = File(root, "debug/inspect/batch_1").apply { mkdirs() }
        val staleInspectImg = writeSizedFile("debug/inspect/batch_1/frame.bmp", ageMs = 30 * day)
        val staleInspectJson = writeSizedFile("debug/inspect/batch_1/frame.json", ageMs = 30 * day)

        val summary = IdleStorageQuotaCleaner.cleanupAll(
            logDir = File(root, "log"),
            debugDir = File(root, "debug"),
            piRoot = null,
            isIdle = { true },
            nowMs = now,
        )

        assertEquals(3, summary.deletedFiles)
        assertFalse(staleOnError.exists())
        assertFalse(staleInspectImg.exists())
        assertFalse(staleInspectJson.exists())
        assertTrue("Directory itself must never be deleted (#631)", onErrorSub.isDirectory)
        assertTrue("on_error maxDepth=1 must not recurse into subdirectories", nestedInOnError.exists())
        assertTrue("Non-image file in on_error must not be touched", nonImageInOnError.exists())
        assertTrue("Inspect subdirectory must remain even after all files inside are deleted", inspectSub.isDirectory)
    }

    @Test
    fun `rejects symlinks via symlink checker and real OS symlinks when supported`() {
        val onError = File(root, "log/on_error")
        val targetOutside = writeSizedFile("outside/precious.png", ageMs = 30 * day)
        val fakeLink = writeSizedFile("log/on_error/link.png", ageMs = 30 * day)
        val realStale = writeSizedFile("log/on_error/normal.png", ageMs = 30 * day)

        // 1) 目录自身被识别为 symlink -> 整体拒绝
        val dirLinkRes = IdleStorageQuotaCleaner.cleanupDirectory(
            dir = onError,
            policy = IdleStorageQuotaCleaner.ON_ERROR_POLICY,
            isIdle = { true },
            nowMs = now,
            isSymlinkCheck = { it == onError },
        )
        assertEquals(1, dirLinkRes.skippedSymlinks)
        assertEquals(1, dirLinkRes.skippedUnsafeDirs)
        assertEquals(0, dirLinkRes.deletedFiles)
        assertTrue(fakeLink.exists() && realStale.exists())

        // 2) 文件条目被识别为 symlink -> 仅跳过该条目，正常清理其他旧文件
        val fileLinkRes = IdleStorageQuotaCleaner.cleanupDirectory(
            dir = onError,
            policy = IdleStorageQuotaCleaner.ON_ERROR_POLICY,
            isIdle = { true },
            nowMs = now,
            isSymlinkCheck = { it == fakeLink },
        )
        assertEquals(1, fileLinkRes.skippedSymlinks)
        assertEquals(1, fileLinkRes.deletedFiles)
        assertTrue(fakeLink.exists())
        assertFalse(realStale.exists())
        assertTrue(targetOutside.exists())

        // 3) 若当前环境允许创建真实 OS symlink，额外验证默认 Files.isSymbolicLink 防护
        val osLink = File(onError, "os_symlink.png")
        val created = runCatching {
            Files.createSymbolicLink(osLink.toPath(), targetOutside.toPath())
            true
        }.getOrDefault(false)
        if (created) {
            val osLinkRes = IdleStorageQuotaCleaner.cleanupDirectory(
                dir = onError,
                policy = IdleStorageQuotaCleaner.ON_ERROR_POLICY,
                isIdle = { true },
                nowMs = now,
            )
            assertTrue(osLinkRes.skippedSymlinks >= 1)
            assertTrue(Files.isSymbolicLink(osLink.toPath()))
            assertTrue(targetOutside.exists())
        }
    }

    @Test
    fun `enforces 32 MiB byte quota and cleans all three controlled directories`() {
        // 构造 3 个目录各自的超额文件
        for (i in 1..33) {
            writeSizedFile("log/on_error/err_%02d.png".format(i), sizeBytes = 64, ageMs = (40 - i) * minute)
        }
        for (i in 1..62) {
            val ext = if (i % 2 == 0) "json" else "bmp"
            writeSizedFile("debug/inspect/item_%02d.%s".format(i, ext), sizeBytes = 64, ageMs = (70 - i) * minute)
        }
        // piRoot/debug/inspect 仅 4 个文件但用小字节上限单独测试总字节裁剪，这里塞 2 个超龄文件
        writeSizedFile("pi/debug/inspect/old_pi.webp", sizeBytes = 128, ageMs = 8 * day)
        writeSizedFile("pi/debug/inspect/fresh_pi.webp", sizeBytes = 128, ageMs = 2 * minute)

        val summary = IdleStorageQuotaCleaner.cleanupAll(
            logDir = File(root, "log"),
            debugDir = File(root, "debug"),
            piRoot = File(root, "pi"),
            isIdle = { true },
            nowMs = now,
        )

        // on_error 删 3 (33->30), debug/inspect 删 2 (62->60), pi/debug/inspect 删 1 (超 7 天)
        assertEquals(6, summary.deletedFiles)
        assertEquals(30, File(root, "log/on_error").listFiles()!!.size)
        assertEquals(60, File(root, "debug/inspect").listFiles()!!.size)
        assertTrue(File(root, "pi/debug/inspect/fresh_pi.webp").exists())
        assertFalse(File(root, "pi/debug/inspect/old_pi.webp").exists())

        // 专项验证 maxTotalBytes 字节配额淘汰最旧文件
        val byteDir = File(root, "byte_test/on_error")
        val b1 = writeSizedFile("byte_test/on_error/1.png", sizeBytes = 600, ageMs = 5 * minute)
        val b2 = writeSizedFile("byte_test/on_error/2.png", sizeBytes = 600, ageMs = 4 * minute)
        val b3 = writeSizedFile("byte_test/on_error/3.png", sizeBytes = 600, ageMs = 3 * minute)
        val byteRes = IdleStorageQuotaCleaner.cleanupDirectory(
            dir = byteDir,
            policy = IdleStorageQuotaCleaner.QuotaPolicy(
                maxAgeMs = 7 * day,
                maxFiles = 30,
                maxTotalBytes = 1_200L,
                minFileAgeMs = 60_000L,
                allowedExtensions = IdleStorageQuotaCleaner.IMAGE_EXTENSIONS,
            ),
            isIdle = { true },
            nowMs = now,
        )
        assertEquals(1, byteRes.deletedFiles)
        assertEquals(600L, byteRes.freedBytes)
        assertFalse(b1.exists())
        assertTrue(b2.exists() && b3.exists())
    }

    @Test
    fun `CrashHandler pruneOld retains newest maxFiles across mixed crash and anr traces`() {
        val crashDir = File(root, "log/crash").apply { mkdirs() }
        val keepSub = File(crashDir, "nested").apply { mkdirs() }
        for (i in 1..6) {
            File(crashDir, "crash_20261226_1200%02d.txt".format(i)).apply {
                writeText("crash $i")
                setLastModified(now - (20 - i) * minute)
            }
        }
        for (i in 7..13) {
            File(crashDir, "anr_20261226_1200%02d_%d.txt".format(i, 1000 + i)).apply {
                writeText("anr $i")
                setLastModified(now - (20 - i) * minute)
            }
        }

        val deleted = CrashHandler.pruneOld(crashDir, maxFiles = CrashHandler.MAX_FILES)
        assertEquals(3, deleted)
        val remaining = crashDir.listFiles()!!.filter { it.isFile }.map { it.name }.sorted()
        assertEquals(10, remaining.size)
        assertFalse("crash_20261226_120001.txt" in remaining)
        assertFalse("crash_20261226_120002.txt" in remaining)
        assertFalse("crash_20261226_120003.txt" in remaining)
        assertTrue("crash_20261226_120004.txt" in remaining)
        assertTrue("anr_20261226_120013_1013.txt" in remaining)
        assertTrue("Subdirectory inside crash dir must not be deleted", keepSub.isDirectory)
    }
}
