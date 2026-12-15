package com.aliothmoon.maafw.remote

import com.aliothmoon.maafw.remote.internal.InputLeaseManager
import com.aliothmoon.maafw.remote.internal.InputLeaseOwner
import com.aliothmoon.maafw.runner.DisplayDiagnosticsBuilder
import com.aliothmoon.maafw.runner.DisplayFrameHealthInfo
import com.aliothmoon.maafw.runner.DisplayRequestedSpec
import com.aliothmoon.maafw.runner.DisplayWindowInfo
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * 触控槽位按 contact 租约隔离回归单测：验证预览 / 工具 / 自动任务三方通过 [InputLeaseManager] 隔离触控槽位。
 */
class InputLeaseManagerTest {

    @Test
    fun `running automation allows high-slot preview contact 15 while isolating occupied automation contact 0 and rejecting tool leases`() {
        var running = true
        val leaseManager = InputLeaseManager(isAutomationRunning = { running })

        // 自动任务运行期仍拒绝工具手势租约
        assertNull(leaseManager.tryAcquireTool(setOf(0)))
        assertNull(leaseManager.tryAcquireTool(emptySet()))

        // 自动任务占用低位槽 contact=0
        val autoLease = leaseManager.tryAcquireAutomationContact(0)
        assertNotNull(autoLease)
        assertEquals(InputLeaseOwner.AUTOMATION, leaseManager.activeOwnerOf(0))

        // 同槽位 contact=0 的预览触控被严格拒绝并累计遥测计数与原因
        var rejectedOwner: InputLeaseOwner? = null
        var previewDownOn0Called = false
        val downOn0Accepted = executePreviewTouchDown(
            leaseManager = leaseManager,
            contact = 0,
            onRejected = { rejectedOwner = it },
            onAccepted = {
                previewDownOn0Called = true
                true
            },
        )
        assertFalse(downOn0Accepted)
        assertFalse(previewDownOn0Called)
        assertEquals(InputLeaseOwner.AUTOMATION, rejectedOwner)
        assertEquals(1L, leaseManager.previewTouchRejectedByLeaseCount())
        assertEquals("lease_occupied_by_automation_contact_0", leaseManager.previewTouchLastRejectionReason())
        assertFalse(executePreviewTouchMove(leaseManager, 0) { throw AssertionError("move on occupied slot 0 must not fire") })
        assertFalse(executePreviewTouchUp(leaseManager, 0) { throw AssertionError("up on occupied slot 0 must not fire") })

        // 高位槽 contact=15（如 PetitAutoReel 运行期预览手动抛竿）必须放行，且不干扰 contact=0
        var previewDownOn15 = false
        var previewMoveOn15 = false
        var previewUpOn15 = false
        assertTrue(
            executePreviewTouchDown(leaseManager, 15) {
                previewDownOn15 = true
                true
            },
        )
        assertTrue(previewDownOn15)
        assertEquals(InputLeaseOwner.PREVIEW, leaseManager.activeOwnerOf(15))
        assertEquals(InputLeaseOwner.AUTOMATION, leaseManager.activeOwnerOf(0))
        assertTrue(executePreviewTouchMove(leaseManager, 15) { previewMoveOn15 = true })
        assertTrue(previewMoveOn15)
        assertTrue(executePreviewTouchUp(leaseManager, 15) { previewUpOn15 = true })
        assertTrue(previewUpOn15)
        assertNull(leaseManager.activeOwnerOf(15))
        assertEquals(InputLeaseOwner.AUTOMATION, leaseManager.activeOwnerOf(0))

        // 自动任务释放 contact=0 并结束后恢复工具与低位预览租约
        assertTrue(leaseManager.releaseAutomationContact(0))
        assertNull(leaseManager.activeOwnerOf(0))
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
        assertEquals(1L, leaseManager.previewTouchRejectedByLeaseCount())
        assertEquals("lease_occupied_by_tool_contact_0", leaseManager.previewTouchLastRejectionReason())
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
        assertFalse(executePreviewTouchDown(leaseManager, 15) { false })
        assertNull(leaseManager.activeOwnerOf(15))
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
    fun `executeReleaseStrandedPreviewTouches lifts only preview contacts without canceling active automation touches`() {
        val leaseManager = InputLeaseManager(isAutomationRunning = { true })

        val autoLease = leaseManager.tryAcquireAutomationContact(0)!!
        assertTrue(executePreviewTouchDown(leaseManager, 15) { true })
        assertTrue(executePreviewTouchDown(leaseManager, 14) { true })

        val liftedContacts = mutableListOf<Int>()
        val released = executeReleaseStrandedPreviewTouches(leaseManager) { contact ->
            liftedContacts += contact
        }

        assertEquals(setOf(15, 14), released)
        assertEquals(listOf(15, 14), liftedContacts)
        assertNull(leaseManager.activeOwnerOf(15))
        assertNull(leaseManager.activeOwnerOf(14))
        // 自动任务 contact=0 保持完好，未发全量 cancel
        assertEquals(InputLeaseOwner.AUTOMATION, leaseManager.activeOwnerOf(0))
        assertTrue(leaseManager.isActive(autoLease))
    }

    @Test
    fun `display diagnostics json serializes previewTouchRejectedByLeaseCount and reason`() {
        val snapshot = DisplayDiagnosticsBuilder.build(
            executionId = "exec-lease-1",
            mode = "background",
            requested = DisplayRequestedSpec(1920, 1080, 280, "manual"),
            displayGeneration = 1L,
            display = null,
            window = DisplayWindowInfo(
                displayId = null,
                targetVisible = null,
                source = "unavailable",
                confidence = "none",
            ),
            capture = null,
            controllerRaw = null,
            cachedImage = null,
            frameHealth = DisplayFrameHealthInfo(status = "OK"),
            previewTouchRejectedByLeaseCount = 3L,
            previewTouchLastRejectionReason = "lease_occupied_by_automation_contact_0",
        )
        val encoded = DisplayDiagnosticsBuilder.encodeToJson(snapshot)
        assertTrue(encoded.contains(""""previewTouchRejectedByLeaseCount":3"""))
        assertTrue(encoded.contains(""""previewTouchLastRejectionReason":"lease_occupied_by_automation_contact_0""""))
        val decoded = DisplayDiagnosticsBuilder.decodeFromJson(encoded)
        assertEquals(3L, decoded.previewTouchRejectedByLeaseCount)
        assertEquals("lease_occupied_by_automation_contact_0", decoded.previewTouchLastRejectionReason)
    }

    @Test
    fun `executeReleaseAutomationTouches preserves active PREVIEW lease on virtual display and cleans PRIMARY display 0`() {
        val leaseManager = InputLeaseManager(isAutomationRunning = { true })
        val autoLease = leaseManager.tryAcquireAutomationContact(0)!!
        assertTrue(executePreviewTouchDown(leaseManager, 15) { true })

        var abortedCount = 0
        val lifted = mutableListOf<Pair<Int, Int>>()
        var cancelCalls = 0
        val vdReleased = executeReleaseAutomationTouches(
            runId = "run-vd-1",
            displayId = 5,
            leaseManager = leaseManager,
            abortPendingAutomationAttempts = { abortedCount++ },
            hasActiveContacts = { true },
            releaseContact = { contact, displayId ->
                lifted += contact to displayId
                true
            },
            cancelDisplay = {
                cancelCalls++
                true
            },
            logWarn = {},
        )

        assertTrue(vdReleased)
        assertEquals(1, abortedCount)
        assertEquals(listOf(0 to 5), lifted)
        assertEquals("Active PREVIEW hold must never trigger full ACTION_CANCEL", 0, cancelCalls)
        assertFalse(leaseManager.isActive(autoLease))
        assertEquals(InputLeaseOwner.PREVIEW, leaseManager.activeOwnerOf(15))
        // 用户松手前后续 MOVE / UP 仍可正常执行
        assertTrue(executePreviewTouchMove(leaseManager, 15) {})
        assertTrue(executePreviewTouchUp(leaseManager, 15) {})

        // 主屏 MIC-01：displayId == 0 时释放自动化槽位，若有残留触点则执行 cancelDisplay(0)
        val primaryLease = leaseManager.tryAcquireAutomationContact(0)!!
        lifted.clear()
        val cancelledDisplays = mutableListOf<Int>()
        val primaryReleased = executeReleaseAutomationTouches(
            runId = "run-primary-1",
            displayId = 0,
            leaseManager = leaseManager,
            abortPendingAutomationAttempts = { abortedCount++ },
            hasActiveContacts = { true },
            releaseContact = { contact, displayId ->
                lifted += contact to displayId
                true
            },
            cancelDisplay = { displayId ->
                cancelledDisplays += displayId
                true
            },
            logWarn = {},
        )
        assertTrue(primaryReleased)
        assertFalse(leaseManager.isActive(primaryLease))
        assertEquals(listOf(0 to 0), lifted)
        assertEquals(listOf(0), cancelledDisplays)

        // 无有效屏号（displayId == -1）且仍有悬挂自动化触点时必须如实返回 false
        assertNotNull(leaseManager.tryAcquireAutomationContact(0))
        val missingDisplayResult = executeReleaseAutomationTouches(
            runId = "run-missing-vd",
            displayId = -1,
            leaseManager = leaseManager,
            abortPendingAutomationAttempts = {},
            hasActiveContacts = { true },
            releaseContact = { _, _ -> true },
            cancelDisplay = { true },
            logWarn = {},
        )
        assertFalse(missingDisplayResult)
    }
}
