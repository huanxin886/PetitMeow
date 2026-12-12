package com.aliothmoon.maafw.remote.internal

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File
import java.nio.file.Files

class PathDiagnosisTest {

    @Test
    fun mountOf_picksDeepestCoveringMount() {
        // App 命名空间里 Android/data 是单独 bind 进来的，/data/local/tmp 落在 /data
        val mountInfo = listOf(
            "2388 28 0:67 / /storage/emulated rw,nosuid master:44 - fuse /dev/fuse rw",
            "8563 8474 0:66 /0/Android/data /storage/emulated/0/Android/data rw master:43 - sdcardfs /data/media rw,gid=1015",
            "30 1 253:5 / /data rw,nosuid - f2fs /dev/block/dm-5 rw",
            "1 0 253:0 / / ro - ext4 /dev/root ro",
        )
        assertEquals(
            "/storage/emulated/0/Android/data sdcardfs",
            PathDiagnosis.mountOf("/storage/emulated/0/Android/data/pkg/files/pi", mountInfo),
        )
        assertEquals("/data f2fs", PathDiagnosis.mountOf("/data/local/tmp/maafw-agent", mountInfo))
        // 前缀相同但不是子路径，不能算进去
        assertEquals("/ ext4", PathDiagnosis.mountOf("/database", mountInfo))
        assertEquals("?", PathDiagnosis.mountOf("/x", emptyList()))
    }

    @Test
    fun diagnoseSetup_piRootEacces_reportsPiRootUnavailableWithErrnoAndRedactedIdentity() {
        val probe = FakeFsProbe(
            identity = PathDiagnosis.ProcessIdentity(
                uidRole = "shell",
                gidRole = "shell",
                userSpace = "primary",
                processSide = "remote",
            ),
            mountInfo = listOf(
                "8563 8474 0:66 /0/Android/data /storage/emulated/0/Android/data rw master:43 - sdcardfs /data/media rw",
            ),
            stats = mapOf(
                "/storage/emulated/0/Android/data/io.github.huanxin886.petitmeow.next/files/pi" to
                    PathDiagnosis.FsStatResult.Error(errno = 13, errnoName = "EACCES", detail = "Permission denied"),
                "/storage/emulated/0/Android/data/io.github.huanxin886.petitmeow.next/files" to
                    PathDiagnosis.FsStatResult.Error(errno = 13, errnoName = "EACCES", detail = "Permission denied"),
                "/storage/emulated/0/Android/data" to
                    PathDiagnosis.FsStatResult.Ok(
                        isDirectory = true,
                        isRegularFile = false,
                        isSymlink = false,
                        modeOctal = "0771",
                        ownerRole = "system",
                        groupRole = "storage_group",
                    ),
            ),
        )

        val report = PathDiagnosis.diagnoseSetup(
            piRoot = "/storage/emulated/0/Android/data/io.github.huanxin886.petitmeow.next/files/pi",
            logDir = "/storage/emulated/0/Android/data/io.github.huanxin886.petitmeow.next/files/log",
            side = "remote",
            probe = probe,
        )

        assertFalse(report.piReady)
        assertFalse(report.entryReadable)
        assertFalse(report.logDirDegraded)
        assertNotNull(report.setupAttemptSeq)
        assertTrue((report.setupAttemptSeq ?: 0L) > 0L)
        assertEquals("FAILED", report.outcome)
        assertEquals(PathDiagnosis.ERROR_PI_ROOT_UNAVAILABLE, report.errorCode)
        assertEquals(13, report.piRootProbe.errno)
        assertEquals("EACCES", report.piRootProbe.errnoName)
        assertEquals("external_app_data", report.piRootProbe.pathCategory)
        assertEquals("sdcardfs", report.piRootProbe.mountFsType)
        assertEquals("0771", report.piRootProbe.nearestVisibleAncestorMode)
        assertEquals("system", report.piRootProbe.nearestVisibleAncestorOwnerRole)
        assertEquals(3, report.piRootProbe.nearestVisibleAncestorDepthUp)
        assertNull(report.entryProbe)

        // 连续调用即便传空路径也必须递增 setupAttemptSeq，防止主进程读到上一轮陈旧诊断
        val emptyNext = PathDiagnosis.diagnoseSetup(piRoot = "", logDir = null, side = "remote", probe = probe)
        assertFalse(emptyNext.piReady)
        assertEquals(PathDiagnosis.ERROR_PI_ROOT_UNAVAILABLE, emptyNext.errorCode)
        assertTrue((emptyNext.setupAttemptSeq ?: 0L) > (report.setupAttemptSeq ?: 0L))

        val json = report.toJson()
        // 脱敏校验：不得出现原始玩家/应用数字 UID 或未经脱敏的包名/敏感字段
        assertFalse(json.contains("10287"))
        val roundTrip = PathDiagnosis.parseSetupDiagnosis(json)
        assertEquals(report.errorCode, roundTrip.errorCode)
        assertEquals(report.setupAttemptSeq, roundTrip.setupAttemptSeq)
        assertEquals(report.piRootProbe.errnoName, roundTrip.piRootProbe.errnoName)
    }

    @Test
    fun diagnoseSetup_piEntryUnreadable_distinguishesFromPiRootUnavailable() {
        val piRoot = "/storage/emulated/0/Android/data/pkg/files/pi"
        val entry = "$piRoot/interface.json"
        val logDir = "/storage/emulated/0/Android/data/pkg/files/log"
        val probe = FakeFsProbe(
            identity = PathDiagnosis.ProcessIdentity("shell", "shell", "primary", "remote"),
            stats = mapOf(
                piRoot to PathDiagnosis.FsStatResult.Ok(true, false, false, "0755", "app", "storage_group"),
                entry to PathDiagnosis.FsStatResult.Ok(false, true, false, "0600", "app", "app"),
            ),
            dirListable = mapOf(piRoot to PathDiagnosis.FsAccessResult.Allowed),
            fileReadable = mapOf(entry to PathDiagnosis.FsAccessResult.Denied(13, "EACCES", "open failed")),
        )

        val report = PathDiagnosis.diagnoseSetup(piRoot = piRoot, logDir = logDir, side = "remote", probe = probe)

        assertFalse(report.piReady)
        assertFalse(report.entryReadable)
        assertEquals("FAILED", report.outcome)
        assertEquals(PathDiagnosis.ERROR_PI_ENTRY_UNREADABLE, report.errorCode)
        assertTrue(report.piRootProbe.isDirectory)
        assertNotNull(report.entryProbe)
        assertEquals(false, report.entryProbe?.readable)
        assertEquals("EACCES", report.entryProbe?.accessErrnoName)
    }

    @Test
    fun diagnoseSetup_onlyLogDirUnwritable_degradesWithoutFailingPiInit() {
        val piRoot = "/storage/emulated/0/Android/data/pkg/files/pi"
        val entry = "$piRoot/interface.json"
        val logDir = "/storage/emulated/0/Android/data/pkg/files/log"
        val piDebugDir = "$piRoot/debug"
        val probe = FakeFsProbe(
            identity = PathDiagnosis.ProcessIdentity("shell", "shell", "primary", "remote"),
            stats = mapOf(
                piRoot to PathDiagnosis.FsStatResult.Ok(true, false, false, "0755", "app", "storage_group"),
                entry to PathDiagnosis.FsStatResult.Ok(false, true, false, "0644", "app", "storage_group"),
                logDir to PathDiagnosis.FsStatResult.Ok(true, false, false, "0555", "app", "storage_group"),
                piDebugDir to PathDiagnosis.FsStatResult.Ok(true, false, false, "0755", "app", "storage_group"),
            ),
            dirListable = mapOf(piRoot to PathDiagnosis.FsAccessResult.Allowed),
            fileReadable = mapOf(entry to PathDiagnosis.FsAccessResult.Allowed),
            dirWritable = mapOf(
                logDir to PathDiagnosis.FsAccessResult.Denied(30, "EROFS", "Read-only file system"),
                piDebugDir to PathDiagnosis.FsAccessResult.Allowed,
            ),
        )

        val report = PathDiagnosis.diagnoseSetup(piRoot = piRoot, logDir = logDir, side = "remote", probe = probe)

        // 核心不变量：仅日志目录不可写时绝不能误报 PI 初始化失败
        assertTrue(report.piReady)
        assertTrue(report.entryReadable)
        assertFalse(report.logDirWritable)
        assertTrue(report.piDebugDirWritable)
        assertTrue(report.logDirDegraded)
        assertEquals("DEGRADED", report.outcome)
        assertEquals(PathDiagnosis.ERROR_LOG_DIR_UNWRITABLE, report.errorCode)
        assertEquals("EROFS", report.logDirProbe?.accessErrnoName)

        // 仅 piRoot/debug 不可写而 logDir 可写时，同样只降级、绝不误报 PI 初始化失败
        val debugOnlyUnwritableProbe = FakeFsProbe(
            identity = PathDiagnosis.ProcessIdentity("shell", "shell", "primary", "remote"),
            stats = mapOf(
                piRoot to PathDiagnosis.FsStatResult.Ok(true, false, false, "0755", "app", "storage_group"),
                entry to PathDiagnosis.FsStatResult.Ok(false, true, false, "0644", "app", "storage_group"),
                logDir to PathDiagnosis.FsStatResult.Ok(true, false, false, "0755", "app", "storage_group"),
                piDebugDir to PathDiagnosis.FsStatResult.Ok(true, false, false, "0700", "root", "root"),
            ),
            dirListable = mapOf(piRoot to PathDiagnosis.FsAccessResult.Allowed),
            fileReadable = mapOf(entry to PathDiagnosis.FsAccessResult.Allowed),
            dirWritable = mapOf(
                logDir to PathDiagnosis.FsAccessResult.Allowed,
                piDebugDir to PathDiagnosis.FsAccessResult.Denied(13, "EACCES", "Permission denied"),
            ),
        )
        val debugDegraded = PathDiagnosis.diagnoseSetup(piRoot = piRoot, logDir = logDir, side = "remote", probe = debugOnlyUnwritableProbe)
        assertTrue(debugDegraded.piReady)
        assertTrue(debugDegraded.entryReadable)
        assertTrue(debugDegraded.logDirWritable)
        assertFalse(debugDegraded.piDebugDirWritable)
        assertTrue(debugDegraded.logDirDegraded)
        assertEquals("PI_DEBUG_DIR_UNWRITABLE", debugDegraded.degradedReason)
        assertEquals("DEGRADED", debugDegraded.outcome)
        assertEquals(PathDiagnosis.ERROR_LOG_DIR_UNWRITABLE, debugDegraded.errorCode)
        // 明确区分文件属主角色(root)与特权进程角色(shell)
        assertEquals("root", debugDegraded.piDebugDirProbe?.ownerRole)
        assertEquals("shell", debugDegraded.identity.uidRole)
    }

    @Test
    fun diagnoseSetup_realFilesystem_coversRegularFileAsPiRoot_missingEntry_andUnwritableLogDir() {
        val tempRoot = Files.createTempDirectory("pi-diag-test").toFile()
        try {
            // 1. 同名普通文件当 PI 根目录 -> PI_ROOT_UNAVAILABLE (ENOTDIR)
            val fileAsRoot = File(tempRoot, "not_a_dir").apply { writeText("x") }
            val notDirReport = PathDiagnosis.diagnoseSetup(
                piRoot = fileAsRoot.absolutePath,
                logDir = File(tempRoot, "log").absolutePath,
                side = "app",
            )
            assertFalse(notDirReport.piReady)
            assertEquals(PathDiagnosis.ERROR_PI_ROOT_UNAVAILABLE, notDirReport.errorCode)
            assertEquals("ENOTDIR", notDirReport.piRootProbe.errnoName)

            // 2. PI 目录存在但缺失 interface.json -> PI_ENTRY_UNREADABLE
            val piDir = File(tempRoot, "pi").apply { mkdirs() }
            val missingEntryReport = PathDiagnosis.diagnoseSetup(
                piRoot = piDir.absolutePath,
                logDir = File(tempRoot, "log").absolutePath,
                side = "app",
            )
            assertFalse(missingEntryReport.piReady)
            assertEquals(PathDiagnosis.ERROR_PI_ENTRY_UNREADABLE, missingEntryReport.errorCode)

            // 3. PI 目录与 interface.json 完好，但 logDir 指向普通文件不可写 -> 降级且 piReady=true
            File(piDir, "interface.json").writeText("""{"interface_version":2}""")
            val blockedLogDir = File(tempRoot, "blocked_log_file").apply { writeText("occupied") }
            val degradedReport = PathDiagnosis.diagnoseSetup(
                piRoot = piDir.absolutePath,
                logDir = blockedLogDir.absolutePath,
                side = "app",
            )
            assertTrue(degradedReport.piReady)
            assertTrue(degradedReport.entryReadable)
            assertFalse(degradedReport.logDirWritable)
            assertTrue(degradedReport.logDirDegraded)
            assertEquals("DEGRADED", degradedReport.outcome)
            assertEquals(PathDiagnosis.ERROR_LOG_DIR_UNWRITABLE, degradedReport.errorCode)
        } finally {
            tempRoot.deleteRecursively()
        }
    }

    @Test
    fun compare_blackSharkFixture_detectsRemoteOnlyPiUnavailable_andHandlesLegacyRemote() {
        val appOk = PathDiagnosis.SetupDiagnosisReport(
            side = "app",
            outcome = "SUCCEEDED",
            errorCode = null,
            piReady = true,
            entryReadable = true,
            logDirWritable = true,
            piDebugDirWritable = true,
            logDirDegraded = false,
            identity = PathDiagnosis.ProcessIdentity("app", "app", "primary", "app"),
            piRootProbe = PathDiagnosis.PathProbeResult(
                targetRole = "pi_root",
                pathCategory = "external_app_data",
                targetExists = true,
                isDirectory = true,
                isRegularFile = false,
                isSymlink = false,
                statOk = true,
                ownerRole = "app",
                groupRole = "storage_group",
            ),
        )
        val remoteDenied = PathDiagnosis.SetupDiagnosisReport(
            side = "remote",
            outcome = "FAILED",
            errorCode = PathDiagnosis.ERROR_PI_ROOT_UNAVAILABLE,
            piReady = false,
            entryReadable = false,
            logDirWritable = false,
            piDebugDirWritable = false,
            logDirDegraded = false,
            identity = PathDiagnosis.ProcessIdentity("shell", "shell", "primary", "remote"),
            piRootProbe = PathDiagnosis.PathProbeResult(
                targetRole = "pi_root",
                pathCategory = "external_app_data",
                targetExists = false,
                isDirectory = false,
                isRegularFile = false,
                isSymlink = false,
                statOk = false,
                errno = 13,
                errnoName = "EACCES",
                ownerRole = "unknown",
                groupRole = "unknown",
            ),
        )

        val comparison = PathDiagnosis.compare(appOk, remoteDenied)
        assertEquals("REMOTE_ONLY_PI_UNAVAILABLE", comparison.divergence)
        val evidence = comparison.summaryEvidence()
        assertEquals("EACCES", evidence["remotePiErrno"])
        assertEquals("true", evidence["appPiReady"])
        assertEquals("false", evidence["remotePiReady"])

        // 旧特权进程未实现 getLastSetupDiagnosis 返回空串 -> 安全降级，缺失 errno 必须为 null 不写 0
        val legacy = PathDiagnosis.parseSetupDiagnosis("")
        assertEquals("LEGACY_REMOTE_NO_DIAGNOSIS", legacy.unknownReason)
        assertNull(legacy.piRootProbe.errno)
    }

    private class FakeFsProbe(
        private val identity: PathDiagnosis.ProcessIdentity,
        private val mountInfo: List<String> = emptyList(),
        private val stats: Map<String, PathDiagnosis.FsStatResult> = emptyMap(),
        private val dirListable: Map<String, PathDiagnosis.FsAccessResult> = emptyMap(),
        private val fileReadable: Map<String, PathDiagnosis.FsAccessResult> = emptyMap(),
        private val dirWritable: Map<String, PathDiagnosis.FsAccessResult> = emptyMap(),
    ) : PathDiagnosis.FsProbe {
        override fun processIdentity(side: String): PathDiagnosis.ProcessIdentity = identity.copy(processSide = side)
        override fun readMountInfo(): List<String> = mountInfo
        override fun stat(path: String): PathDiagnosis.FsStatResult =
            stats[path] ?: PathDiagnosis.FsStatResult.Error(2, "ENOENT", "No such file or directory")

        override fun canListDir(path: String): PathDiagnosis.FsAccessResult =
            dirListable[path] ?: PathDiagnosis.FsAccessResult.Denied(13, "EACCES", "Cannot list")

        override fun canReadFile(path: String): PathDiagnosis.FsAccessResult =
            fileReadable[path] ?: PathDiagnosis.FsAccessResult.Denied(2, "ENOENT", "Cannot read")

        override fun ensureAndTestWritable(path: String): PathDiagnosis.FsAccessResult =
            dirWritable[path] ?: PathDiagnosis.FsAccessResult.Denied(13, "EACCES", "Cannot write")
    }
}
