package com.aliothmoon.maafw.cooking

import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.Serializable
import timber.log.Timber

/**
 * 账号维度菜谱图鉴收集状态、解锁记录、熟练度与烹饪等级持久化快照（对齐上游 PR #1902）。
 *
 * 设计约束：
 * - 点击菜品图标仅切换 [collectedIds] 图鉴收集态，保留 [unlockedIds] 与 [proficiencies] 记录不丢失；
 * - [cookingLevel] 允许为 `null`（未设置）或 `1..99`；
 * - 零明文 UID、零网络请求。
 */
@Serializable
data class RecipeCollectionState(
    val schemaVersion: Int = SCHEMA_VERSION,
    val collectedIds: Set<String> = emptySet(),
    val unlockedIds: Set<String> = emptySet(),
    val proficiencies: Map<String, Int> = emptyMap(),
    val cookingLevel: Int? = null,
    val updatedAtMs: Long = 0L,
) {
    fun isCollected(recipeId: String): Boolean = recipeId.trim() in collectedIds

    fun isUnlocked(recipeId: String): Boolean = recipeId.trim() in unlockedIds

    fun proficiencyOf(recipeId: String): Int? = proficiencies[recipeId.trim()]

    companion object {
        const val SCHEMA_VERSION: Int = 1
        const val MIN_COOKING_LEVEL: Int = 1
        const val MAX_COOKING_LEVEL: Int = 99
        const val MIN_PROFICIENCY: Int = 0
        const val MAX_PROFICIENCY: Int = 4
    }
}

/**
 * 菜谱图鉴收集态单点或批量切换后的跨账号安全撤销句柄（对齐上游 PR #1902 / #1903）：
 * - 绑定变更发生时的账号私有存储目录 [accountDir]（按规范路径比对）；
 * - 记录每个受影响菜谱变更前的收集态 [previousCollected] 与本次写入后的预期态 [appliedCollected]；
 * - 调用 [RecipeCollectionStore.undoCollected] 时仅在活跃目录未切换且受影响条目未发生后续手工漂移时回滚，
 *   并严格保留解锁态、熟练度与烹饪等级不动。
 */
data class RecipeCollectionUndoHandle(
    val accountDir: File,
    val previousCollected: Map<String, Boolean>,
    val appliedCollected: Map<String, Boolean>,
) {
    val affectedIds: Set<String> get() = previousCollected.keys
}

/** 带跨账号安全撤销句柄的菜谱收集写操作结果。 */
data class RecipeCollectionMutationResult(
    val state: RecipeCollectionState,
    val undoHandle: RecipeCollectionUndoHandle?,
)

/**
 * 按账号目录隔离的菜谱收集/解锁状态与烹饪等级持久化存储。
 *
 * 直接接收账号私有目录 [File]（无 Android `Context` 耦合），提供 [switchDir] 与账号分账联动；
 * 依托 [GuardedJsonStore] 实现原子写盘、`.bak` 镜像与主备双损坏 fail-closed 写保护。
 */
class RecipeCollectionStore(
    initialDir: File,
    private val clock: () -> Long = System::currentTimeMillis,
    deferInitialLoad: Boolean = false,
) {
    private val lock = Any()
    private val json = AppJson.DefaultEncoded

    @Volatile
    private var currentDir: File = initialDir

    @Volatile
    private var loadedFromDisk: Boolean = false
    val isLoaded: Boolean get() = loadedFromDisk

    private val _state = MutableStateFlow(RecipeCollectionState())
    val state: StateFlow<RecipeCollectionState> = _state.asStateFlow()

    private val guard = GuardedJsonStore(
        storeName = "RecipeCollectionStore",
        fileProvider = { File(currentDir, COLLECTION_FILE_NAME) },
        decoder = ::decodeValid,
        encoder = { data -> json.encodeToString(RecipeCollectionState.serializer(), data) },
        clock = clock,
        onWarn = { err, msg -> Timber.w(err, "%s", msg) },
        onError = { err, msg -> Timber.e(err, "%s", msg) },
    )

    val lastStorageError: StateFlow<StorageErrorInfo?> = guard.lastStorageError

    /** 主备双损坏时置位，阻断自动写盘覆写现场；仅显式 [clearAll] 或外部修复后重载解除。 */
    val isPersistBlocked: Boolean get() = guard.isPersistBlocked

    init {
        if (!deferInitialLoad) {
            reload()
        }
    }

    fun activeDir(): File = synchronized(lock) { currentDir }

    /** 仅在尚未从磁盘载入时执行一次重载（供 Compose 页面在 `Dispatchers.IO` 异步首载）。 */
    fun ensureLoaded(): RecipeCollectionState {
        if (loadedFromDisk) return _state.value
        return synchronized(lock) {
            if (loadedFromDisk) _state.value else reloadLocked()
        }
    }

    /** 切换至新账号的私有存储目录并立即重载该账号的菜谱收集记录。 */
    fun switchDir(newDir: File): RecipeCollectionState = synchronized(lock) {
        if (loadedFromDisk && isSameDir(currentDir, newDir)) {
            return@synchronized _state.value
        }
        currentDir = newDir
        reloadLocked()
    }

    fun reload(): RecipeCollectionState = synchronized(lock) {
        reloadLocked()
    }

    /**
     * PR #1902：切换单道菜谱的图鉴收集态，严格保留既有的解锁与熟练度记录不动。
     */
    fun toggleCollected(recipeId: String): Result<RecipeCollectionState> =
        toggleCollectedWithUndo(recipeId).map { it.state }

    /**
     * PR #1902：切换单道菜谱的图鉴收集态，并返回绑定当前账号目录的跨账号安全撤销句柄。
     */
    fun toggleCollectedWithUndo(recipeId: String): Result<RecipeCollectionMutationResult> {
        val cleanId = recipeId.trim()
        if (cleanId.isEmpty()) {
            return Result.success(RecipeCollectionMutationResult(_state.value, undoHandle = null))
        }
        return synchronized(lock) {
            if (!loadedFromDisk) reloadLocked()
            val cur = _state.value
            val wasCollected = cleanId in cur.collectedIds
            val targetCollected = !wasCollected
            val nextCollected = if (targetCollected) cur.collectedIds + cleanId else cur.collectedIds - cleanId
            val next = cur.copy(collectedIds = nextCollected, updatedAtMs = clock())
            val dirSnapshot = currentDir
            guard.saveResult(next).map {
                _state.value = next
                RecipeCollectionMutationResult(
                    state = next,
                    undoHandle = RecipeCollectionUndoHandle(
                        accountDir = dirSnapshot,
                        previousCollected = linkedMapOf(cleanId to wasCollected),
                        appliedCollected = linkedMapOf(cleanId to targetCollected),
                    ),
                )
            }
        }
    }

    /** 显式设置单道菜谱的图鉴收集态，不改动解锁与熟练度。 */
    fun setCollected(recipeId: String, collected: Boolean): Result<RecipeCollectionState> {
        val cleanId = recipeId.trim()
        if (cleanId.isEmpty()) return Result.success(_state.value)
        return updateState { cur ->
            val has = cleanId in cur.collectedIds
            if (has == collected) {
                cur
            } else {
                val nextCollected = if (collected) cur.collectedIds + cleanId else cur.collectedIds - cleanId
                cur.copy(collectedIds = nextCollected, updatedAtMs = clock())
            }
        }
    }

    /** 批量标记或取消标记一组菜谱的图鉴收集态（无变化时不触发写盘）。 */
    fun setCollectedBatch(recipeIds: Collection<String>, collected: Boolean): Result<RecipeCollectionState> =
        setCollectedBatchWithUndo(recipeIds, collected).map { it.state }

    /**
     * PR #1902 / #1903：批量标记或取消标记一组菜谱的图鉴收集态，返回跨账号安全撤销句柄；
     * 若目标集合均已处于目标状态则不写盘且返回 `undoHandle = null`。
     */
    fun setCollectedBatchWithUndo(
        recipeIds: Collection<String>,
        collected: Boolean,
    ): Result<RecipeCollectionMutationResult> {
        val targetMap = LinkedHashMap<String, Boolean>()
        for (raw in recipeIds) {
            val clean = raw.trim()
            if (clean.isNotEmpty()) {
                targetMap[clean] = collected
            }
        }
        return applyCollectedStatesWithUndo(targetMap)
    }

    /**
     * 原子应用一组菜谱的混合收集目标态（单次写盘，保留解锁/熟练度/等级），返回跨账号安全撤销句柄。
     */
    fun applyCollectedStatesWithUndo(
        targetStates: Map<String, Boolean>,
    ): Result<RecipeCollectionMutationResult> {
        if (targetStates.isEmpty()) {
            return Result.success(RecipeCollectionMutationResult(_state.value, undoHandle = null))
        }
        return synchronized(lock) {
            if (!loadedFromDisk) reloadLocked()
            val cur = _state.value
            val prevMap = LinkedHashMap<String, Boolean>()
            val appliedMap = LinkedHashMap<String, Boolean>()
            val nextCollected = LinkedHashSet(cur.collectedIds)
            for ((rawId, target) in targetStates) {
                val cleanId = rawId.trim()
                if (cleanId.isEmpty()) continue
                val wasCollected = cleanId in cur.collectedIds
                if (wasCollected == target) continue
                prevMap[cleanId] = wasCollected
                appliedMap[cleanId] = target
                if (target) nextCollected.add(cleanId) else nextCollected.remove(cleanId)
            }
            if (prevMap.isEmpty()) {
                return@synchronized Result.success(RecipeCollectionMutationResult(cur, undoHandle = null))
            }
            val next = cur.copy(collectedIds = nextCollected, updatedAtMs = clock())
            val dirSnapshot = currentDir
            guard.saveResult(next).map {
                _state.value = next
                RecipeCollectionMutationResult(
                    state = next,
                    undoHandle = RecipeCollectionUndoHandle(
                        accountDir = dirSnapshot,
                        previousCollected = prevMap,
                        appliedCollected = appliedMap,
                    ),
                )
            }
        }
    }

    /**
     * 跨账号安全撤销菜谱收集态变更（PR #1902）：
     * - 活跃账号目录已切换至其他账号时直接返回 `Result.success(false)`，严禁篡改其他账号存档；
     * - 若句柄覆盖的任一菜谱已被后续操作改写（当前收集态不再匹配 [RecipeCollectionUndoHandle.appliedCollected]），
     *   直接返回 `Result.success(false)` 防止覆盖更新的编辑；
     * - 撤销仅恢复 `collectedIds`，严格保留 `unlockedIds`、`proficiencies` 与 `cookingLevel`。
     */
    fun undoCollected(handle: RecipeCollectionUndoHandle): Result<Boolean> {
        if (handle.previousCollected.isEmpty()) return Result.success(false)
        return synchronized(lock) {
            if (!loadedFromDisk) reloadLocked()
            if (!isSameDir(currentDir, handle.accountDir)) {
                return@synchronized Result.success(false)
            }
            val cur = _state.value
            for ((id, expectedCurrent) in handle.appliedCollected) {
                if ((id in cur.collectedIds) != expectedCurrent) {
                    return@synchronized Result.success(false)
                }
            }
            val restored = LinkedHashSet(cur.collectedIds)
            for ((id, wasCollected) in handle.previousCollected) {
                if (wasCollected) restored.add(id) else restored.remove(id)
            }
            val next = cur.copy(collectedIds = restored, updatedAtMs = clock())
            guard.saveResult(next).map {
                _state.value = next
                true
            }
        }
    }

    /** 更新单道菜谱的解锁状态；取消解锁时同步清除其熟练度，不影响图鉴收集标记。 */
    fun setUnlocked(recipeId: String, unlocked: Boolean): Result<RecipeCollectionState> {
        val cleanId = recipeId.trim()
        if (cleanId.isEmpty()) return Result.success(_state.value)
        return updateState { cur ->
            val nextUnlocked = if (unlocked) cur.unlockedIds + cleanId else cur.unlockedIds - cleanId
            val nextProf = if (unlocked) cur.proficiencies else cur.proficiencies - cleanId
            if (nextUnlocked == cur.unlockedIds && nextProf == cur.proficiencies) {
                cur
            } else {
                cur.copy(
                    unlockedIds = nextUnlocked,
                    proficiencies = nextProf,
                    updatedAtMs = clock(),
                )
            }
        }
    }

    /** 设置单道菜谱熟练度（`0..4`，设为 `null` 则清除；写入非空熟练度时自动记为已解锁）。 */
    fun setProficiency(recipeId: String, proficiency: Int?): Result<RecipeCollectionState> {
        val cleanId = recipeId.trim()
        if (cleanId.isEmpty()) return Result.success(_state.value)
        if (proficiency != null && proficiency !in RecipeCollectionState.MIN_PROFICIENCY..RecipeCollectionState.MAX_PROFICIENCY) {
            return Result.failure(
                IllegalArgumentException(
                    "Invalid recipe proficiency=$proficiency; expected ${RecipeCollectionState.MIN_PROFICIENCY}..${RecipeCollectionState.MAX_PROFICIENCY}",
                ),
            )
        }
        return updateState { cur ->
            val nextProf = LinkedHashMap(cur.proficiencies)
            val nextUnlocked = if (proficiency != null) cur.unlockedIds + cleanId else cur.unlockedIds
            if (proficiency == null) {
                nextProf.remove(cleanId)
            } else {
                nextProf[cleanId] = proficiency
            }
            if (nextProf == cur.proficiencies && nextUnlocked == cur.unlockedIds) {
                cur
            } else {
                cur.copy(
                    unlockedIds = nextUnlocked,
                    proficiencies = nextProf,
                    updatedAtMs = clock(),
                )
            }
        }
    }

    /** 设置当前账号烹饪等级（`1..99`，传 `null` 表示清空未设置）。 */
    fun setCookingLevel(level: Int?): Result<RecipeCollectionState> {
        if (level != null && level !in RecipeCollectionState.MIN_COOKING_LEVEL..RecipeCollectionState.MAX_COOKING_LEVEL) {
            return Result.failure(
                IllegalArgumentException(
                    "Invalid cooking level=$level; expected ${RecipeCollectionState.MIN_COOKING_LEVEL}..${RecipeCollectionState.MAX_COOKING_LEVEL}",
                ),
            )
        }
        return updateState { cur ->
            if (cur.cookingLevel == level) cur else cur.copy(cookingLevel = level, updatedAtMs = clock())
        }
    }

    /** 显式清空当前账号的菜谱收集记录并解除双损坏写保护。 */
    fun clearAll(): Result<RecipeCollectionState> = synchronized(lock) {
        val empty = RecipeCollectionState(updatedAtMs = clock())
        guard.clearAndUnblockResult(empty).map {
            loadedFromDisk = true
            _state.value = empty
            empty
        }
    }

    private fun updateState(transform: (RecipeCollectionState) -> RecipeCollectionState): Result<RecipeCollectionState> =
        synchronized(lock) {
            if (!loadedFromDisk) reloadLocked()
            val prev = _state.value
            val next = runCatching { transform(prev) }.getOrElse { return@synchronized Result.failure(it) }
            if (next == prev) return@synchronized Result.success(prev)
            guard.saveResult(next).map {
                _state.value = next
                next
            }
        }

    private fun reloadLocked(): RecipeCollectionState {
        val loaded = guard.load(nowMs = clock()) ?: RecipeCollectionState()
        loadedFromDisk = true
        _state.value = loaded
        return loaded
    }

    private fun decodeValid(raw: String): RecipeCollectionState {
        val parsed = json.decodeFromString(RecipeCollectionState.serializer(), raw)
        require(parsed.schemaVersion == RecipeCollectionState.SCHEMA_VERSION) {
            "Unsupported RecipeCollectionState schemaVersion=${parsed.schemaVersion}"
        }
        val cleanCollected = parsed.collectedIds
            .mapNotNullTo(LinkedHashSet()) { it.trim().takeIf { s -> s.isNotEmpty() } }
        val cleanUnlocked = parsed.unlockedIds
            .mapNotNullTo(LinkedHashSet()) { it.trim().takeIf { s -> s.isNotEmpty() } }
        val cleanProf = LinkedHashMap<String, Int>()
        for ((k, v) in parsed.proficiencies) {
            val id = k.trim()
            if (id.isNotEmpty() && v in RecipeCollectionState.MIN_PROFICIENCY..RecipeCollectionState.MAX_PROFICIENCY) {
                cleanProf[id] = v
                cleanUnlocked.add(id)
            }
        }
        val cleanLevel = parsed.cookingLevel?.takeIf {
            it in RecipeCollectionState.MIN_COOKING_LEVEL..RecipeCollectionState.MAX_COOKING_LEVEL
        }
        return parsed.copy(
            collectedIds = cleanCollected,
            unlockedIds = cleanUnlocked,
            proficiencies = cleanProf,
            cookingLevel = cleanLevel,
        )
    }

    private fun isSameDir(a: File, b: File): Boolean = runCatching {
        a.canonicalFile == b.canonicalFile
    }.getOrElse {
        a.absoluteFile == b.absoluteFile
    }

    companion object {
        const val COLLECTION_FILE_NAME: String = "recipe_collection.json"
    }
}
