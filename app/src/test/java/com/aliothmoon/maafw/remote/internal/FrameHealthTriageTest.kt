package com.aliothmoon.maafw.remote.internal

import com.aliothmoon.maafw.bridge.DriverClass
import com.aliothmoon.maafw.runner.DisplayErrorCodes
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class FrameHealthTriageTest {

    private fun baseSample(
        nowMs: Long = 10_000L,
        displayId: Int = 2,
        expectedGen: Long = 3L,
        observedGen: Long = 3L,
        targetOnDisplay: Boolean? = true,
        targetDisplayId: Int? = 2,
        producedSeq: Long = 10L,
        lastNewFrameMs: Long = 9_950L,
        readCount: Long = 10L,
        solidWhite: Boolean = false,
        solidBlack: Boolean = false,
        blankSeeded: Boolean = false,
        lumaMin: Int = 20,
        lumaMax: Int = 230,
        lumaMean: Int = 128,
        contentHash: Long = 0x1234ABCDL,
        alive: Boolean? = true,
        inColdStartWindow: Boolean = false,
    ) = FrameHealthSample(
        nowElapsedMs = nowMs,
        displayModeBackground = true,
        displayId = displayId,
        expectedDisplayGeneration = expectedGen,
        observedDisplayGeneration = observedGen,
        targetOnExpectedDisplay = targetOnDisplay,
        targetObservedDisplayId = targetDisplayId,
        producedFrameSeq = producedSeq,
        lastNewFrameElapsedMs = lastNewFrameMs,
        bufferReadCount = readCount,
        isSolidWhite = solidWhite,
        isSolidBlack = solidBlack,
        isBlankSeeded = blankSeeded,
        lumaMin = lumaMin,
        lumaMax = lumaMax,
        lumaMean = lumaMean,
        contentHash = contentHash,
        targetProcessAlive = alive,
        inColdStartWindow = inColdStartWindow,
    )

    @Test
    fun `重复读缓存 203 次但原生生产帧号不变时判 CAPTURE_STALE，绝不误判为持续白帧`() {
        val triage = FrameHealthTriage(
            FrameHealthPolicy(
                staleFrameTimeoutMs = 5_000L,
                solidWhiteMinFrames = 3,
                solidWhitePersistMs = 3_000L,
                maxRecoveryAttempts = 1,
            ),
        )

        // 首拍正常建基线（即使这张旧缓存恰巧全白，也不应跳过新帧计数检查）
        val first = triage.evaluate(
            baseSample(nowMs = 1_000L, producedSeq = 5L, lastNewFrameMs = 950L, readCount = 1L, solidWhite = true, lumaMin = 255, lumaMax = 255, lumaMean = 255),
        )
        assertEquals(FrameHealthStatus.SINGLE_SOLID_TOLERATED, first.status)

        // 随后多次采样：缓存读次数一路飙到 203，但 producedFrameSeq 始终停在 5，ageMs 超过阈值
        val stale = triage.evaluate(
            baseSample(nowMs = 7_500L, producedSeq = 5L, lastNewFrameMs = 950L, readCount = 203L, solidWhite = true, lumaMin = 255, lumaMax = 255, lumaMean = 255),
        )
        assertEquals(FrameHealthStatus.CAPTURE_STALE, stale.status)
        assertEquals(DisplayErrorCodes.CAPTURE_STALE, stale.errorCode)
        assertFalse(stale.allowBusinessInput)
        assertEquals(RecoveryAction.CONTROLLED_RECOVER, stale.recoveryAction)
        assertEquals(1, stale.recoveryAttempts)
    }

    @Test
    fun `原生生产帧号递增且持续全白时判 FRAME_WHITE_PERSISTENT`() {
        val triage = FrameHealthTriage(
            FrameHealthPolicy(
                solidWhiteMinFrames = 3,
                solidWhitePersistMs = 3_000L,
                maxRecoveryAttempts = 1,
            ),
        )

        val t1 = triage.evaluate(
            baseSample(nowMs = 1_000L, producedSeq = 11L, lastNewFrameMs = 990L, solidWhite = true, lumaMin = 255, lumaMax = 255, lumaMean = 255),
        )
        assertEquals(FrameHealthStatus.SINGLE_SOLID_TOLERATED, t1.status)
        assertEquals(RecoveryAction.NONE, t1.recoveryAction)

        val t2 = triage.evaluate(
            baseSample(nowMs = 2_500L, producedSeq = 12L, lastNewFrameMs = 2_490L, solidWhite = true, lumaMin = 255, lumaMax = 255, lumaMean = 255),
        )
        assertEquals(FrameHealthStatus.SINGLE_SOLID_TOLERATED, t2.status)

        val t3 = triage.evaluate(
            baseSample(nowMs = 4_500L, producedSeq = 13L, lastNewFrameMs = 4_490L, solidWhite = true, lumaMin = 255, lumaMax = 255, lumaMean = 255),
        )
        assertEquals(FrameHealthStatus.FRAME_WHITE_PERSISTENT, t3.status)
        assertEquals(DisplayErrorCodes.FRAME_WHITE_PERSISTENT, t3.errorCode)
        assertFalse(t3.allowBusinessInput)
        assertEquals(RecoveryAction.CONTROLLED_RECOVER, t3.recoveryAction)
    }

    @Test
    fun `单张白屏开屏页不误杀，随后出正常画面即恢复 OK`() {
        val triage = FrameHealthTriage()

        val splash = triage.evaluate(
            baseSample(nowMs = 1_000L, producedSeq = 1L, lastNewFrameMs = 990L, solidWhite = true, lumaMin = 255, lumaMax = 255, lumaMean = 255),
        )
        assertEquals(FrameHealthStatus.SINGLE_SOLID_TOLERATED, splash.status)
        assertEquals(RecoveryAction.NONE, splash.recoveryAction)
        assertNull(splash.errorCode)

        val gameTitle = triage.evaluate(
            baseSample(nowMs = 1_600L, producedSeq = 2L, lastNewFrameMs = 1_590L, solidWhite = false, lumaMin = 15, lumaMax = 240, lumaMean = 120),
        )
        assertEquals(FrameHealthStatus.OK, gameTitle.status)
        assertTrue(gameTitle.allowBusinessInput)
        assertEquals(RecoveryAction.NONE, gameTitle.recoveryAction)
    }

    @Test
    fun `正常静态加载页（新帧递增且非纯色、内容近似、目标存活在屏）归类 LOADING_STATIC 且不误杀`() {
        val triage = FrameHealthTriage(
            FrameHealthPolicy(staticLoadingThresholdMs = 3_000L),
        )

        val v1 = triage.evaluate(
            baseSample(nowMs = 1_000L, producedSeq = 20L, lastNewFrameMs = 990L, contentHash = 0x9999L, alive = true),
        )
        assertEquals(FrameHealthStatus.OK, v1.status)

        val v2 = triage.evaluate(
            baseSample(nowMs = 4_500L, producedSeq = 25L, lastNewFrameMs = 4_480L, contentHash = 0x9999L, alive = true),
        )
        assertEquals(FrameHealthStatus.LOADING_STATIC, v2.status)
        assertNull(v2.errorCode)
        assertEquals(RecoveryAction.NONE, v2.recoveryAction)
        assertTrue(v2.allowBusinessInput)
    }

    @Test
    fun `错屏、主屏 displayId 0 或过期 displayGeneration 立即拦截后台触控`() {
        val triage = FrameHealthTriage()

        val mainScreen = triage.evaluate(baseSample(displayId = 0, targetDisplayId = 0))
        assertEquals(FrameHealthStatus.DISPLAY_TARGET_MISMATCH, mainScreen.status)
        assertEquals(DisplayErrorCodes.DISPLAY_TARGET_MISMATCH, mainScreen.errorCode)
        assertFalse(mainScreen.allowBusinessInput)

        val drifted = triage.evaluate(baseSample(displayId = 2, targetOnDisplay = false, targetDisplayId = 0))
        assertEquals(FrameHealthStatus.DISPLAY_TARGET_MISMATCH, drifted.status)
        assertEquals(DisplayErrorCodes.DISPLAY_TARGET_MISMATCH, drifted.errorCode)
        assertEquals(RecoveryAction.CONTROLLED_RECOVER, drifted.recoveryAction)
        assertFalse(drifted.allowBusinessInput)

        val staleGen = triage.evaluate(baseSample(expectedGen = 4L, observedGen = 3L))
        assertEquals(FrameHealthStatus.DISPLAY_TARGET_MISMATCH, staleGen.status)
        assertEquals(DisplayErrorCodes.DISPLAY_GENERATION_STALE, staleGen.errorCode)
        assertEquals(RecoveryAction.STOP_AND_DIAGNOSE, staleGen.recoveryAction)
        assertFalse(staleGen.allowBusinessInput)
    }

    @Test
    fun `冷启动漂移主屏允许受控拉回预算且全程禁止触控，超限后熔断停机`() {
        val triage = FrameHealthTriage(
            FrameHealthPolicy(maxRecoveryAttempts = 1, maxColdStartDriftRecoveries = 2),
        )
        val driftSample = baseSample(
            displayId = 2,
            targetOnDisplay = false,
            targetDisplayId = 0,
            inColdStartWindow = true,
        )
        val first = triage.evaluate(driftSample)
        assertEquals(RecoveryAction.CONTROLLED_RECOVER, first.recoveryAction)
        assertFalse(first.allowBusinessInput)

        val second = triage.evaluate(driftSample.copy(nowElapsedMs = 2_000L))
        assertEquals(RecoveryAction.CONTROLLED_RECOVER, second.recoveryAction)
        assertFalse(second.allowBusinessInput)

        val third = triage.evaluate(driftSample.copy(nowElapsedMs = 3_000L))
        assertEquals(RecoveryAction.STOP_AND_DIAGNOSE, third.recoveryAction)
        assertFalse(third.allowBusinessInput)
    }

    @Test
    fun `受控恢复首版上限为 1 次，超限后直接停止诊断不循环杀进程`() {
        val triage = FrameHealthTriage(
            FrameHealthPolicy(staleFrameTimeoutMs = 2_000L, maxRecoveryAttempts = 1),
        )

        // 第 1 次旧帧超时 -> 允许 1 次受控恢复
        triage.evaluate(baseSample(nowMs = 1_000L, producedSeq = 1L, lastNewFrameMs = 1_000L))
        val firstFault = triage.evaluate(baseSample(nowMs = 4_000L, producedSeq = 1L, lastNewFrameMs = 1_000L))
        assertEquals(FrameHealthStatus.CAPTURE_STALE, firstFault.status)
        assertEquals(RecoveryAction.CONTROLLED_RECOVER, firstFault.recoveryAction)
        assertEquals(1, firstFault.recoveryAttempts)

        // 恢复后再次卡死 -> 超出恢复预算，必须 STOP_AND_DIAGNOSE
        triage.evaluate(baseSample(nowMs = 5_000L, expectedGen = 4L, observedGen = 4L, producedSeq = 1L, lastNewFrameMs = 5_000L))
        val secondFault = triage.evaluate(baseSample(nowMs = 8_000L, expectedGen = 4L, observedGen = 4L, producedSeq = 1L, lastNewFrameMs = 5_000L))
        assertEquals(FrameHealthStatus.CAPTURE_STALE, secondFault.status)
        assertEquals(RecoveryAction.STOP_AND_DIAGNOSE, secondFault.recoveryAction)
        assertEquals(1, secondFault.recoveryAttempts)
        assertFalse(secondFault.allowBusinessInput)
    }

    @Test
    fun `原生 12 元组解码正确处理无帧哨兵 -1 与标志位掩码`() {
        // 无真实生产帧时 frameAgeMs == -1L，解码为 null 绝不伪造 0
        val noFrameRaw = longArrayOf(0L, 0L, -1L, 12L, 3L, 1280L, 720L, 0L, 0L, 0L, 0b100L, 0L)
        val noFrame = NativeFrameHealthMetrics.fromRawArray(noFrameRaw)
        assertEquals(0L, noFrame.producedFrameSeq)
        assertNull(noFrame.frameAgeMs)
        assertEquals(12L, noFrame.bufferReadCount)
        assertTrue(noFrame.isBlankSeeded)
        assertFalse(noFrame.isSolidWhite)

        // 纯白新帧
        val whiteRaw = longArrayOf(42L, 9_500L, 35L, 42L, 3L, 1920L, 1080L, 255L, 255L, 255L, 0b001L, 0xCAFEBABEL)
        val white = NativeFrameHealthMetrics.fromRawArray(whiteRaw)
        assertEquals(42L, white.producedFrameSeq)
        assertEquals(35L, white.frameAgeMs)
        assertTrue(white.isSolidWhite)
        assertFalse(white.isSolidBlack)
        assertEquals(0xCAFEBABEL, white.contentHash)
    }

    @Test
    fun `单张纯黑过渡帧容忍，持续递增纯黑帧拦截且不误标白屏`() {
        val triage = FrameHealthTriage(
            FrameHealthPolicy(solidWhiteMinFrames = 3, solidWhitePersistMs = 2_000L, maxRecoveryAttempts = 1),
        )
        val first = triage.evaluate(
            baseSample(nowMs = 1_000L, producedSeq = 1L, lastNewFrameMs = 990L, solidBlack = true, lumaMin = 0, lumaMax = 0, lumaMean = 0),
        )
        assertEquals(FrameHealthStatus.SINGLE_SOLID_TOLERATED, first.status)
        assertNull(first.errorCode)

        triage.evaluate(
            baseSample(nowMs = 2_000L, producedSeq = 2L, lastNewFrameMs = 1_990L, solidBlack = true, lumaMin = 0, lumaMax = 0, lumaMean = 0),
        )
        val third = triage.evaluate(
            baseSample(nowMs = 3_500L, producedSeq = 3L, lastNewFrameMs = 3_490L, solidBlack = true, lumaMin = 0, lumaMax = 0, lumaMean = 0),
        )
        assertEquals(FrameHealthStatus.CAPTURE_STALE, third.status)
        assertEquals(DisplayErrorCodes.CAPTURE_STALE, third.errorCode)
        assertFalse(third.allowBusinessInput)
    }

    @After
    fun resetStaleFrameGuard() {
        StaleFrameGuard.resetForTest()
    }

    @Test
    fun `05-02 expectedDisplayGeneration 失配经 onVerdict 触发并阻断 DriverClass 虚拟屏业务输入`() {
        val triage = FrameHealthTriage()
        val verdicts = mutableListOf<FrameHealthVerdict>()

        // 正常同代允许业务输入
        StaleFrameGuard.evaluateSampleForTest(
            triage = triage,
            sample = baseSample(nowMs = 1_000L, expectedGen = 5L, observedGen = 5L),
            onVerdict = { verdicts += it },
        )
        assertTrue(StaleFrameGuard.isBusinessInputAllowed())

        // 本轮绑定代次 5 与观测代次 6 失配 -> onVerdict 触发且 isBusinessInputAllowed 置 false
        val mismatch = StaleFrameGuard.evaluateSampleForTest(
            triage = triage,
            sample = baseSample(nowMs = 2_000L, expectedGen = 5L, observedGen = 6L),
            onVerdict = { verdicts += it },
        )
        assertEquals(FrameHealthStatus.DISPLAY_TARGET_MISMATCH, mismatch.status)
        assertEquals(2, verdicts.size)
        assertFalse(StaleFrameGuard.isBusinessInputAllowed())

        // DriverClass 虚拟屏业务输入必须立刻被阻断返回 false，而停机后门禁恢复放行
        assertFalse(DriverClass.touchDown(100, 100, 0, 2))
        assertFalse(DriverClass.touchMove(120, 100, 0, 2))
        assertFalse(DriverClass.keyDown(4, 2))

        StaleFrameGuard.stop()
        assertTrue(StaleFrameGuard.isBusinessInputAllowed())
    }

    @Test
    fun `05-02 连续 start 或 stop 后紧接 start 时旧协程 finally 绝不清空新会话 guardActive`() = kotlinx.coroutines.runBlocking {
        // 1. Run 1 启动后未满 500ms 即直接重启 Run 2（模拟自然结束 500ms 内二次起跑）
        StaleFrameGuard.start(
            isRunActive = { true },
            expectedDisplayGeneration = { 1L },
            targetPackageProvider = { null },
        )
        val firstJob = StaleFrameGuard.currentJobForTest()!!
        StaleFrameGuard.start(
            isRunActive = { true },
            expectedDisplayGeneration = { 2L },
            targetPackageProvider = { null },
        )
        val secondJob = StaleFrameGuard.currentJobForTest()!!
        // 显式等待旧协程完全跑完 finally 块
        firstJob.join()

        assertTrue("旧协程 finally 不得将新会话 guardActive 覆盖为 false", StaleFrameGuard.isGuardActiveForTest())
        val triage = FrameHealthTriage()
        StaleFrameGuard.applySampleWithoutTouchingGuardForTest(
            triage = triage,
            sample = baseSample(nowMs = 2_000L, expectedGen = 2L, observedGen = 3L),
        )
        assertFalse(
            "新会话 guardActive 保持为 true，过期帧必须继续阻断业务输入",
            StaleFrameGuard.isBusinessInputAllowed(),
        )

        // 2. stop() 后立刻再次 start()，等待 secondJob 的 finally 执行后，Run 3 仍须保持 guardActive=true
        StaleFrameGuard.stop()
        StaleFrameGuard.start(
            isRunActive = { true },
            expectedDisplayGeneration = { 3L },
            targetPackageProvider = { null },
        )
        val thirdJob = StaleFrameGuard.currentJobForTest()!!
        secondJob.join()

        assertTrue("stop+start 后旧协程 finally 不得清空新会话 guardActive", StaleFrameGuard.isGuardActiveForTest())
        StaleFrameGuard.applySampleWithoutTouchingGuardForTest(
            triage = triage,
            sample = baseSample(nowMs = 3_000L, expectedGen = 3L, observedGen = 4L),
        )
        assertFalse(StaleFrameGuard.isBusinessInputAllowed())

        // 3. 最终 stop() 退出并清理协程
        StaleFrameGuard.stop()
        thirdJob.join()
        assertFalse(StaleFrameGuard.isGuardActiveForTest())
        assertTrue(StaleFrameGuard.isBusinessInputAllowed())
    }

    @Test
    fun `冷启动开屏 5s 至 20s 连续白屏不误杀，超长异常白屏仍可靠熔断`() {
        val triage = FrameHealthTriage(
            FrameHealthPolicy(
                solidWhiteMinFrames = 3,
                solidWhitePersistMs = 5_000L,
                coldStartSolidWhitePersistMs = 28_000L,
                maxRecoveryAttempts = 1,
            ),
        )

        // 冷启动窗口内：连续纯白新帧持续 5s、12s、20s 均宽限为 SINGLE_SOLID_TOLERATED，不触发熔断
        val w1 = triage.evaluate(
            baseSample(nowMs = 1_000L, producedSeq = 1L, lastNewFrameMs = 990L, solidWhite = true, lumaMin = 255, lumaMax = 255, lumaMean = 255, inColdStartWindow = true),
        )
        assertEquals(FrameHealthStatus.SINGLE_SOLID_TOLERATED, w1.status)
        assertEquals(RecoveryAction.NONE, w1.recoveryAction)

        val w2 = triage.evaluate(
            baseSample(nowMs = 7_000L, producedSeq = 2L, lastNewFrameMs = 6_990L, solidWhite = true, lumaMin = 255, lumaMax = 255, lumaMean = 255, inColdStartWindow = true),
        )
        assertEquals(FrameHealthStatus.SINGLE_SOLID_TOLERATED, w2.status)
        assertEquals(RecoveryAction.NONE, w2.recoveryAction)

        val w3 = triage.evaluate(
            baseSample(nowMs = 21_000L, producedSeq = 3L, lastNewFrameMs = 20_990L, solidWhite = true, lumaMin = 255, lumaMax = 255, lumaMean = 255, inColdStartWindow = true),
        )
        assertEquals(FrameHealthStatus.SINGLE_SOLID_TOLERATED, w3.status)
        assertNull(w3.errorCode)
        assertEquals(RecoveryAction.NONE, w3.recoveryAction)

        // 超过冷启动 28s 阈值后仍持续纯白：先受控恢复，再 STOP_AND_DIAGNOSE 可靠熔断
        val trip1 = triage.evaluate(
            baseSample(nowMs = 29_500L, producedSeq = 4L, lastNewFrameMs = 29_490L, solidWhite = true, lumaMin = 255, lumaMax = 255, lumaMean = 255, inColdStartWindow = true),
        )
        assertEquals(FrameHealthStatus.FRAME_WHITE_PERSISTENT, trip1.status)
        assertEquals(DisplayErrorCodes.FRAME_WHITE_PERSISTENT, trip1.errorCode)
        assertEquals(RecoveryAction.CONTROLLED_RECOVER, trip1.recoveryAction)

        val trip2 = triage.evaluate(
            baseSample(nowMs = 30_000L, producedSeq = 5L, lastNewFrameMs = 29_990L, solidWhite = true, lumaMin = 255, lumaMax = 255, lumaMean = 255, inColdStartWindow = true),
        )
        assertEquals(FrameHealthStatus.FRAME_WHITE_PERSISTENT, trip2.status)
        assertEquals(RecoveryAction.STOP_AND_DIAGNOSE, trip2.recoveryAction)
    }

    @Test
    fun `StaleFrameGuard start_app 宽限窗口在 30s 内生效并按时过期`() {
        StaleFrameGuard.resetForTest()
        assertFalse(StaleFrameGuard.isWithinColdStartAppLaunchWindow(10_000L))

        StaleFrameGuard.markAppLaunchStarted(10_000L)
        assertTrue(StaleFrameGuard.isWithinColdStartAppLaunchWindow(10_000L))
        assertTrue(StaleFrameGuard.isWithinColdStartAppLaunchWindow(35_000L))
        assertFalse(StaleFrameGuard.isWithinColdStartAppLaunchWindow(40_000L))
    }

    @Test
    fun `冷启动窗口内第 3 步静态帧龄享受冷启动宽限，8s 至 20s 不早熔断，超过 28s 仍可靠熔断`() {
        val triage = FrameHealthTriage(
            FrameHealthPolicy(
                staleFrameTimeoutMs = 8_000L,
                coldStartStaleFrameTimeoutMs = 28_000L,
                coldStartSolidWhitePersistMs = 28_000L,
                maxRecoveryAttempts = 1,
            ),
        )

        // 首帧到达（模拟 API 30 进游前 10s 产出 213 帧纯白后停滞）
        val baseline = triage.evaluate(
            baseSample(
                nowMs = 10_000L,
                producedSeq = 213L,
                lastNewFrameMs = 10_000L,
                readCount = 1L,
                solidWhite = true,
                lumaMin = 255,
                lumaMax = 255,
                lumaMean = 255,
                inColdStartWindow = true,
            ),
        )
        assertEquals(FrameHealthStatus.SINGLE_SOLID_TOLERATED, baseline.status)
        assertEquals(RecoveryAction.NONE, baseline.recoveryAction)

        // 停滞 9.6s 与 20s 仍在冷启动 28s 宽限内，绝不在 8s 早触发 CAPTURE_STALE
        val at9600ms = triage.evaluate(
            baseSample(
                nowMs = 19_600L,
                producedSeq = 213L,
                lastNewFrameMs = 10_000L,
                readCount = 12L,
                solidWhite = true,
                lumaMin = 255,
                lumaMax = 255,
                lumaMean = 255,
                inColdStartWindow = true,
            ),
        )
        assertEquals(FrameHealthStatus.SINGLE_SOLID_TOLERATED, at9600ms.status)
        assertNull(at9600ms.errorCode)
        assertEquals(RecoveryAction.NONE, at9600ms.recoveryAction)

        val at20s = triage.evaluate(
            baseSample(
                nowMs = 30_000L,
                producedSeq = 213L,
                lastNewFrameMs = 10_000L,
                readCount = 24L,
                solidWhite = true,
                lumaMin = 255,
                lumaMax = 255,
                lumaMean = 255,
                inColdStartWindow = true,
            ),
        )
        assertEquals(FrameHealthStatus.SINGLE_SOLID_TOLERATED, at20s.status)
        assertEquals(RecoveryAction.NONE, at20s.recoveryAction)

        // 超过冷启动 28s 宽限后，先发 CONTROLLED_RECOVER 再发 STOP_AND_DIAGNOSE 可靠熔断
        val recover = triage.evaluate(
            baseSample(
                nowMs = 38_500L,
                producedSeq = 213L,
                lastNewFrameMs = 10_000L,
                readCount = 35L,
                solidWhite = true,
                lumaMin = 255,
                lumaMax = 255,
                lumaMean = 255,
                inColdStartWindow = true,
            ),
        )
        assertEquals(FrameHealthStatus.CAPTURE_STALE, recover.status)
        assertEquals(DisplayErrorCodes.CAPTURE_STALE, recover.errorCode)
        assertEquals(RecoveryAction.CONTROLLED_RECOVER, recover.recoveryAction)

        val stop = triage.evaluate(
            baseSample(
                nowMs = 39_000L,
                producedSeq = 213L,
                lastNewFrameMs = 10_000L,
                readCount = 36L,
                solidWhite = true,
                lumaMin = 255,
                lumaMax = 255,
                lumaMean = 255,
                inColdStartWindow = true,
            ),
        )
        assertEquals(FrameHealthStatus.CAPTURE_STALE, stop.status)
        assertEquals(RecoveryAction.STOP_AND_DIAGNOSE, stop.recoveryAction)
    }

    @Test
    fun `SINGLE_SOLID_TOLERATED 期间缩短 StaleFrameGuard 复检间隔至 80ms，其余状态保持 500ms`() {
        assertEquals(
            StaleFrameGuard.TRANSIENT_SOLID_RECHECK_MS,
            StaleFrameGuard.nextTickDelayMs(FrameHealthStatus.SINGLE_SOLID_TOLERATED),
        )
        assertEquals(StaleFrameGuard.TICK_MS, StaleFrameGuard.nextTickDelayMs(null))
        assertEquals(StaleFrameGuard.TICK_MS, StaleFrameGuard.nextTickDelayMs(FrameHealthStatus.OK))
        assertEquals(StaleFrameGuard.TICK_MS, StaleFrameGuard.nextTickDelayMs(FrameHealthStatus.LOADING_STATIC))
        assertEquals(StaleFrameGuard.TICK_MS, StaleFrameGuard.nextTickDelayMs(FrameHealthStatus.CAPTURE_STALE))
        assertEquals(StaleFrameGuard.TICK_MS, StaleFrameGuard.nextTickDelayMs(FrameHealthStatus.FRAME_WHITE_PERSISTENT))
        assertEquals(StaleFrameGuard.TICK_MS, StaleFrameGuard.nextTickDelayMs(FrameHealthStatus.DISPLAY_TARGET_MISMATCH))
    }
}
