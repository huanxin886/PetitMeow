package com.aliothmoon.maafw.runner

/**
 * 任务依赖声明表：将 PetitMeow 28 项任务明确分为进游提供者、主世界业务任务、诊断与纯系统清理，
 * 避免一刀切阻断，同时对未知的非 PetitMeow PI 测试任务保持默认不阻断以维持壳层兼容。
 */
object PetitTaskDependencyRegistry {

    data class TaskDependency(
        val providesWorldReady: Boolean,
        val requiresWorldReady: Boolean,
        val category: TaskCategory,
    )

    private val WORLD_PROVIDER_TASKS = setOf(
        "PetitStartApp",
        "PetitStartGame",
    )

    private val SYSTEM_CLEANUP_TASKS = setOf(
        "PetitStopApp",
    )

    private val DIAGNOSTIC_TASKS = setOf(
        "PetitInspectUI",
        "PetitNoOp",
    )

    private val WORLD_DEPENDENT_TASKS = setOf(
        "PetitClaimMail",
        "PetitClaimEvents",
        "PetitClaimFootprints",
        "PetitClaimEncyclopedia",
        "PetitClaimBazaarDaily",
        "PetitRedeemCodes",
        "PetitOpenMeteors",
        "PetitDailyFriendChat",
        "PetitDailyNeighbor",
        "PetitNpcChat",
        "PetitFixedFishing",
        "PetitCoastalFishing",
        "PetitRiverFishing",
        "PetitInlandLakeFishing",
        "PetitBazaarBridgeFishing",
        "PetitSixPondFishing",
        "PetitCoastalPickup",
        "PetitExplorationAssist",
        // 注：PetitAutoCooking 在灶台烹饪界面直接启动（无主世界 HUD），不列入主世界强依赖，
        // 避免与实时主世界探针形成「回主界面无烹饪界面、回烹饪无主界面」死锁；
        // 任务内部 Preflight 已自带烹饪界面按钮/弹窗与网络断线守卫。
        "PetitAutoPickup",
        "PetitAutoBugCatch",
        "PetitAutoTongs",
        "PetitAutoRhythm",
        "PetitAutoReel",
        "PetitAutoEat",
        "PetitAutoDialogue",
        "PetitAutoNavigate",
        "PetitIslandMapInit",
        "PetitIslandMapUpdate",
        "PetitIslandHdStitch",
        "PetitAutoWoodcutting",
        "PetitWoodcutPickup",
        "PetitAutoFlowerPicking",
    )

    /**
     * 允许在无常规主世界 HUD 画面下直接启动的自检型业务任务（如灶台烹饪界面、已展开的背包面板、鱼塘贴边隐藏 HUD 的原地脱困）：
     * 单独启动时跳过实时主世界 HUD 探针防死锁，但当前序进游或探针已明确失败（worldProviderFailed）时仍须级联阻断。
     */
    private val SELF_PREFLIGHT_BUSINESS_TASKS = setOf(
        "PetitAutoCooking",
        "PetitValueCook",
        "PetitCookingInventoryScan",
        "PetitCookingRecipeScan",
        "PetitRecipeExplore",
        "PetitCraftQueue",
        // auto_open_backpack=false 时在已打开的背包面板直接启动（遮挡主世界 HUD），与 PetitAutoCooking 同理跳过实时主世界探针防死锁。
        "PetitBackpackScan",
        // 乐器演奏在已打开 7 音阶乐器键位面板时直接启动（可能遮挡主世界 HUD），跳过实时主世界探针防死锁。
        "PetitMusicPlay",
        "PetitAutoRecovery",
    )

    fun blocksOnWorldProviderFailure(taskName: String, entry: String = taskName): Boolean {
        val key = taskName.ifBlank { entry }
        return key in WORLD_DEPENDENT_TASKS ||
            entry in WORLD_DEPENDENT_TASKS ||
            key in SELF_PREFLIGHT_BUSINESS_TASKS ||
            entry in SELF_PREFLIGHT_BUSINESS_TASKS
    }

    fun resolve(taskName: String, entry: String = taskName): TaskDependency {
        val key = taskName.ifBlank { entry }
        return when {
            key in WORLD_PROVIDER_TASKS || entry in WORLD_PROVIDER_TASKS ->
                TaskDependency(
                    providesWorldReady = true,
                    requiresWorldReady = false,
                    category = TaskCategory.WORLD_PROVIDER,
                )

            key in SYSTEM_CLEANUP_TASKS || entry in SYSTEM_CLEANUP_TASKS ->
                TaskDependency(
                    providesWorldReady = false,
                    requiresWorldReady = false,
                    category = TaskCategory.SYSTEM_CLEANUP,
                )

            key in DIAGNOSTIC_TASKS || entry in DIAGNOSTIC_TASKS ->
                TaskDependency(
                    providesWorldReady = false,
                    requiresWorldReady = false,
                    category = TaskCategory.DIAGNOSTIC,
                )

            key in WORLD_DEPENDENT_TASKS || entry in WORLD_DEPENDENT_TASKS ->
                TaskDependency(
                    providesWorldReady = false,
                    requiresWorldReady = true,
                    category = TaskCategory.BUSINESS,
                )

            else ->
                TaskDependency(
                    providesWorldReady = false,
                    requiresWorldReady = false,
                    category = TaskCategory.BUSINESS,
                )
        }
    }
}
