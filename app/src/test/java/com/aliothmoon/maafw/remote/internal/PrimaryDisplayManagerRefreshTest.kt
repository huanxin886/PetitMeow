package com.aliothmoon.maafw.remote.internal

import com.aliothmoon.maafw.third.DisplayInfo
import com.aliothmoon.maafw.third.Ln
import com.aliothmoon.maafw.third.Size
import io.mockk.every
import io.mockk.just
import io.mockk.mockkStatic
import io.mockk.runs
import io.mockk.unmockkStatic
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

class PrimaryDisplayManagerRefreshTest {

    private lateinit var stateField: AtomicInteger
    private lateinit var displayInfoField: AtomicReference<DisplayInfo?>

    private var savedState: Int = 0
    private var savedInfo: DisplayInfo? = null

    @Suppress("UNCHECKED_CAST")
    @Before
    fun setUp() {
        mockkStatic(Ln::class)
        every { Ln.i(any()) } just runs
        every { Ln.w(any()) } just runs
        every { Ln.d(any()) } just runs
        every { Ln.e(any()) } just runs

        val cls = PrimaryDisplayManager::class.java
        stateField = cls.getDeclaredField("state").apply { isAccessible = true }.get(PrimaryDisplayManager) as AtomicInteger
        displayInfoField =
            cls.getDeclaredField("displayInfo").apply { isAccessible = true }.get(PrimaryDisplayManager) as AtomicReference<DisplayInfo?>

        savedState = stateField.get()
        savedInfo = displayInfoField.get()
    }

    @After
    fun tearDown() {
        stateField.set(savedState)
        displayInfoField.set(savedInfo)
        unmockkStatic(Ln::class)
    }

    private fun makeInfo(width: Int, height: Int, rotation: Int): DisplayInfo =
        DisplayInfo(0, Size(width, height), rotation, 0, 0, 480, "primary")

    @Test
    fun `hasDisplayGeometryChanged detects null init, size change, and rotation change`() {
        val portrait = makeInfo(1260, 2800, 0)
        val landscape90 = makeInfo(2800, 1260, 1)
        val landscape270 = makeInfo(2800, 1260, 3)

        assertTrue(PrimaryDisplayManager.hasDisplayGeometryChanged(null, portrait))
        assertFalse(PrimaryDisplayManager.hasDisplayGeometryChanged(portrait, makeInfo(1260, 2800, 0)))
        assertTrue(PrimaryDisplayManager.hasDisplayGeometryChanged(portrait, landscape90))
        // 同宽高反向横屏（90° <-> 270°）旋转角变化也必须触发重建
        assertTrue(PrimaryDisplayManager.hasDisplayGeometryChanged(landscape90, landscape270))
    }

    @Test
    fun `refreshIfDisplayChangedInternal returns null and skips polling when idle`() {
        stateField.set(0) // STATE_IDLE
        displayInfoField.set(makeInfo(1260, 2800, 0))
        var fetchCount = 0
        var restartCount = 0

        val res = PrimaryDisplayManager.refreshIfDisplayChangedInternal(
            fetchDisplayInfo = {
                fetchCount++
                makeInfo(2800, 1260, 1)
            },
            onRestart = { restartCount++ },
        )

        assertNull(res)
        assertEquals(0, fetchCount)
        assertEquals(0, restartCount)
    }

    @Test
    fun `refreshIfDisplayChangedInternal triggers restart on portrait to landscape and 180 flip`() {
        stateField.set(1) // STATE_CAPTURING
        displayInfoField.set(makeInfo(1260, 2800, 0))
        var restartCount = 0

        // 1. 尺寸与旋转角均未变：不触发重建，直接返回当前尺寸
        val same = PrimaryDisplayManager.refreshIfDisplayChangedInternal(
            fetchDisplayInfo = { makeInfo(1260, 2800, 0) },
            onRestart = { restartCount++ },
        )
        assertEquals(1260 to 2800, same)
        assertEquals(0, restartCount)

        // 2. 模拟 Android 16 DisplayListener 漏回调：系统已切至横屏 2800x1260 (rot=1)
        val rotated = PrimaryDisplayManager.refreshIfDisplayChangedInternal(
            fetchDisplayInfo = { makeInfo(2800, 1260, 1) },
            onRestart = { restartCount++ },
        )
        assertEquals(2800 to 1260, rotated)
        assertEquals(1, restartCount)
        assertEquals(2800 to 1260, PrimaryDisplayManager.getCaptureSize())
        assertEquals(1, displayInfoField.get()?.rotation())

        // 3. 反向横屏 (rot=1 -> rot=3)：宽高不变但旋转角改变，仍须重建并更新缓存
        val flipped = PrimaryDisplayManager.refreshIfDisplayChangedInternal(
            fetchDisplayInfo = { makeInfo(2800, 1260, 3) },
            onRestart = { restartCount++ },
        )
        assertEquals(2800 to 1260, flipped)
        assertEquals(2, restartCount)
        assertEquals(3, displayInfoField.get()?.rotation())
    }

    @Test
    fun `refreshIfDisplayChangedInternal falls back to cached size on query error and returns null if restart drops to idle`() {
        stateField.set(1) // STATE_CAPTURING
        displayInfoField.set(makeInfo(2800, 1260, 1))
        var restartCount = 0

        // 查询异常时不崩溃、不误触发重启，回退已缓存宽高
        val fallback = PrimaryDisplayManager.refreshIfDisplayChangedInternal(
            fetchDisplayInfo = { throw IllegalStateException("binder busy") },
            onRestart = { restartCount++ },
        )
        assertEquals(2800 to 1260, fallback)
        assertEquals(0, restartCount)

        // 重建失败内部降回 STATE_IDLE 时，返回 null 明确暴露采集已中止
        val failedRestart = PrimaryDisplayManager.refreshIfDisplayChangedInternal(
            fetchDisplayInfo = { makeInfo(1260, 2800, 0) },
            onRestart = {
                restartCount++
                stateField.set(0)
            },
        )
        assertNull(failedRestart)
        assertEquals(1, restartCount)
    }
}
