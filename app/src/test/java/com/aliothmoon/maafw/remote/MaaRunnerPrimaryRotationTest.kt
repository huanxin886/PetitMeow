package com.aliothmoon.maafw.remote

import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.maa.MaaFrameworkLibrary
import com.aliothmoon.maafw.maa.MaaStatus
import com.aliothmoon.maafw.runner.RunPlanPayload
import com.sun.jna.Pointer
import io.mockk.every
import io.mockk.mockk
import io.mockk.verify
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * WP-3 特权 `PRIMARY` 竖转横控制器重建单测（纯 JVM 依赖注入）：
 * - 校验 `shouldRebuildController` 判定规则；
 * - 通过注入伪 [MaaFrameworkLibrary] 端到端验证 `MaaRunner.ensureControllerAndTasker`
 *   在 `PRIMARY` 竖屏→横屏宽高反转时立即销毁重建 `MaaAndroidNativeController` 与 `Tasker`，
 *   并验证 `DisplayMode.BACKGROUND` 路径 0 回归。
 */
class MaaRunnerPrimaryRotationTest {

    @Test
    fun `shouldRebuildController 仅在 PRIMARY 分辨率变化、断连或换屏时触发，BACKGROUND 保持零回归`() {
        assertTrue(
            shouldRebuildController(
                hasController = false,
                isConnected = false,
                boundDisplayId = null,
                targetDisplayId = 0,
                displayMode = DisplayMode.PRIMARY,
                boundResolution = null,
                currentPrimaryResolution = 1080 to 2400,
            ),
        )
        assertFalse(
            shouldRebuildController(
                hasController = true,
                isConnected = true,
                boundDisplayId = 0,
                targetDisplayId = 0,
                displayMode = DisplayMode.PRIMARY,
                boundResolution = 1080 to 2400,
                currentPrimaryResolution = 1080 to 2400,
            ),
        )
        // 竖屏 → 横屏反转必须重建
        assertTrue(
            shouldRebuildController(
                hasController = true,
                isConnected = true,
                boundDisplayId = 0,
                targetDisplayId = 0,
                displayMode = DisplayMode.PRIMARY,
                boundResolution = 1080 to 2400,
                currentPrimaryResolution = 2400 to 1080,
            ),
        )
        // BACKGROUND 模式不受主屏尺寸变化影响（0 回归）
        assertFalse(
            shouldRebuildController(
                hasController = true,
                isConnected = true,
                boundDisplayId = 2,
                targetDisplayId = 2,
                displayMode = DisplayMode.BACKGROUND,
                boundResolution = null,
                currentPrimaryResolution = 2400 to 1080,
            ),
        )
    }

    @Test
    fun `PRIMARY 模式下竖屏转横屏立即销毁旧控制器与 Tasker 并以新分辨率重建`() {
        val createdConfigs = mutableListOf<String>()
        val ctrl1 = Pointer(0x1001L)
        val ctrl2 = Pointer(0x1002L)
        val tasker1 = Pointer(0x2001L)
        val tasker2 = Pointer(0x2002L)
        val resourcePtr = Pointer(0x3001L)
        var ctrlSeq = 0
        var taskerSeq = 0

        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            every { MaaAndroidNativeControllerCreate(any()) } answers {
                createdConfigs += firstArg<String>()
                if (++ctrlSeq == 1) ctrl1 else ctrl2
            }
            every { MaaControllerAddSink(any(), any(), any()) } returns 1L
            every { MaaControllerPostConnection(any()) } returns 10L
            every { MaaControllerWait(any(), 10L) } returns MaaStatus.SUCCEEDED
            every { MaaControllerConnected(any()) } returns 1.toByte()
            every { MaaTaskerCreate() } answers { if (++taskerSeq == 1) tasker1 else tasker2 }
            every { MaaTaskerAddSink(any(), any(), any()) } returns 1L
            every { MaaTaskerAddContextSink(any(), any(), any()) } returns 2L
            every { MaaTaskerBindResource(any(), any()) } returns 1.toByte()
            every { MaaTaskerBindController(any(), any()) } returns 1.toByte()
            every { MaaTaskerInited(any()) } returns 1.toByte()
            every { MaaTaskerRunning(any()) } returns 0.toByte()
        }

        val runner = MaaRunner(agentHost = mockk(relaxed = true))
        val resourceField = MaaRunner::class.java.getDeclaredField("resource").apply { isAccessible = true }
        val boundResolutionField = MaaRunner::class.java.getDeclaredField("boundResolution").apply { isAccessible = true }
        resourceField.set(runner, resourcePtr)

        val primaryPayload = RunPlanPayload(
            resourcePaths = listOf("/pi/resource"),
            tasks = emptyList(),
            displayMode = DisplayMode.PRIMARY,
            screenWidth = 1080,
            screenHeight = 2400,
        )

        var currentSize = 1080 to 2400

        // 1. 竖屏首次建立 controller#1 与 tasker#1
        assertNull(runner.ensureControllerAndTasker(lib, primaryPayload, displayId = 0) { currentSize })
        assertEquals(1, createdConfigs.size)
        assertTrue(createdConfigs[0].contains(""""width":1080,"height":2400"""))
        assertTrue(createdConfigs[0].contains(""""display_id":0"""))
        assertTrue(createdConfigs[0].contains(""""force_stop":false"""))
        assertEquals(1080 to 2400, boundResolutionField.get(runner))

        // 2. 分辨率未变化，直接复用 controller#1，零重建零销毁
        assertNull(runner.ensureControllerAndTasker(lib, primaryPayload, displayId = 0) { currentSize })
        assertEquals(1, createdConfigs.size)
        verify(exactly = 0) { lib.MaaControllerDestroy(any()) }

        // 3. 游戏启动后物理主屏竖转横：立即销毁旧 tasker#1 + controller#1，重建横屏 controller#2
        currentSize = 2400 to 1080
        assertNull(runner.ensureControllerAndTasker(lib, primaryPayload, displayId = 0) { currentSize })
        assertEquals(2, createdConfigs.size)
        assertTrue(createdConfigs[1].contains(""""width":2400,"height":1080"""))
        assertEquals(2400 to 1080, boundResolutionField.get(runner))
        verify(exactly = 1) { lib.MaaTaskerPostStop(tasker1) }
        verify(exactly = 1) { lib.MaaTaskerDestroy(tasker1) }
        verify(exactly = 1) { lib.MaaControllerDestroy(ctrl1) }

        // 4. releaseController 同步清空 boundResolution 与 boundDisplayId
        val releaseMethod = MaaRunner::class.java.getDeclaredMethod("releaseController", MaaFrameworkLibrary::class.java)
            .apply { isAccessible = true }
        releaseMethod.invoke(runner, lib)
        assertNull(boundResolutionField.get(runner))
        verify(exactly = 1) { lib.MaaTaskerDestroy(tasker2) }
        verify(exactly = 1) { lib.MaaControllerDestroy(ctrl2) }
    }

    @Test
    fun `BACKGROUND 模式下固定复用既有虚拟屏控制器，零触碰主屏分辨率重建`() {
        val ctrl1 = Pointer(0x4001L)
        val tasker1 = Pointer(0x5001L)
        val resourcePtr = Pointer(0x6001L)
        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            every { MaaAndroidNativeControllerCreate(any()) } returns ctrl1
            every { MaaControllerAddSink(any(), any(), any()) } returns 1L
            every { MaaControllerPostConnection(any()) } returns 10L
            every { MaaControllerWait(any(), 10L) } returns MaaStatus.SUCCEEDED
            every { MaaControllerConnected(any()) } returns 1.toByte()
            every { MaaTaskerCreate() } returns tasker1
            every { MaaTaskerAddSink(any(), any(), any()) } returns 1L
            every { MaaTaskerAddContextSink(any(), any(), any()) } returns 2L
            every { MaaTaskerBindResource(any(), any()) } returns 1.toByte()
            every { MaaTaskerBindController(any(), any()) } returns 1.toByte()
            every { MaaTaskerInited(any()) } returns 1.toByte()
        }

        val runner = MaaRunner(agentHost = mockk(relaxed = true))
        MaaRunner::class.java.getDeclaredField("resource").apply { isAccessible = true }.set(runner, resourcePtr)

        val bgPayload = RunPlanPayload(
            resourcePaths = listOf("/pi/resource"),
            tasks = emptyList(),
            displayMode = DisplayMode.BACKGROUND,
            screenWidth = 1280,
            screenHeight = 720,
        )

        var primarySizeCalls = 0
        assertNull(
            runner.ensureControllerAndTasker(lib, bgPayload, displayId = 2) {
                primarySizeCalls++
                1080 to 2400
            },
        )
        assertNull(
            runner.ensureControllerAndTasker(lib, bgPayload, displayId = 2) {
                primarySizeCalls++
                2400 to 1080
            },
        )

        assertEquals(0, primarySizeCalls)
        verify(exactly = 1) { lib.MaaAndroidNativeControllerCreate(any()) }
        verify(exactly = 0) { lib.MaaControllerDestroy(any()) }
    }
}
