package com.aliothmoon.maafw.remote.internal

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** 验证 -b crash 采集参数与 F DEBUG / crash_dump64 tombstone 有界窗口过滤，避免漏抓回溯或泄露异进程崩溃 */
class SystemLogDumpTest {

    private val prefix = "com.aliothmoon.maafw:"

    private fun filter(
        vararg lines: String,
        pid: Int = 12345,
        processPrefix: String = prefix,
        until: Long = 2_000_000_000_000L,
        max: Int = 300,
        maxDebugWindow: Int = 80,
    ) = SystemLogFilter.filter(
        lines = lines.asSequence(),
        pid = pid,
        processPrefix = processPrefix,
        untilMs = until,
        maxLines = max,
        maxDebugWindowLines = maxDebugWindow,
    )

    @Test
    fun logcatCommandIncludesCrashBufferAlongsideDefaultAndEvents() {
        val cmd = SystemLogDump.buildLogcatCommand(1_791_325_260_042L)
        assertEquals(
            listOf("logcat", "-d", "-b", "default", "-b", "events", "-b", "crash", "-v", "epoch", "-t", "1791325260.042"),
            cmd,
        )
    }

    @Test
    fun preservesTargetTombstoneSignalRegistersAndBacktraceMatchedByPid() {
        val result = filter(
            "--------- beginning of crash",
            "1791325260.400 28901 28901 F DEBUG   : *** *** *** *** *** *** *** *** *** *** *** *** *** *** *** ***",
            "1791325260.400 28901 28901 F DEBUG   : Build fingerprint: 'vendor/model/device:15/AP3A/1:user/release-keys'",
            "1791325260.400 28901 28901 F DEBUG   : ABI: 'arm64'",
            "1791325260.400 28901 28901 F DEBUG   : pid: 12345, tid: 12399, name: HwBinder:12345_  >>> /system/bin/app_process64 <<<",
            "1791325260.400 28901 28901 F DEBUG   : signal 11 (SIGSEGV), code 2 (SEGV_ACCERR), fault addr 0x0000007a12345678",
            "1791325260.400 28901 28901 F DEBUG   : Abort message: 'unmapped nnapi code page'",
            "1791325260.400 28901 28901 F DEBUG   :     x0  0000007a12345678  x1  0000000000000000",
            "1791325260.400 28901 28901 F DEBUG   : backtrace:",
            "1791325260.400 28901 28901 F DEBUG   :       #00 pc 0000000000012340  <anonymous:7a12333000>",
            "1791325260.400 28901 28901 F DEBUG   :       #01 pc 000000000008abcd  /system/lib64/libhidlbase.so",
        )

        assertEquals(7, result.kept.size)
        assertTrue(result.kept.any { "signal 11 (SIGSEGV)" in it })
        assertTrue(result.kept.any { "Abort message:" in it })
        assertTrue(result.kept.any { "F DEBUG   : backtrace:" in it })
        assertTrue(result.kept.any { "#00 pc 0000000000012340" in it })
        assertTrue(result.kept.any { "#01 pc 000000000008abcd" in it })
        assertFalse(result.kept.any { "Build fingerprint:" in it })
    }

    @Test
    fun filtersOutUnrelatedProcessTombstoneCompletely() {
        val result = filter(
            "1791325260.400 29002 29002 F DEBUG   : *** *** *** *** *** *** *** *** *** *** *** *** *** *** *** ***",
            "1791325260.400 29002 29002 F DEBUG   : Cmdline: com.example.unrelated",
            "1791325260.400 29002 29002 F DEBUG   : pid: 99999, tid: 99999, name: main  >>> com.example.unrelated <<<",
            "1791325260.400 29002 29002 F DEBUG   : signal 6 (SIGABRT), code -1 (SI_QUEUE)",
            "1791325260.400 29002 29002 F DEBUG   : backtrace:",
            "1791325260.400 29002 29002 F DEBUG   :       #00 pc 0000000000099999  /data/app/com.example.unrelated/libfoo.so",
        )

        assertTrue(result.kept.isEmpty())
    }

    @Test
    fun stopsWindowAtNextTombstoneBoundaryWithoutLeakingOtherProcess() {
        val result = filter(
            "1791325260.400 28901 28901 F DEBUG   : pid: 12345, tid: 12399, name: HwBinder:12345_  >>> com.aliothmoon.maafw:shizuku_service <<<",
            "1791325260.400 28901 28901 F DEBUG   : signal 11 (SIGSEGV), code 2 (SEGV_ACCERR)",
            "1791325260.400 28901 28901 F DEBUG   : backtrace:",
            "1791325260.400 28901 28901 F DEBUG   :       #00 pc 0000000000012340  <anonymous:7a12333000>",
            // 紧邻下一份异进程 tombstone（即使模拟同 dumper pid 也必须在 *** *** *** 处断开）
            "1791325260.500 28901 28901 F DEBUG   : *** *** *** *** *** *** *** *** *** *** *** *** *** *** *** ***",
            "1791325260.500 28901 28901 F DEBUG   : pid: 99999, tid: 99999, name: main  >>> com.example.other <<<",
            "1791325260.500 28901 28901 F DEBUG   : signal 6 (SIGABRT)",
            "1791325260.500 28901 28901 F DEBUG   : backtrace:",
            "1791325260.500 28901 28901 F DEBUG   :       #00 pc 0000000000099999  /data/app/com.example.other/lib.so",
        )

        assertEquals(4, result.kept.size)
        assertTrue(result.kept.any { "#00 pc 0000000000012340" in it })
        assertFalse(result.kept.any { "com.example.other" in it || "0000000000099999" in it })
    }

    @Test
    fun keepsWindowOpenAcrossInterleavedLogsAndStopsOnForeignPidHeader() {
        val result = filter(
            "1791325260.390 28901 28901 I crash_dump64: performing dump of process 12345 (target tid = 12399)",
            "1791325260.400 28901 28901 F DEBUG   : signal 11 (SIGSEGV), code 2 (SEGV_ACCERR)",
            "1791325260.400 28901 28901 F DEBUG   : backtrace:",
            "1791325260.400 28901 28901 F DEBUG   :       #00 pc 0000000000012340  <anonymous:7a12333000>",
            // 多缓冲合并时穿插的非 DEBUG kill 行、目标自身普通日志、以及异 dumper 的 DEBUG 行都不得中断当前续采窗口
            "1791325260.405  1000  1100 I lowmemorykiller: Kill 'com.example.other' (23456), uid 10200",
            "1791325260.406 12345 12360 W MaaCore: last log before exit",
            "1791325260.407 29002 29002 F DEBUG   :       #00 pc 0000000000099999  /data/app/com.example.other/lib.so",
            "1791325260.410 28901 28901 F DEBUG   :       #01 pc 000000000008abcd  /system/lib64/libhidlbase.so",
            // 同一 dumper 出现异进程 pid 头时必须关闭窗口并拒收后续帧
            "1791325260.420 28901 28901 F DEBUG   : pid: 99999, tid: 99999, name: main  >>> com.example.other <<<",
            "1791325260.420 28901 28901 F DEBUG   :       #02 pc 00000000000dead0  /should/not/be/kept.so",
        )

        assertEquals(6, result.kept.size)
        assertEquals(1, result.otherKills)
        assertTrue(result.kept.any { "W MaaCore: last log before exit" in it })
        assertTrue(result.kept.any { "#01 pc 000000000008abcd" in it })
        assertFalse(result.kept.any { "0000000000099999" in it || "should/not/be/kept" in it })
    }

    @Test
    fun rejectsForeignTombstoneWithReusedTidMatchingTargetPid() {
        val result = filter(
            "1791325260.400 29002 29002 F DEBUG   : *** *** *** *** *** *** *** *** *** *** *** *** *** *** *** ***",
            "1791325260.400 29002 29002 F DEBUG   : pid: 99999, tid: 12345, name: binder  >>> com.other <<<",
            "1791325260.400 29002 29002 F DEBUG   : signal 6 (SIGABRT), code -1 (SI_QUEUE)",
            "1791325260.400 29002 29002 F DEBUG   : backtrace:",
            "1791325260.400 29002 29002 F DEBUG   :       #00 pc 0000000000099999  /data/app/com.other/lib.so",
        )

        assertTrue(result.kept.isEmpty())
    }

    @Test
    fun rejectsForeignTombstoneWithCollidingUidMatchingTargetPid() {
        val result = filter(
            "1791325260.400 29002 29002 F DEBUG   : *** *** *** *** *** *** *** *** *** *** *** *** *** *** *** ***",
            "1791325260.400 29002 29002 F DEBUG   : pid: 99999, tid: 99999, name: main  >>> com.other <<<",
            "1791325260.400 29002 29002 F DEBUG   : uid: 12345",
            "1791325260.400 29002 29002 F DEBUG   : signal 11 (SIGSEGV), code 1 (SEGV_MAPERR)",
            "1791325260.400 29002 29002 F DEBUG   : backtrace:",
            "1791325260.400 29002 29002 F DEBUG   :       #00 pc 0000000000088888  /data/app/com.other/lib.so",
        )

        assertTrue(result.kept.isEmpty())
    }

    @Test
    fun capsDebugWindowLengthAndGuardsEmptyProcessPrefix() {
        val lines = mutableListOf(
            "1791325260.300  1500  1500 I ActivityManager: unrelated line",
            "1791325260.400 28901 28901 F DEBUG   : pid: 12345, tid: 12399, name: worker",
            "1791325260.400 28901 28901 F DEBUG   : backtrace:",
        )
        for (i in 0 until 10) {
            lines += "1791325260.400 28901 28901 F DEBUG   :       #${"%02d".format(i)} pc 000000000000100$i  /lib/frame$i.so"
        }

        val result = filter(*lines.toTypedArray(), processPrefix = "", maxDebugWindow = 3)
        // 仅保留 pid 匹配行 + 最多 3 行后续 DEBUG（backtrace + #00 + #01），且空 prefix 不误吞 unrelated line
        assertEquals(4, result.kept.size)
        assertFalse(result.kept.any { "unrelated line" in it })
        assertTrue(result.kept.any { "#01 pc" in it })
        assertFalse(result.kept.any { "#02 pc" in it })
    }
}
