package com.aliothmoon.maafw.remote

import com.aliothmoon.maafw.remote.internal.InputLeaseManager
import com.aliothmoon.maafw.remote.internal.InputLeaseOwner
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * 08-F 后半回归单测：验证预览 / 工具 / 自动任务三方通过 [InputLeaseManager] 隔离触控槽位。
 */
class InputLeaseManagerTest {

    @Test
    fun `running automation rejects both preview and tool leases and reports AUTOMATION owner`() {
        var running = true
        val leaseManager = InputLeaseManager(isAutomationRunning = { running })

        assertEquals(InputLeaseOwner.AUTOMATION, leaseManager.activeOwnerOf(0))
        assertNull(leaseManager.tryAcquireTool(setOf(0)))
        assertNull(leaseManager.tryAcquireTool(emptySet()))

        var rejectedOwner: InputLeaseOwner? = null
        var previewDownCalled = false
        val downAccepted = executePreviewTouchDown(
            leaseManager = leaseManager,
            contact = 0,
            onRejected = { rejectedOwner = it },
            onAccepted = {
                previewDownCalled = true
                true
            },
        )
        assertFalse(downAccepted)
        assertFalse(previewDownCalled)
        assertEquals(InputLeaseOwner.AUTOMATION, rejectedOwner)
        assertFalse(executePreviewTouchMove(leaseManager, 0) { throw AssertionError("move must not fire") })
        assertFalse(executePreviewTouchUp(leaseManager, 0) { throw AssertionError("up must not fire") })

        // 自动任务结束后立即恢复工具与预览租约申请
        running = false
        val toolLease = leaseManager.tryAcquireTool(setOf(0))
        assertNotNull(toolLease)
        leaseManager.release(toolLease)
        assertTrue(executePreviewTouchDown(leaseManager, 0) { true })
        assertTrue(executePreviewTouchMove(leaseManager, 0) {})
        assertTrue(executePreviewTouchUp(leaseManager, 0) {})
    }

    @Test
    fun `preview and tool cannot stomp each others occupied contact slots but disjoint slots coexist`() {
        val leaseManager = InputLeaseManager(isAutomationRunning = { false })

        // 工具占用 contact=0 时，预览对 contact=0 的 DOWN / MOVE / UP 全部被拒，避免误移或提前抬指
        val tool0 = leaseManager.tryAcquireTool(setOf(0))!!
        assertEquals(InputLeaseOwner.TOOL, leaseManager.activeOwnerOf(0))
        assertFalse(executePreviewTouchDown(leaseManager, 0) { true })
        assertFalse(executePreviewTouchMove(leaseManager, 0) {})
        assertFalse(executePreviewTouchUp(leaseManager, 0) {})
        // 并发工具再抢占重叠双指 {0, 1} 必须原子拒绝，不占住 contact=1
        assertNull(leaseManager.tryAcquireTool(setOf(0, 1)))
        assertNull(leaseManager.activeOwnerOf(1))

        // 互不重叠的 contact=1 允许独立协同（如摇杆 0 + 跳跃 1）
        val tool1 = leaseManager.tryAcquireTool(setOf(1))
        assertNotNull(tool1)
        assertEquals(InputLeaseOwner.TOOL, leaseManager.activeOwnerOf(1))

        leaseManager.release(tool0)
        leaseManager.release(tool1)

        // 预览占用 contact=0 后，工具对 {0} 或 {0, 1} 均被拒，对 {1} 放行
        assertTrue(executePreviewTouchDown(leaseManager, 0) { true })
        assertNull(leaseManager.tryAcquireTool(setOf(0)))
        assertNull(leaseManager.tryAcquireTool(setOf(0, 1)))
        val jumpLease = leaseManager.tryAcquireTool(setOf(1))
        assertNotNull(jumpLease)
        leaseManager.release(jumpLease)
        assertTrue(executePreviewTouchUp(leaseManager, 0) {})
        assertNull(leaseManager.activeOwnerOf(0))
    }

    @Test
    fun `failed preview touchDown releases lease immediately and cancelTouches revokes active tool leases`() {
        var running = false
        val leaseManager = InputLeaseManager(isAutomationRunning = { running })

        // 底层注入失败时不得留幽灵租约
        assertFalse(executePreviewTouchDown(leaseManager, 0) { false })
        assertNull(leaseManager.activeOwnerOf(0))
        assertFalse(leaseManager.hasActiveNonAutomationLeases())

        // 模拟工具手势运行中途被 startRun / cancelTouches 吊销：isActive 立即变 false，防止醒来继续 MOVE/UP
        val swipeLease = leaseManager.tryAcquireTool(setOf(0))!!
        assertTrue(leaseManager.isActive(swipeLease))
        assertTrue(leaseManager.hasActiveNonAutomationLeases())

        val revoked = leaseManager.releaseAll()
        assertEquals(setOf(0), revoked)
        assertFalse(leaseManager.isActive(swipeLease))
        assertFalse(leaseManager.hasActiveNonAutomationLeases())

        // 若自动任务此时置为 running，即使无冲突槽位，空槽位工具租约也立即失效
        val textLease = leaseManager.tryAcquireTool(emptySet())!!
        assertTrue(leaseManager.isActive(textLease))
        running = true
        assertFalse(leaseManager.isActive(textLease))
    }

    @Test
    fun `releaseByOwner cleans only stranded preview contacts without disturbing tool leases`() {
        val leaseManager = InputLeaseManager(isAutomationRunning = { false })

        assertTrue(executePreviewTouchDown(leaseManager, 0) { true })
        val heldTool = leaseManager.tryAcquireTool(setOf(1))!!

        val strandedPreview = leaseManager.releaseByOwner(InputLeaseOwner.PREVIEW)
        assertEquals(setOf(0), strandedPreview)
        assertNull(leaseManager.activeOwnerOf(0))
        assertEquals(InputLeaseOwner.TOOL, leaseManager.activeOwnerOf(1))
        assertTrue(leaseManager.isActive(heldTool))
    }
}
