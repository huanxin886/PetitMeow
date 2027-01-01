package io.github.huanxin886.petitmeow.core.media

import io.github.huanxin886.petitmeow.core.logging.TraceContext
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.util.Random

class UidMaskSpecTest {

    @Test
    fun `authoritative constants match C++ L0 uid_mask contract`() {
        assertEquals(1280, UidMaskSpec.REF_WIDTH)
        assertEquals(720, UidMaskSpec.REF_HEIGHT)
        assertEquals(1010, UidMaskSpec.UID_MIN_X_720)
        assertEquals(675, UidMaskSpec.UID_MIN_Y_720)
        assertEquals(96, UidMaskSpec.PHONE_UID_X_720)
        assertEquals(148, UidMaskSpec.PHONE_UID_Y_720)
        assertEquals(184, UidMaskSpec.PHONE_UID_W_720)
        assertEquals(48, UidMaskSpec.PHONE_UID_H_720)
    }

    @Test
    fun `computePhoneMaskRect and computeDiagnosticMaskRects match C++ geometry and fail closed`() {
        assertEquals(UidMaskRect(96, 148, 184, 48), UidMaskSpec.computePhoneMaskRect(1280, 720))
        assertEquals(UidMaskRect(48, 74, 92, 24), UidMaskSpec.computePhoneMaskRect(640, 360))
        assertEquals(UidMaskRect(144, 222, 276, 72), UidMaskSpec.computePhoneMaskRect(1920, 1080))
        assertEquals(UidMaskRect(192, 296, 368, 96), UidMaskSpec.computePhoneMaskRect(2560, 1440))
        assertEquals(UidMaskRect(144, 222, 276, 72), UidMaskSpec.computePhoneMaskRect(2400, 1080))
        assertTrue(UidMaskSpec.computePhoneMaskRect(0, 720).isEmpty)
        assertTrue(UidMaskSpec.computePhoneMaskRect(1280, 0).isEmpty)

        val both = UidMaskSpec.computeDiagnosticMaskRects(1280, 720, includePhoneUid = true)
        assertEquals(2, both.size)
        assertEquals(UidMaskRect(1010, 675, 270, 45), both[0])
        assertEquals(UidMaskRect(96, 148, 184, 48), both[1])

        val cornerOnly = UidMaskSpec.computeDiagnosticMaskRects(1280, 720, includePhoneUid = false)
        assertEquals(listOf(UidMaskRect(1010, 675, 270, 45)), cornerOnly)
        assertTrue(UidMaskSpec.computeDiagnosticMaskRects(0, 720).isEmpty())
    }

    @Test
    fun `computeMaskRect scales accurately across standard and ultrawide resolutions`() {
        // 基准 1280x720
        val r720 = UidMaskSpec.computeMaskRect(1280, 720)
        assertEquals(UidMaskRect(1010, 675, 270, 45), r720)
        assertEquals(1280, r720.right)
        assertEquals(720, r720.bottom)
        assertFalse(r720.isEmpty)

        // 半分辨率 640x360: floor(640 * 1010 / 1280) = 505, floor(360 * 675 / 720) = 337
        assertEquals(UidMaskRect(505, 337, 135, 23), UidMaskSpec.computeMaskRect(640, 360))

        // 1080p 1920x1080: floor(1920 * 1010 / 1280) = 1515, floor(1080 * 675 / 720) = 1012
        assertEquals(UidMaskRect(1515, 1012, 405, 68), UidMaskSpec.computeMaskRect(1920, 1080))

        // 2K 2560x1440: floor(2560 * 1010 / 1280) = 2020, floor(1440 * 675 / 720) = 1350
        assertEquals(UidMaskRect(2020, 1350, 540, 90), UidMaskSpec.computeMaskRect(2560, 1440))

        // 超宽屏 2400x1080: floor(2400 * 1010 / 1280) = 1893, floor(1080 * 675 / 720) = 1012
        assertEquals(UidMaskRect(1893, 1012, 507, 68), UidMaskSpec.computeMaskRect(2400, 1080))

        // 非正宽高安全退回空矩形
        assertTrue(UidMaskSpec.computeMaskRect(0, 720).isEmpty)
        assertTrue(UidMaskSpec.computeMaskRect(1280, 0).isEmpty)
        assertTrue(UidMaskSpec.computeMaskRect(-100, -50).isEmpty)
    }

    @Test
    fun `maskArgbPixels blacks out bottom right rect without mutating source array`() {
        val w = 640
        val h = 360
        val white = 0xFFFFFFFF.toInt()
        val src = IntArray(w * h) { white }
        val masked = UidMaskSpec.maskArgbPixels(src, w, h)
        val rect = UidMaskSpec.computeMaskRect(w, h)

        // 源数组不可被原地篡改
        assertEquals(white, src[rect.top * w + rect.left])
        // 矩形左上角与右下角均为纯黑不透明
        assertEquals(UidMaskSpec.OPAQUE_BLACK_ARGB, masked[rect.top * w + rect.left])
        assertEquals(UidMaskSpec.OPAQUE_BLACK_ARGB, masked[(h - 1) * w + (w - 1)])
        // 紧邻矩形左上外侧像素保持原色
        assertEquals(white, masked[(rect.top - 1) * w + (rect.left - 1)])
        assertEquals(white, masked[0])

        // 默认同步涂黑游戏内手机标题栏 UID；includePhoneUid=false 时保留手机标题栏区域
        val phoneRect = UidMaskSpec.computePhoneMaskRect(w, h)
        assertEquals(UidMaskSpec.OPAQUE_BLACK_ARGB, masked[phoneRect.top * w + phoneRect.left])
        assertEquals(UidMaskSpec.OPAQUE_BLACK_ARGB, masked[(phoneRect.bottom - 1) * w + (phoneRect.right - 1)])
        assertEquals(white, masked[phoneRect.top * w + (phoneRect.left - 1)])

        val cornerOnly = UidMaskSpec.maskArgbPixels(src, w, h, includePhoneUid = false)
        assertEquals(UidMaskSpec.OPAQUE_BLACK_ARGB, cornerOnly[rect.top * w + rect.left])
        assertEquals(white, cornerOnly[phoneRect.top * w + phoneRect.left])
    }

    @Test
    fun `TraceContext generates valid non-zero lowercase hex IDs and sanitizes strictly`() {
        val t1 = TraceContext.generateTraceId()
        val t2 = TraceContext.generateTraceId()
        val s1 = TraceContext.generateSpanId()

        assertEquals(32, t1.length)
        assertEquals(16, s1.length)
        assertTrue(t1.all { it in '0'..'9' || it in 'a'..'f' })
        assertTrue(s1.all { it in '0'..'9' || it in 'a'..'f' })
        assertNotEquals(t1, t2)

        // 确定性种子可重现；全零随机源也能兜底保证非全零
        val detA = TraceContext.generateTraceId(Random(42L))
        val detB = TraceContext.generateTraceId(Random(42L))
        assertEquals(detA, detB)

        val allZeroRandom = object : Random() {
            override fun nextBytes(bytes: ByteArray) = bytes.fill(0)
        }
        val nonZeroTrace = TraceContext.generateTraceId(allZeroRandom)
        assertEquals("00000000000000000000000000000001", nonZeroTrace)
        assertEquals("0000000000000001", TraceContext.generateSpanId(allZeroRandom))

        // sanitizeHexId / sanitizeTraceId / sanitizeSpanId 大小写归一化与防注入校验
        val upperTrace = "  0123456789ABCDEF0123456789abcdef  "
        assertEquals("0123456789abcdef0123456789abcdef", TraceContext.sanitizeTraceId(upperTrace))
        assertEquals("0123456789abcdef", TraceContext.sanitizeSpanId("0123456789ABCDEF"))
        assertEquals("0123456789ab", TraceContext.shortTraceId(upperTrace, 12))
        assertEquals("01234567", TraceContext.shortTraceId(upperTrace, 8))

        assertNull(TraceContext.sanitizeTraceId("0".repeat(32)))
        assertNull(TraceContext.sanitizeSpanId("0".repeat(16)))
        assertNull(TraceContext.sanitizeTraceId("0123456789abcdef")) // 长度不足 32
        assertNull(TraceContext.sanitizeTraceId("0123456789abcdef0123456789abcd\n")) // 非法字符/长度
        assertNull(TraceContext.sanitizeHexId("deadbeef;rm -rf /", 32))
        assertNull(TraceContext.sanitizeHexId("dead beef", 32))
        assertNotNull(TraceContext.sanitizeHexId("DeAdBeEf", 32))
        assertEquals("deadbeef", TraceContext.sanitizeHexId("DeAdBeEf", 32))
    }
}
