package com.aliothmoon.maafw.runner

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * [AppRelaunchRecoveryGuard] 全路径 Shift-Left 单测：
 * 覆盖四类故障分流、主屏/敏感页/冷启动/权限/非重入硬护栏、预算 1..2 上限、90s 冷却、
 * VD 重建判定、可重入任务白名单/黑名单以及敏感页与游戏重启词条识别。
 */
class AppRelaunchRecoveryGuardTest {

    private fun baseInput(
        enabled: Boolean = true,
        maxAttempts: Int = 2,
        cooldownMs: Long = AppRelaunchRecoveryGuard.DEFAULT_COOLDOWN_MS,
        nowElapsedMs: Long = 200_000L,
        displayId: Int = 66,
        userCancelled: Boolean = false,
        sensitiveScreenActive: Boolean = false,
        inColdStartWindow: Boolean = false,
        securityExceptionOrShizukuLost: Boolean = false,
        watchdogAppDied: Boolean = false,
        taskReportedGameRestarted: Boolean = false,
        l1ToL3CircuitBroken: Boolean = false,
        consecutiveDirectDrops: Int = 0,
        needsVirtualDisplayRecreate: Boolean = false,
        staleFrameBlocked: Boolean = false,
        taskReentrant: Boolean = true,
        allowUnexpectedTaskFailure: Boolean = false,
        taskFailedUnexpectedly: Boolean = false,
        resetAttemptsOnRecovery: Boolean = false,
        healthyRunResetThresholdMs: Long = AppRelaunchRecoveryGuard.DEFAULT_HEALTHY_RUN_RESET_MS,
    ): L4RelaunchInput = L4RelaunchInput(
        enabled = enabled,
        maxAttempts = maxAttempts,
        cooldownMs = cooldownMs,
        nowElapsedMs = nowElapsedMs,
        displayId = displayId,
        userCancelled = userCancelled,
        sensitiveScreenActive = sensitiveScreenActive,
        inColdStartWindow = inColdStartWindow,
        securityExceptionOrShizukuLost = securityExceptionOrShizukuLost,
        watchdogAppDied = watchdogAppDied,
        taskReportedGameRestarted = taskReportedGameRestarted,
        l1ToL3CircuitBroken = l1ToL3CircuitBroken,
        consecutiveDirectDrops = consecutiveDirectDrops,
        needsVirtualDisplayRecreate = needsVirtualDisplayRecreate,
        staleFrameBlocked = staleFrameBlocked,
        taskReentrant = taskReentrant,
        allowUnexpectedTaskFailure = allowUnexpectedTaskFailure,
        taskFailedUnexpectedly = taskFailedUnexpectedly,
        resetAttemptsOnRecovery = resetAttemptsOnRecovery,
        healthyRunResetThresholdMs = healthyRunResetThresholdMs,
    )

    @Test
    fun `priority guard rails reject disabled, user cancel, primary display, sensitive screen, permission, cold start and non-reentrant`() {
        val guard = AppRelaunchRecoveryGuard()

        val disabled = guard.evaluate(baseInput(enabled = false, watchdogAppDied = true))
        assertEquals(L4RelaunchDecisionKind.DENY_DISABLED, disabled.kind)
        assertFalse(disabled.shouldRelaunch)
        assertFalse(disabled.shouldRecreateVd)

        val cancelled = guard.evaluate(baseInput(userCancelled = true, watchdogAppDied = true))
        assertEquals(L4RelaunchDecisionKind.DENY_CATEGORY_INELIGIBLE, cancelled.kind)
        assertEquals(RecoveryFailureCategory.USER_OR_SENSITIVE_GUARD_BLOCK, cancelled.category)
        assertFalse(cancelled.shouldRelaunch)

        for (badDisplayId in listOf(0, -1, -5)) {
            val primary = guard.evaluate(baseInput(displayId = badDisplayId, watchdogAppDied = true))
            assertEquals(L4RelaunchDecisionKind.DENY_PRIMARY_DISPLAY, primary.kind)
            assertFalse(primary.shouldRelaunch)
        }

        val sensitive = guard.evaluate(baseInput(sensitiveScreenActive = true, l1ToL3CircuitBroken = true))
        assertEquals(L4RelaunchDecisionKind.DENY_SENSITIVE_SCREEN, sensitive.kind)
        assertEquals(RecoveryFailureCategory.USER_OR_SENSITIVE_GUARD_BLOCK, sensitive.category)
        assertFalse(sensitive.shouldRelaunch)

        val perm = guard.evaluate(baseInput(securityExceptionOrShizukuLost = true, l1ToL3CircuitBroken = true))
        assertEquals(L4RelaunchDecisionKind.DENY_CATEGORY_INELIGIBLE, perm.kind)
        assertEquals(RecoveryFailureCategory.PERMISSION_OR_SHIZUKU_FAILURE, perm.category)
        assertFalse(perm.shouldRelaunch)

        val coldStart = guard.evaluate(baseInput(inColdStartWindow = true, watchdogAppDied = true))
        assertEquals(L4RelaunchDecisionKind.DENY_COLD_START_WINDOW, coldStart.kind)
        assertFalse(coldStart.shouldRelaunch)

        val nonReentrant = guard.evaluate(baseInput(taskReentrant = false, watchdogAppDied = true))
        assertEquals(L4RelaunchDecisionKind.DENY_NON_REENTRANT_TASK, nonReentrant.kind)
        assertFalse(nonReentrant.shouldRelaunch)
    }

    @Test
    fun `genuine failure cross-validation distinguishes transient failures from actionable faults and chooses VD recreate`() {
        val guard = AppRelaunchRecoveryGuard()

        // 偶发失败 / 单独 4 次丢弃 / 单独 5 次丢弃无卡帧或重建标记 -> 归类 TRANSIENT_OR_NORMAL_FAILURE
        val none = guard.evaluate(baseInput())
        assertEquals(L4RelaunchDecisionKind.DENY_CATEGORY_INELIGIBLE, none.kind)
        assertEquals(RecoveryFailureCategory.TRANSIENT_OR_NORMAL_FAILURE, none.category)

        val fourDropsWithStale = guard.evaluate(baseInput(consecutiveDirectDrops = 4, staleFrameBlocked = true))
        assertEquals(L4RelaunchDecisionKind.DENY_CATEGORY_INELIGIBLE, fourDropsWithStale.kind)
        assertEquals(RecoveryFailureCategory.TRANSIENT_OR_NORMAL_FAILURE, fourDropsWithStale.category)

        val fiveDropsAlone = guard.evaluate(baseInput(consecutiveDirectDrops = 5))
        assertEquals(L4RelaunchDecisionKind.DENY_CATEGORY_INELIGIBLE, fiveDropsAlone.kind)
        assertEquals(RecoveryFailureCategory.TRANSIENT_OR_NORMAL_FAILURE, fiveDropsAlone.category)

        // 1) watchdogAppDied -> ALLOW_RELAUNCH_SAME_VD
        val died = guard.evaluate(baseInput(watchdogAppDied = true))
        assertEquals(L4RelaunchDecisionKind.ALLOW_RELAUNCH_SAME_VD, died.kind)
        assertEquals(RecoveryFailureCategory.GENUINE_GAME_OR_INPUT_FAILURE, died.category)
        assertTrue(died.shouldRelaunch)
        assertFalse(died.shouldRecreateVd)
        assertEquals(1, died.attemptNumber)
        assertEquals(1, died.remainingBudget)

        // 2) taskReportedGameRestarted -> ALLOW_RELAUNCH_SAME_VD
        val restarted = guard.evaluate(baseInput(taskReportedGameRestarted = true))
        assertEquals(L4RelaunchDecisionKind.ALLOW_RELAUNCH_SAME_VD, restarted.kind)
        assertTrue(restarted.shouldRelaunch)
        assertFalse(restarted.shouldRecreateVd)

        // 3) l1ToL3CircuitBroken + needsVirtualDisplayRecreate -> ALLOW_RELAUNCH_RECREATE_VD
        val brokenWithRecreate = guard.evaluate(
            baseInput(l1ToL3CircuitBroken = true, needsVirtualDisplayRecreate = true),
        )
        assertEquals(L4RelaunchDecisionKind.ALLOW_RELAUNCH_RECREATE_VD, brokenWithRecreate.kind)
        assertTrue(brokenWithRecreate.shouldRelaunch)
        assertTrue(brokenWithRecreate.shouldRecreateVd)

        // 4) consecutiveDirectDrops >= 5 && staleFrameBlocked -> ALLOW_RELAUNCH_RECREATE_VD
        val dropsWithStale = guard.evaluate(
            baseInput(consecutiveDirectDrops = 5, staleFrameBlocked = true),
        )
        assertEquals(L4RelaunchDecisionKind.ALLOW_RELAUNCH_RECREATE_VD, dropsWithStale.kind)
        assertTrue(dropsWithStale.shouldRelaunch)
        assertTrue(dropsWithStale.shouldRecreateVd)
    }

    @Test
    fun `budget clamping 1 to 5, 90s cooldown enforcement and resetForNewRun behave deterministically`() {
        val guard = AppRelaunchRecoveryGuard()
        assertEquals(0, guard.attemptsUsed)
        assertEquals(-1L, guard.lastRecoveryResumedElapsedMs)
        assertEquals("", guard.lastReason)

        // maxAttempts=0 钳制到 MIN_BUDGET(1)
        val firstWithZeroCap = guard.evaluate(baseInput(maxAttempts = 0, nowElapsedMs = 100_000L, watchdogAppDied = true))
        assertEquals(L4RelaunchDecisionKind.ALLOW_RELAUNCH_SAME_VD, firstWithZeroCap.kind)
        assertEquals(1, firstWithZeroCap.attemptNumber)
        assertEquals(0, firstWithZeroCap.remainingBudget)

        guard.recordRelaunchExecuted(100_000L, firstWithZeroCap.reason)
        assertEquals(1, guard.attemptsUsed)
        assertEquals(100_000L, guard.lastRelaunchElapsedMs)
        assertEquals("watchdog_app_died", guard.lastReason)

        // maxAttempts=1 预算耗尽
        val exhaustedAt1 = guard.evaluate(baseInput(maxAttempts = 1, nowElapsedMs = 300_000L, watchdogAppDied = true))
        assertEquals(L4RelaunchDecisionKind.DENY_BUDGET_EXHAUSTED, exhaustedAt1.kind)
        assertEquals(0, exhaustedAt1.remainingBudget)

        // 90s 冷却期内拦截
        val cooling = guard.evaluate(baseInput(maxAttempts = 5, nowElapsedMs = 189_999L, l1ToL3CircuitBroken = true))
        assertEquals(L4RelaunchDecisionKind.DENY_COOLDOWN_ACTIVE, cooling.kind)
        assertEquals(4, cooling.remainingBudget)
        assertFalse(cooling.shouldRelaunch)

        // 依次用满 MAX_BUDGET(5)：第 2..5 次均按冷却放行
        var now = 190_000L
        for (attempt in 2..5) {
            val allowed = guard.evaluate(baseInput(maxAttempts = 10, nowElapsedMs = now, l1ToL3CircuitBroken = true))
            assertEquals(L4RelaunchDecisionKind.ALLOW_RELAUNCH_SAME_VD, allowed.kind)
            assertEquals(attempt, allowed.attemptNumber)
            assertEquals(5 - attempt, allowed.remainingBudget)
            guard.recordRelaunchExecuted(now, allowed.reason)
            now += 90_000L
        }
        assertEquals(5, guard.attemptsUsed)

        // 第 6 次即便冷却已过且传入 maxAttempts=10，仍被硬上限 MAX_BUDGET(5) 拦截
        val exhaustedAt5 = guard.evaluate(baseInput(maxAttempts = 10, nowElapsedMs = now, watchdogAppDied = true))
        assertEquals(L4RelaunchDecisionKind.DENY_BUDGET_EXHAUSTED, exhaustedAt5.kind)
        assertEquals(0, exhaustedAt5.remainingBudget)

        // resetForNewRun 清零后重新获得完整预算与无冷却态
        guard.resetForNewRun()
        assertEquals(0, guard.attemptsUsed)
        assertEquals(-1L, guard.lastRelaunchElapsedMs)
        assertEquals(-1L, guard.lastRecoveryResumedElapsedMs)
        assertEquals("", guard.lastReason)
        val afterReset = guard.evaluate(baseInput(maxAttempts = 2, nowElapsedMs = now + 1_000L, watchdogAppDied = true))
        assertEquals(L4RelaunchDecisionKind.ALLOW_RELAUNCH_SAME_VD, afterReset.kind)
        assertEquals(1, afterReset.attemptNumber)
        assertEquals(1, afterReset.remainingBudget)
    }

    @Test
    fun `allowUnexpectedTaskFailure toggle and recovery attempt reset policies enforce cooldown anti-flap`() {
        // 1. allowUnexpectedTaskFailure 关闭时拒绝普通意外失败；开启时放行并归类 UNEXPECTED_TASK_FAILURE
        val unexpectedGuard = AppRelaunchRecoveryGuard()
        val deniedOff = unexpectedGuard.evaluate(
            baseInput(enabled = true, allowUnexpectedTaskFailure = false, taskFailedUnexpectedly = true),
        )
        assertEquals(L4RelaunchDecisionKind.DENY_CATEGORY_INELIGIBLE, deniedOff.kind)
        assertEquals(RecoveryFailureCategory.TRANSIENT_OR_NORMAL_FAILURE, deniedOff.category)

        val allowedOn = unexpectedGuard.evaluate(
            baseInput(enabled = false, allowUnexpectedTaskFailure = true, taskFailedUnexpectedly = true),
        )
        assertEquals(L4RelaunchDecisionKind.ALLOW_RELAUNCH_SAME_VD, allowedOn.kind)
        assertEquals(RecoveryFailureCategory.UNEXPECTED_TASK_FAILURE, allowedOn.category)
        assertTrue(allowedOn.shouldRelaunch)

        // 即使仅开启 allowUnexpectedTaskFailure，主屏/敏感页/权限/非重入硬护栏仍一票否决
        val unexpectedPrimaryBlocked = unexpectedGuard.evaluate(
            baseInput(enabled = false, allowUnexpectedTaskFailure = true, taskFailedUnexpectedly = true, displayId = 0),
        )
        assertEquals(L4RelaunchDecisionKind.DENY_PRIMARY_DISPLAY, unexpectedPrimaryBlocked.kind)

        val unexpectedNonReentrantBlocked = unexpectedGuard.evaluate(
            baseInput(enabled = false, allowUnexpectedTaskFailure = true, taskFailedUnexpectedly = true, taskReentrant = false),
        )
        assertEquals(L4RelaunchDecisionKind.DENY_NON_REENTRANT_TASK, unexpectedNonReentrantBlocked.kind)

        // enabled=false 且 allowUnexpectedTaskFailure=true 但仅命中 genuineFailure（非 taskFailedUnexpectedly）-> 不放行
        val genuineOnlyWhenMainDisabled = unexpectedGuard.evaluate(
            baseInput(enabled = false, allowUnexpectedTaskFailure = true, watchdogAppDied = true, taskFailedUnexpectedly = false),
        )
        assertEquals(L4RelaunchDecisionKind.DENY_CATEGORY_INELIGIBLE, genuineOnlyWhenMainDisabled.kind)

        // 2. 恢复后 60s 内秒失败不重置次数，满 60s 稳定运行自动重置次数
        val healthyResetGuard = AppRelaunchRecoveryGuard()
        healthyResetGuard.recordRelaunchExecuted(100_000L, "watchdog_app_died")
        healthyResetGuard.recordRecoveryResumed(120_000L)
        assertEquals(120_000L, healthyResetGuard.lastRecoveryResumedElapsedMs)

        // 恢复后 59_999ms 失败（未满 60s）且预算=1 -> 不重置，仍 DENY_BUDGET_EXHAUSTED
        val tooSoonFail = healthyResetGuard.evaluate(
            baseInput(
                maxAttempts = 1,
                nowElapsedMs = 179_999L,
                watchdogAppDied = true,
                resetAttemptsOnRecovery = true,
            ),
        )
        assertEquals(L4RelaunchDecisionKind.DENY_BUDGET_EXHAUSTED, tooSoonFail.kind)
        assertEquals(1, healthyResetGuard.attemptsUsed)

        // 恢复后满 60_000ms（t=180_000ms）-> attemptsUsed 归 0，但距上次重启(100_000ms)仅 80s < 90s -> 被冷却挡住防抖
        val resetButCooling = healthyResetGuard.evaluate(
            baseInput(
                maxAttempts = 1,
                nowElapsedMs = 180_000L,
                watchdogAppDied = true,
                resetAttemptsOnRecovery = true,
            ),
        )
        assertEquals(0, healthyResetGuard.attemptsUsed)
        assertEquals(-1L, healthyResetGuard.lastRecoveryResumedElapsedMs)
        assertEquals(L4RelaunchDecisionKind.DENY_COOLDOWN_ACTIVE, resetButCooling.kind)

        // 满 90s 冷却（t=190_000ms）-> 以全新预算 attemptNumber=1 放行
        val resetAndReady = healthyResetGuard.evaluate(
            baseInput(
                maxAttempts = 1,
                nowElapsedMs = 190_000L,
                watchdogAppDied = true,
                resetAttemptsOnRecovery = true,
            ),
        )
        assertEquals(L4RelaunchDecisionKind.ALLOW_RELAUNCH_SAME_VD, resetAndReady.kind)
        assertEquals(1, resetAndReady.attemptNumber)
        assertEquals(0, resetAndReady.remainingBudget)

        // 3. 短任务 SUCCEEDED 调用 recordRecoveredTaskSucceeded() 归零次数，但保留 90s 冷却防抖
        val shortTaskGuard = AppRelaunchRecoveryGuard()
        shortTaskGuard.recordRelaunchExecuted(200_000L, "watchdog_app_died")
        shortTaskGuard.recordRecoveryResumed(210_000L)
        shortTaskGuard.recordRecoveredTaskSucceeded()
        assertEquals(0, shortTaskGuard.attemptsUsed)
        assertEquals(-1L, shortTaskGuard.lastRecoveryResumedElapsedMs)
        assertEquals(200_000L, shortTaskGuard.lastRelaunchElapsedMs)

        // 距上次重启仅 30s -> 虽预算已归零，仍被 90s 冷却拦截
        val shortTaskCooldown = shortTaskGuard.evaluate(
            baseInput(maxAttempts = 1, nowElapsedMs = 230_000L, watchdogAppDied = true),
        )
        assertEquals(L4RelaunchDecisionKind.DENY_COOLDOWN_ACTIVE, shortTaskCooldown.kind)
        assertEquals(1, shortTaskCooldown.remainingBudget)

        // 满 90s 后以 attemptNumber=1 放行
        val shortTaskAfterCooldown = shortTaskGuard.evaluate(
            baseInput(maxAttempts = 1, nowElapsedMs = 290_000L, watchdogAppDied = true),
        )
        assertEquals(L4RelaunchDecisionKind.ALLOW_RELAUNCH_SAME_VD, shortTaskAfterCooldown.kind)
        assertEquals(1, shortTaskAfterCooldown.attemptNumber)
    }

    @Test
    fun `isTaskReentrant allows idempotent loops and strictly excludes destructive or spending tasks`() {
        val allowed = listOf(
            "PetitStartApp",
            "PetitStartGame",
            "PetitAutoRecovery",
            "PetitFixedFishing",
            "PetitCoastalFishing",
            "PetitRiverFishing",
            "PetitInlandLakeFishing",
            "PetitBazaarBridgeFishing",
            "PetitSixPondFishing",
            "PetitAutoReel",
            "PetitAutoWoodcutting",
            "PetitAutoFlowerPicking",
            "PetitCoastalPickup",
            "PetitExplorationAssist",
            "PetitAutoPickup",
            "PetitAutoBugCatch",
            "PetitAutoTongs",
            "PetitClaimMail",
            "PetitClaimEvents",
            "PetitClaimFootprints",
            "PetitClaimEncyclopedia",
            "PetitAlbumSync",
            "PetitClaimBazaarDaily",
            "PetitDailyFriendChat",
            "PetitNpcChat",
        )
        for (name in allowed) {
            assertTrue("Expected reentrant task $name", AppRelaunchRecoveryGuard.isTaskReentrant(name))
        }

        val excluded = listOf(
            "",
            "   ",
            "PetitStopApp",
            "PetitGlenSell",
            "PetitGlenSellDailyFish",
            "PetitAutoCooking",
            "PetitAssistCrafting",
            "PetitShopBulkBuy",
            "PetitStaminaResupply",
            "PetitDailyNeighbor",
            "PetitExtNpcGift",
            "PetitExtStarAnchor",
            "PetitExtYunguoCommission",
            "PetitExtCropMarket",
            "PetitOpenMeteors",
            "PetitRedeemCodes",
            "PetitPlanetBlueprintBuild",
            "PetitVisitStarCode",
            "PetitCustomSequence",
            "PetitInspectUI",
            "UnknownFutureSpendingTask",
        )
        for (name in excluded) {
            assertFalse("Expected non-reentrant task '$name'", AppRelaunchRecoveryGuard.isTaskReentrant(name))
        }
    }

    @Test
    fun `isSensitiveGuardDetail and isGameRestartedDetail accurately classify tokens without false positives`() {
        assertTrue(AppRelaunchRecoveryGuard.isSensitiveGuardDetail(null, "manual_login_guard"))
        assertTrue(AppRelaunchRecoveryGuard.isSensitiveGuardDetail(null, "manual_policy_guard"))
        assertTrue(AppRelaunchRecoveryGuard.isSensitiveGuardDetail("ManualLoginGuard", null))
        assertTrue(AppRelaunchRecoveryGuard.isSensitiveGuardDetail("ManualPolicyGuard", null))
        assertTrue(AppRelaunchRecoveryGuard.isSensitiveGuardDetail("blocked by GUARD_PAYMENT_RISK", null))
        assertTrue(AppRelaunchRecoveryGuard.isSensitiveGuardDetail("payment_risk detected", null))
        assertTrue(AppRelaunchRecoveryGuard.isSensitiveGuardDetail("""{"sensitiveGuard":true,"lastStage":"waiting_launch"}""", null))
        assertTrue(AppRelaunchRecoveryGuard.isSensitiveGuardDetail("sensitiveGuard", null))

        // 显式 "sensitiveGuard":false 绝不可误判为敏感页触发
        assertFalse(AppRelaunchRecoveryGuard.isSensitiveGuardDetail("""{"sensitiveGuard":false,"lastStage":"waiting_launch"}""", "waiting_launch"))
        assertFalse(AppRelaunchRecoveryGuard.isSensitiveGuardDetail("normal timeout", "title_start"))
        assertFalse(AppRelaunchRecoveryGuard.isSensitiveGuardDetail(null, null))

        assertTrue(AppRelaunchRecoveryGuard.isGameRestartedDetail("pond_game_restarted", null))
        assertTrue(AppRelaunchRecoveryGuard.isGameRestartedDetail("detected game_restarted on splash", null))
        assertTrue(AppRelaunchRecoveryGuard.isGameRestartedDetail("hud lost (network_relaunch_needed)", null))
        assertTrue(AppRelaunchRecoveryGuard.isGameRestartedDetail(null, "relaunch_recommended"))
        assertFalse(AppRelaunchRecoveryGuard.isGameRestartedDetail("normal finish", "completed"))
        assertFalse(AppRelaunchRecoveryGuard.isGameRestartedDetail(null, null))
    }
}
