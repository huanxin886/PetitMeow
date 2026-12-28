package com.aliothmoon.maafw.maa

import com.aliothmoon.maafw.telemetry.AgentDiagTailFilter
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.lang.reflect.InvocationTargetException

class FishingAudioCaptureDiagTest {

    @Test
    fun accumulatorTracksZeroShortMaxAbsRmsAndErrorsSafely() {
        val acc = AudioReadDiagAccumulator()

        // 1. 全零块：计入 reads 与 zeroReads，不污染 maxAbsPcm / rmsMax
        val zeros = ShortArray(960)
        acc.onReadSamples(zeros, zeros.size, 960)
        assertEquals(1L, acc.reads)
        assertEquals(1L, acc.zeroReads)
        assertEquals(0L, acc.shortReads)
        assertEquals(0, acc.maxAbsPcm)
        assertEquals(0.0, acc.rmsMax, 1e-12)

        // 2. read == 0：仅计入 zeroReads，不增加 reads
        acc.onReadSamples(zeros, 0, 960)
        assertEquals(1L, acc.reads)
        assertEquals(2L, acc.zeroReads)

        // 3. 短读 + Short.MIN_VALUE (-32768) 边界：不溢出成负数且正确累加 shortReads 与 rmsMax
        val edge = ShortArray(960)
        edge[0] = Short.MIN_VALUE
        edge[1] = Short.MAX_VALUE
        acc.onReadSamples(edge, 128, 960)
        assertEquals(2L, acc.reads)
        assertEquals(2L, acc.zeroReads)
        assertEquals(1L, acc.shortReads)
        assertEquals(32768, acc.maxAbsPcm)
        assertTrue(acc.rmsMax > 0.12 && acc.rmsMax < 0.13)

        // 4. 错误读码与异常均累计 errors 并格式化为纯 ASCII 摘要
        acc.onReadError(-3)
        acc.onException("feed", IllegalStateException("native bridge closed"))
        val snap = acc.snapshot()
        assertEquals(2L, snap.errors)
        assertTrue(snap.lastErr.startsWith("feed:IllegalStateException"))

        val summary = acc.formatSummary("stopped", AudioCaptureBackend.AUDIO_POLICY)
        assertTrue(summary.contains("path=AudioPolicy"))
        assertTrue(summary.contains("reads=2"))
        assertTrue(summary.contains("zeroReads=2"))
        assertTrue(summary.contains("maxAbsPcm=32768"))
        assertTrue(summary.contains("rmsMax="))
        assertTrue(summary.contains("shortReads=1"))
        assertTrue(summary.contains("errors=2"))
        assertTrue(summary.all { it.code in 0x20..0x7E })
    }

    @Test
    fun describeCaptureThrowableUnwrapsRedactsAndSanitizesToAscii() {
        val idErr = SecurityException("uid 10283 callingUid=20456 targetUid: 30789 userId=10")
        val idDesc = describeCaptureThrowable(InvocationTargetException(idErr))
        assertTrue(idDesc.startsWith("SecurityException("))
        assertFalse(idDesc.contains("10283"))
        assertFalse(idDesc.contains("20456"))
        assertFalse(idDesc.contains("30789"))
        assertFalse(idDesc.contains("userId=10"))
        assertTrue(idDesc.contains("uid=<redacted>"))
        assertTrue(idDesc.contains("callingUid=<redacted>"))
        assertTrue(idDesc.contains("targetUid=<redacted>"))
        assertTrue(idDesc.contains("userId=<redacted>"))
        assertTrue(idDesc.all { it.code in 0x20..0x7E })

        val pathErr = SecurityException("user_id 11 pid=4567 denied /data/user/0/com.example/cache\nline2 \u4E2D\u6587")
        val pathDesc = describeCaptureThrowable(pathErr)
        assertFalse(pathDesc.contains("11"))
        assertFalse(pathDesc.contains("4567"))
        assertFalse(pathDesc.contains("/data/user/0"))
        assertFalse(pathDesc.contains('\n'))
        assertTrue(pathDesc.contains("user_id=<redacted>"))
        assertTrue(pathDesc.contains("pid=<redacted>"))
        assertTrue(pathDesc.contains("<path>"))
        assertTrue(pathDesc.all { it.code in 0x20..0x7E })

        val sanitizedPkg = sanitizeCaptureLogToken("com.game.pkg\ninjected \u4E2D\u6587")
        assertFalse(sanitizedPkg.contains('\n'))
        assertFalse(sanitizedPkg.contains(' '))
        assertTrue(sanitizedPkg.startsWith("com.game.pkg_injected_"))
        assertTrue(sanitizedPkg.all { it.code in 0x21..0x7E })
        assertEquals("known_default", sanitizeCaptureLogToken("   "))
    }

    @Test
    fun audioCastDiagLineStaysInAgentDiagTailAndExcludedFromRecentLogs() {
        val audioLine =
            "[petit-agent] [AUDIO_CAST] outcome=timeout wait_s=9.50 avail=1 trust=0 blocks=190 nz=190 eff=0"
        assertTrue(AgentDiagTailFilter.isDiagnosticLine(audioLine, fromStderr = false))
        assertFalse(AgentDiagTailFilter.isRecentLogWorthyDiagLine(audioLine))

        val startupLine = "[petit-agent] startup v0.2 ort=1.20"
        assertTrue(AgentDiagTailFilter.isDiagnosticLine(startupLine, fromStderr = false))
        assertTrue(AgentDiagTailFilter.isRecentLogWorthyDiagLine(startupLine))
    }
}
