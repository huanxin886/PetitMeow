package com.aliothmoon.maafw.runner

/**
 * L4 受控重启判定使用的五类故障归因。
 * - [GENUINE_GAME_OR_INPUT_FAILURE] 在 `enabled == true` 且满足预算、冷却与硬护栏时放行；
 * - [UNEXPECTED_TASK_FAILURE] 仅在用户显式开启 `allowUnexpectedTaskFailure` 且满足同样硬护栏与预算/冷却时放行。
 */
enum class RecoveryFailureCategory {
    GENUINE_GAME_OR_INPUT_FAILURE,
    UNEXPECTED_TASK_FAILURE,
    PERMISSION_OR_SHIZUKU_FAILURE,
    TRANSIENT_OR_NORMAL_FAILURE,
    USER_OR_SENSITIVE_GUARD_BLOCK,
}

/** L4 受控重启裁决细类（区分同屏重启、重建虚拟屏重启及各类硬护栏拦截原因）。 */
enum class L4RelaunchDecisionKind {
    ALLOW_RELAUNCH_SAME_VD,
    ALLOW_RELAUNCH_RECREATE_VD,
    DENY_DISABLED,
    DENY_CATEGORY_INELIGIBLE,
    DENY_BUDGET_EXHAUSTED,
    DENY_COOLDOWN_ACTIVE,
    DENY_COLD_START_WINDOW,
    DENY_PRIMARY_DISPLAY,
    DENY_SENSITIVE_SCREEN,
    DENY_NON_REENTRANT_TASK,
}

/** L4 受控重启评估快照输入（纯值对象，方便跨进程与纯 JVM 单测确定性裁决）。 */
data class L4RelaunchInput(
    val enabled: Boolean,
    val maxAttempts: Int,
    val cooldownMs: Long = 90_000L,
    val nowElapsedMs: Long,
    val displayId: Int,
    val userCancelled: Boolean,
    val sensitiveScreenActive: Boolean,
    val inColdStartWindow: Boolean,
    val securityExceptionOrShizukuLost: Boolean,
    val watchdogAppDied: Boolean,
    val taskReportedGameRestarted: Boolean,
    val l1ToL3CircuitBroken: Boolean,
    val consecutiveDirectDrops: Int,
    val needsVirtualDisplayRecreate: Boolean,
    val staleFrameBlocked: Boolean,
    val taskReentrant: Boolean,
    val allowUnexpectedTaskFailure: Boolean = false,
    val taskFailedUnexpectedly: Boolean = false,
    val resetAttemptsOnRecovery: Boolean = false,
    val healthyRunResetThresholdMs: Long = AppRelaunchRecoveryGuard.DEFAULT_HEALTHY_RUN_RESET_MS,
)

/** L4 受控重启裁决输出。 */
data class L4RelaunchDecision(
    val kind: L4RelaunchDecisionKind,
    val category: RecoveryFailureCategory,
    val reason: String,
    val attemptNumber: Int,
    val remainingBudget: Int,
) {
    val shouldRelaunch: Boolean
        get() = kind == L4RelaunchDecisionKind.ALLOW_RELAUNCH_SAME_VD ||
            kind == L4RelaunchDecisionKind.ALLOW_RELAUNCH_RECREATE_VD
    val shouldRecreateVd: Boolean
        get() = kind == L4RelaunchDecisionKind.ALLOW_RELAUNCH_RECREATE_VD
}

/**
 * 单轮运行内有界 L4 受控重启守卫：
 * - 严格按优先级拦截禁用态、用户取消、主屏（displayId <= 0）、登录/协议/支付敏感页、权限/Shizuku 失效、冷启动宽限窗与不可重入任务；
 * - 仅对交叉验证确凿的真实游戏崩溃/触控链路失效放行，并强制受单轮预算 [MIN_BUDGET]..[MAX_BUDGET] 与冷却窗约束；
 * - 线程安全，纯逻辑无 Android 运行期强依赖。
 */
class AppRelaunchRecoveryGuard(
    private val defaultCooldownMs: Long = DEFAULT_COOLDOWN_MS,
) {
    private val lock = Any()
    private var _attemptsUsed: Int = 0
    private var _lastRelaunchElapsedMs: Long = NO_RELAUNCH_TIMESTAMP
    private var _lastRecoveryResumedElapsedMs: Long = NO_RELAUNCH_TIMESTAMP
    private var _lastReason: String = ""

    val attemptsUsed: Int
        get() = synchronized(lock) { _attemptsUsed }

    val lastRelaunchElapsedMs: Long
        get() = synchronized(lock) { _lastRelaunchElapsedMs }

    val lastRecoveryResumedElapsedMs: Long
        get() = synchronized(lock) { _lastRecoveryResumedElapsedMs }

    val lastReason: String
        get() = synchronized(lock) { _lastReason }

    fun evaluate(input: L4RelaunchInput): L4RelaunchDecision = synchronized(lock) {
        // 1. 若恢复后的业务任务持续健康运行满阈值，先行归零已用预算（保留 lastRelaunchElapsedMs 维持 90s 冷却防抖）
        val healthyThresholdMs = maxOf(0L, input.healthyRunResetThresholdMs)
        if (input.resetAttemptsOnRecovery &&
            _attemptsUsed > 0 &&
            _lastRecoveryResumedElapsedMs >= 0L &&
            (input.nowElapsedMs - _lastRecoveryResumedElapsedMs) >= healthyThresholdMs
        ) {
            _attemptsUsed = 0
            _lastRecoveryResumedElapsedMs = NO_RELAUNCH_TIMESTAMP
        }

        val effectiveBudget = input.maxAttempts.coerceIn(MIN_BUDGET, MAX_BUDGET)
        val used = _attemptsUsed
        val remaining = (effectiveBudget - used).coerceAtLeast(0)
        val category = classifyCategory(input)

        if (!input.enabled && !input.allowUnexpectedTaskFailure) {
            return@synchronized L4RelaunchDecision(
                kind = L4RelaunchDecisionKind.DENY_DISABLED,
                category = category,
                reason = "l4_relaunch_disabled",
                attemptNumber = used,
                remainingBudget = remaining,
            )
        }
        if (input.userCancelled) {
            return@synchronized L4RelaunchDecision(
                kind = L4RelaunchDecisionKind.DENY_CATEGORY_INELIGIBLE,
                category = RecoveryFailureCategory.USER_OR_SENSITIVE_GUARD_BLOCK,
                reason = "user_cancelled",
                attemptNumber = used,
                remainingBudget = remaining,
            )
        }
        if (input.displayId <= 0) {
            return@synchronized L4RelaunchDecision(
                kind = L4RelaunchDecisionKind.DENY_PRIMARY_DISPLAY,
                category = category,
                reason = "primary_display_forbidden",
                attemptNumber = used,
                remainingBudget = remaining,
            )
        }
        if (input.sensitiveScreenActive) {
            return@synchronized L4RelaunchDecision(
                kind = L4RelaunchDecisionKind.DENY_SENSITIVE_SCREEN,
                category = RecoveryFailureCategory.USER_OR_SENSITIVE_GUARD_BLOCK,
                reason = "sensitive_screen_active",
                attemptNumber = used,
                remainingBudget = remaining,
            )
        }
        if (input.securityExceptionOrShizukuLost) {
            return@synchronized L4RelaunchDecision(
                kind = L4RelaunchDecisionKind.DENY_CATEGORY_INELIGIBLE,
                category = RecoveryFailureCategory.PERMISSION_OR_SHIZUKU_FAILURE,
                reason = "permission_or_shizuku_failure",
                attemptNumber = used,
                remainingBudget = remaining,
            )
        }
        if (input.inColdStartWindow) {
            return@synchronized L4RelaunchDecision(
                kind = L4RelaunchDecisionKind.DENY_COLD_START_WINDOW,
                category = category,
                reason = "cold_start_window_active",
                attemptNumber = used,
                remainingBudget = remaining,
            )
        }
        if (!input.taskReentrant) {
            return@synchronized L4RelaunchDecision(
                kind = L4RelaunchDecisionKind.DENY_NON_REENTRANT_TASK,
                category = category,
                reason = "non_reentrant_task",
                attemptNumber = used,
                remainingBudget = remaining,
            )
        }

        val genuineFailure = isGenuineFailure(input)
        val allowedByGenuine = input.enabled && genuineFailure
        val allowedByUnexpected = input.allowUnexpectedTaskFailure && input.taskFailedUnexpectedly
        if (!allowedByGenuine && !allowedByUnexpected) {
            return@synchronized L4RelaunchDecision(
                kind = L4RelaunchDecisionKind.DENY_CATEGORY_INELIGIBLE,
                category = RecoveryFailureCategory.TRANSIENT_OR_NORMAL_FAILURE,
                reason = "transient_or_normal_failure",
                attemptNumber = used,
                remainingBudget = remaining,
            )
        }
        val effectiveCategory = if (genuineFailure) {
            RecoveryFailureCategory.GENUINE_GAME_OR_INPUT_FAILURE
        } else {
            RecoveryFailureCategory.UNEXPECTED_TASK_FAILURE
        }

        if (used >= effectiveBudget) {
            return@synchronized L4RelaunchDecision(
                kind = L4RelaunchDecisionKind.DENY_BUDGET_EXHAUSTED,
                category = effectiveCategory,
                reason = "l4_budget_exhausted",
                attemptNumber = used,
                remainingBudget = 0,
            )
        }
        val effectiveCooldownMs = maxOf(
            0L,
            if (input.cooldownMs == DEFAULT_COOLDOWN_MS) defaultCooldownMs else input.cooldownMs,
        )
        // 基于 _lastRelaunchElapsedMs >= 0 判定冷却，确保次数归零后仍维持 90s 冷却防抖
        if (_lastRelaunchElapsedMs >= 0L && (input.nowElapsedMs - _lastRelaunchElapsedMs) < effectiveCooldownMs) {
            return@synchronized L4RelaunchDecision(
                kind = L4RelaunchDecisionKind.DENY_COOLDOWN_ACTIVE,
                category = effectiveCategory,
                reason = "l4_cooldown_active",
                attemptNumber = used,
                remainingBudget = remaining,
            )
        }

        val kind = if (input.needsVirtualDisplayRecreate || input.staleFrameBlocked) {
            L4RelaunchDecisionKind.ALLOW_RELAUNCH_RECREATE_VD
        } else {
            L4RelaunchDecisionKind.ALLOW_RELAUNCH_SAME_VD
        }
        val nextAttempt = used + 1
        L4RelaunchDecision(
            kind = kind,
            category = effectiveCategory,
            reason = buildTriggerReason(input, allowedByGenuine),
            attemptNumber = nextAttempt,
            remainingBudget = (effectiveBudget - nextAttempt).coerceAtLeast(0),
        )
    }

    fun recordRelaunchExecuted(nowElapsedMs: Long, reason: String) {
        synchronized(lock) {
            _attemptsUsed += 1
            _lastRelaunchElapsedMs = nowElapsedMs
            _lastRecoveryResumedElapsedMs = NO_RELAUNCH_TIMESTAMP
            _lastReason = reason.trim().take(MAX_REASON_LENGTH)
        }
    }

    /** L4 重启且 `PetitStartGame` 就绪、被中断业务任务开始恢复运行时记录起跑时间。 */
    fun recordRecoveryResumed(nowElapsedMs: Long) {
        synchronized(lock) {
            _lastRecoveryResumedElapsedMs = nowElapsedMs
        }
    }

    /**
     * 恢复后的短任务顺利 `SUCCEEDED` 时归零已用预算并清空起跑时间；
     * 刻意保留 [lastRelaunchElapsedMs] 以维持 90s 冷却防抖，避免短任务高频震荡重启。
     */
    fun recordRecoveredTaskSucceeded() {
        synchronized(lock) {
            _attemptsUsed = 0
            _lastRecoveryResumedElapsedMs = NO_RELAUNCH_TIMESTAMP
        }
    }

    fun resetForNewRun() {
        synchronized(lock) {
            _attemptsUsed = 0
            _lastRelaunchElapsedMs = NO_RELAUNCH_TIMESTAMP
            _lastRecoveryResumedElapsedMs = NO_RELAUNCH_TIMESTAMP
            _lastReason = ""
        }
    }

    private fun isGenuineFailure(input: L4RelaunchInput): Boolean =
        input.watchdogAppDied ||
            input.taskReportedGameRestarted ||
            input.l1ToL3CircuitBroken ||
            (input.consecutiveDirectDrops >= MIN_CONSECUTIVE_DIRECT_DROPS &&
                (input.staleFrameBlocked || input.needsVirtualDisplayRecreate))

    private fun classifyCategory(input: L4RelaunchInput): RecoveryFailureCategory = when {
        input.userCancelled || input.sensitiveScreenActive -> RecoveryFailureCategory.USER_OR_SENSITIVE_GUARD_BLOCK
        input.securityExceptionOrShizukuLost -> RecoveryFailureCategory.PERMISSION_OR_SHIZUKU_FAILURE
        isGenuineFailure(input) -> RecoveryFailureCategory.GENUINE_GAME_OR_INPUT_FAILURE
        input.taskFailedUnexpectedly -> RecoveryFailureCategory.UNEXPECTED_TASK_FAILURE
        else -> RecoveryFailureCategory.TRANSIENT_OR_NORMAL_FAILURE
    }

    private fun buildTriggerReason(input: L4RelaunchInput, allowedByGenuine: Boolean): String {
        val tags = ArrayList<String>(5)
        if (allowedByGenuine) {
            if (input.watchdogAppDied) tags += "watchdog_app_died"
            if (input.taskReportedGameRestarted) tags += "task_game_restarted"
            if (input.l1ToL3CircuitBroken) tags += "l1_to_l3_circuit_broken"
            if (input.consecutiveDirectDrops >= MIN_CONSECUTIVE_DIRECT_DROPS &&
                (input.staleFrameBlocked || input.needsVirtualDisplayRecreate)
            ) {
                tags += "direct_drops_stale_or_recreate"
            }
        }
        if (input.allowUnexpectedTaskFailure && input.taskFailedUnexpectedly) {
            tags += "unexpected_task_failure"
        }
        return if (tags.isEmpty()) "genuine_failure" else tags.joinToString("+")
    }

    companion object {
        const val DEFAULT_COOLDOWN_MS = 90_000L
        const val DEFAULT_HEALTHY_RUN_RESET_MS: Long = 60_000L
        const val MIN_BUDGET = 1
        const val MAX_BUDGET = 5

        private const val MIN_CONSECUTIVE_DIRECT_DROPS = 5
        private const val NO_RELAUNCH_TIMESTAMP = -1L
        private const val MAX_REASON_LENGTH = 96

        /**
         * 允许在真实故障后执行 L4 受控重入的幂等任务白名单（逐项核对自 `config/interface_src/tasks/` 任务定义）：
         * - 纳入：启动进服、防卡死复位、各类钓鱼/巡海、砍树、采花、赶海/拾取/捕虫/钳子/探索/演奏/对话/寻路、
         *   纯领奖/图鉴同步/浏览打卡/反叛石/露卡树/友邻聊天等幂等循环；
         * - 严格排除（fail-closed 未收录）：停服（PetitStopApp）、界面快照（PetitInspectUI）、六塘标定（PetitSixPondCalibrate）、
         *   烹饪/制作/商店采购/格连出售/体力补给（PetitAutoCooking / PetitAssistCrafting / PetitShopBulkBuy /
         *   PetitGlenSellDailyFish / PetitGlenSell / PetitStaminaResupply）、蓝图建造（PetitPlanetBlueprintBuild）、
         *   消耗性道具/赠礼/限购/委托/行情出售（PetitExtStarAnchor / PetitExtYunguoCommission / PetitExtCropMarket /
         *   PetitExtNpcGift / PetitDailyNeighbor / PetitOpenMeteors / PetitRedeemCodes / PetitAutoEat）、
         *   星码拜访/自定义序列/地图构建（PetitVisitStarCode / PetitCustomSequence / PetitIslandMapInit / PetitIslandMapUpdate）。
         */
        private val REENTRANT_TASKS: Set<String> = setOf(
            // 生命周期与复位
            "PetitStartApp",
            "PetitStartGame",
            "PetitAutoRecovery",
            // 钓鱼与巡海
            "PetitFixedFishing",
            "PetitCoastalFishing",
            "PetitRiverFishing",
            "PetitInlandLakeFishing",
            "PetitBazaarBridgeFishing",
            "PetitSixPondFishing",
            "PetitAutoReel",
            // 采集、伐木、采花、赶海、捕虫与探索
            "PetitAutoWoodcutting",
            "PetitAutoFlowerPicking",
            "PetitCoastalPickup",
            "PetitExplorationAssist",
            "PetitAutoPickup",
            "PetitAutoBugCatch",
            "PetitAutoTongs",
            "PetitAutoRhythm",
            "PetitRhythmChallenge",
            "PetitAutoDialogue",
            "PetitAutoNavigate",
            // 幂等日常领奖与只读/打卡循环
            "PetitClaimMail",
            "PetitClaimEvents",
            "PetitClaimFootprints",
            "PetitClaimEncyclopedia",
            "PetitAlbumSync",
            "PetitClaimBazaarDaily",
            "PetitExtPhoto78",
            "PetitExtRebelStone",
            "PetitExtLucaTree",
            "PetitDailyFriendChat",
            "PetitNpcChat",
        )

        private val SENSITIVE_GUARD_ALWAYS_TRUE_TOKENS = listOf(
            "manual_login_guard",
            "manual_policy_guard",
            "manualloginguard",
            "manualpolicyguard",
            "guard_payment_risk",
            "payment_risk",
        )

        private val SENSITIVE_GUARD_JSON_FALSE_REGEX =
            Regex("""["']?sensitiveguard["']?\s*[:=]\s*false\b""", RegexOption.IGNORE_CASE)

        private val GAME_RESTARTED_TOKENS = listOf(
            "pond_game_restarted",
            "game_restarted",
            "network_relaunch_needed",
            "relaunch_recommended",
        )

        fun isTaskReentrant(taskName: String): Boolean {
            val normalized = taskName.trim()
            if (normalized.isEmpty()) return false
            return normalized in REENTRANT_TASKS
        }

        fun isSensitiveGuardDetail(detail: String?, lastStage: String?): Boolean {
            if (matchesSensitiveText(lastStage)) return true
            return matchesSensitiveText(detail)
        }

        fun isGameRestartedDetail(detail: String?, stopReason: String?): Boolean =
            matchesAnyToken(detail, GAME_RESTARTED_TOKENS) ||
                matchesAnyToken(stopReason, GAME_RESTARTED_TOKENS)

        private fun matchesSensitiveText(raw: String?): Boolean {
            if (raw.isNullOrBlank()) return false
            val lower = raw.lowercase()
            if (SENSITIVE_GUARD_ALWAYS_TRUE_TOKENS.any { it in lower }) {
                return true
            }
            if ("sensitiveguard" in lower) {
                // 过滤 JSON/键值显式为 false 的场景（如 "sensitiveGuard":false），防止正常结束误判敏感页
                val strippedFalse = SENSITIVE_GUARD_JSON_FALSE_REGEX.replace(lower, "")
                if ("sensitiveguard" in strippedFalse) {
                    return true
                }
            }
            return false
        }

        private fun matchesAnyToken(raw: String?, tokens: List<String>): Boolean {
            if (raw.isNullOrBlank()) return false
            val lower = raw.lowercase()
            return tokens.any { it in lower }
        }
    }
}
