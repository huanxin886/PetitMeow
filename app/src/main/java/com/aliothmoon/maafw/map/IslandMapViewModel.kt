package com.aliothmoon.maafw.map

import android.graphics.Bitmap
import androidx.annotation.StringRes
import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import com.aliothmoon.maafw.R
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import timber.log.Timber
import java.io.InputStream
import java.io.OutputStream
import java.util.Locale
import java.util.concurrent.atomic.AtomicInteger

/** 地图编辑器交互模式。 */
enum class MapEditMode {
    BROWSE,
    TAP_TOGGLE,
    BOX_INCLUDE,
    BOX_EXCLUDE,
    ADD_NODE,
    BLOCK_BRUSH,
}

/** 相机视角模式：全岛总览或北向上跟随玩家。 */
enum class MapCameraMode {
    OVERVIEW,
    FOLLOW_PLAYER,
}

/** 画布图层可见性开关。 */
data class MapLayerVisibility(
    val fruit: Boolean = true,
    val plain: Boolean = true,
    val excluded: Boolean = true,
    val zones: Boolean = true,
    val obstacles: Boolean = true,
    val completedToday: Boolean = true,
    val route: Boolean = true,
    val player: Boolean = true,
)

/** 纯资源 ID 的状态提示消息，避免 ViewModel 内出现硬编码自然语言。 */
data class MapStatusMessage(
    val id: Long,
    @param:StringRes val resId: Int,
    val args: List<Any> = emptyList(),
    val isError: Boolean = false,
)

/** 岛屿地图编辑器与实时小地图共享 UI 状态。 */
data class IslandMapUiState(
    val isLoading: Boolean = false,
    val loadingIslandId: String? = null,
    val islands: List<IslandSummary> = emptyList(),
    val selectedIslandId: String? = null,
    val publishedGeneration: Long = 0L,
    val meta: IslandMeta? = null,
    val rawObjects: List<MapObject> = emptyList(),
    val mergedObjects: List<MapObject> = emptyList(),
    val overrides: UserMapOverrides = UserMapOverrides(),
    val dailyProgress: DailyProgress = DailyProgress(),
    val calibration: IslandNavCalibration? = null,
    val minimapState: MinimapStateSnapshot? = null,
    val grid: IslandGridData? = null,
    val panoramaBitmap: Bitmap? = null,
    val evaluated: EvaluatedTargets = EvaluatedTargets(),
    val editMode: MapEditMode = MapEditMode.BROWSE,
    val cameraMode: MapCameraMode = MapCameraMode.OVERVIEW,
    val layers: MapLayerVisibility = MapLayerVisibility(),
    val addNodeSpecies: String = MapSpecies.FRUIT,
    val blockBrushKind: String = CellOverrideKind.BLOCKED,
    val activeTaskTag: String = MapFilterConstants.TASK_WOODCUTTING,
    val undoDepth: Int = 0,
    val selectedNodeForDialog: MapObject? = null,
    val isSelectedNodeCustom: Boolean = false,
    val statusMessage: MapStatusMessage? = null,
    val lastSavedRevision: Long = 0L,
) {
    val canUndo: Boolean get() = undoDepth > 0

    val activeIncludeZoneCount: Int
        get() = overrides.includeZones.count { it.matchesTask(activeTaskTag) }

    val customNodeIds: Set<String>
        get() = overrides.customNodes.mapTo(HashSet(overrides.customNodes.size)) { it.id }
}

/**
 * 岛屿缓存地图编辑器与实时小地图 ViewModel。
 *
 * 所有覆写变更均先推入最多 30 层的 Undo 栈、立即更新内存态，
 * 再经串行 [saveMutex] 原子写盘（`revision++`），确保 C++20 Agent 零重启热重载且无乱序覆盖。
 */
class IslandMapViewModel(
    private val repository: IslandMapRepository,
    private val ioDispatcher: CoroutineDispatcher = Dispatchers.IO,
    autoLoadOnInit: Boolean = true,
) : ViewModel() {

    private val _uiState = MutableStateFlow(IslandMapUiState())
    val uiState: StateFlow<IslandMapUiState> = _uiState.asStateFlow()

    private val undoStack = ArrayDeque<UserMapOverrides>(MAX_UNDO_SNAPSHOTS)
    private val saveMutex = Mutex()
    private val pendingSaves = AtomicInteger(0)
    private val panoCacheTracker = PanoCacheTracker(maxSidePx = IslandMapRepository.MAX_PANO_SIDE_PX)
    private var loadJob: Job? = null
    private var pollJob: Job? = null
    private var messageSeq = 0L
    private var loadGeneration = 0L
    private var publishedGeneration = 0L
    private var autoFollowActiveIsland = true
    private var watermarkReady = false
    private var siblingWatermarkUpdatedAtMs = 0L
    private var siblingWatermarkMtimeMs = Long.MIN_VALUE
    private var hasLoadedOnce = false
    private var loadedWithProjectReady = false

    init {
        if (autoLoadOnInit) {
            refreshIslands()
        }
    }

    /**
     * 幂等按需加载岛屿缓存列表，供延迟下沉到地图/快捷工具页的宿主调用：
     * - 携带有效 [preferredIslandId] 时，首次进入直接连同列表与目标岛一次加载（置位 `hasLoadedOnce`），
     *   避免消费挂起 ID 后的重组被随后的无参 `ensureLoaded` 取消并回落首岛；
     * - 已载入列表后携带 [preferredIslandId] 时直接切换至目标岛，不重复扫描磁盘目录；
     * - 无指定目标时仅首次进入加载一次，若首次加载时 PI 尚未解包导致列表为空，待 `projectReady == true` 后补刷一次。
     */
    fun ensureLoaded(projectReady: Boolean = true, preferredIslandId: String? = null) {
        val targetId = preferredIslandId?.takeIf { it.isNotBlank() && IslandMapRepository.isSafeIslandId(it) }
        if (targetId != null) {
            if (!hasLoadedOnce || _uiState.value.islands.isEmpty()) {
                loadedWithProjectReady = loadedWithProjectReady || projectReady
                refreshIslands(preferredIslandId = targetId)
            } else {
                if (projectReady && !loadedWithProjectReady) {
                    loadedWithProjectReady = true
                }
                selectIsland(targetId)
            }
            return
        }
        if (!hasLoadedOnce) {
            loadedWithProjectReady = projectReady
            refreshIslands()
            return
        }
        if (projectReady && !loadedWithProjectReady && _uiState.value.islands.isEmpty()) {
            loadedWithProjectReady = true
            refreshIslands()
        }
    }

    fun setAutoFollowActiveIsland(enabled: Boolean) {
        autoFollowActiveIsland = enabled
    }

    fun refreshIslands(preferredIslandId: String? = null) {
        hasLoadedOnce = true
        loadJob?.cancel()
        loadJob = viewModelScope.launch {
            _uiState.update {
                it.copy(
                    isLoading = true,
                    loadingIslandId = preferredIslandId ?: it.selectedIslandId,
                    selectedNodeForDialog = null,
                    isSelectedNodeCustom = false,
                )
            }
            val list = withContext(ioDispatcher) { repository.listIslands() }
            val currentId = preferredIslandId
                ?: _uiState.value.selectedIslandId?.takeIf { id -> list.any { it.islandId == id } }
                ?: list.firstOrNull()?.islandId
            _uiState.update { it.copy(islands = list) }
            if (currentId != null) {
                loadIslandInternal(
                    islandId = currentId,
                    clearUndo = preferredIslandId != null || currentId != _uiState.value.selectedIslandId,
                )
            } else {
                loadGeneration++
                publishedGeneration++
                panoCacheTracker.reset()
                watermarkReady = false
                siblingWatermarkUpdatedAtMs = 0L
                siblingWatermarkMtimeMs = Long.MIN_VALUE
                undoStack.clear()
                _uiState.update {
                    it.copy(
                        isLoading = false,
                        loadingIslandId = null,
                        selectedIslandId = null,
                        publishedGeneration = publishedGeneration,
                        meta = null,
                        rawObjects = emptyList(),
                        mergedObjects = emptyList(),
                        overrides = UserMapOverrides(),
                        dailyProgress = DailyProgress(),
                        calibration = null,
                        minimapState = null,
                        grid = null,
                        panoramaBitmap = null,
                        evaluated = EvaluatedTargets(),
                        undoDepth = 0,
                        selectedNodeForDialog = null,
                        isSelectedNodeCustom = false,
                        lastSavedRevision = 0L,
                    )
                }
            }
        }
    }

    /**
     * 切换或强制重载指定岛屿地图缓存。
     * 当 [forceReload] 为 `true` 时，即便与当前已选岛屿相同，也会淘汰旧全景并重新读取磁盘资产。
     */
    fun selectIsland(islandId: String, forceReload: Boolean = false) {
        if (!IslandMapRepository.isSafeIslandId(islandId)) return
        val state = _uiState.value
        val samePublishedIsland = islandId == state.selectedIslandId &&
            state.meta != null &&
            state.loadingIslandId == null
        if (!forceReload && samePublishedIsland) return
        loadJob?.cancel()
        loadJob = viewModelScope.launch {
            loadIslandInternal(islandId, clearUndo = islandId != _uiState.value.selectedIslandId)
        }
    }

    private suspend fun loadIslandInternal(islandId: String, clearUndo: Boolean) {
        val capturedGen = ++loadGeneration
        val prevWatermarkReady = watermarkReady
        watermarkReady = false
        // Keep selectedIslandId bound to the currently published snapshot until the new bundle succeeds,
        // so failed switches roll back cleanly and never block retry or cross-write old overrides onto islandId.
        _uiState.update {
            it.copy(
                isLoading = true,
                loadingIslandId = islandId,
                selectedNodeForDialog = null,
                isSelectedNodeCustom = false,
            )
        }
        val loaded = withContext(ioDispatcher) {
            val bundle = repository.loadIslandBundle(islandId)
            val decoded = if (bundle?.hasPanorama == true) {
                repository.decodePanoramaWithBounds(islandId)
            } else {
                null
            }
            val stamp = repository.readPanoCacheStamp(islandId)
            val watermark = repository.readMaxMinimapWatermark()
            LoadPayload(bundle, decoded, stamp, watermark)
        }
        val bundle = loaded.bundle
        val decoded = loaded.decoded
        val stamp = loaded.stamp
        if (capturedGen != loadGeneration) return
        if (bundle == null) {
            watermarkReady = prevWatermarkReady
            _uiState.update { it.copy(isLoading = false, loadingIslandId = null) }
            return
        }
        siblingWatermarkUpdatedAtMs = loaded.watermark.first
        siblingWatermarkMtimeMs = loaded.watermark.second
        watermarkReady = true
        val switchedFromPublished = islandId != _uiState.value.selectedIslandId
        if (clearUndo || switchedFromPublished) undoStack.clear()
        publishedGeneration++
        val nextPubGen = publishedGeneration
        val taskTag = _uiState.value.activeTaskTag
        val merged = IslandTargetFilter.mergeObjects(bundle.objects, bundle.overrides)
        val evaluated = IslandTargetFilter.evaluate(
            objects = bundle.objects,
            overrides = bundle.overrides,
            taskTag = taskTag,
            completedIds = bundle.dailyProgress.completedIds,
        )
        val bitmap = decoded?.bitmap
        panoCacheTracker.recordLoaded(
            islandId = islandId,
            stamp = stamp,
            minimapState = bundle.minimapState,
            bitmapWidth = bitmap?.width ?: 0,
            bitmapHeight = bitmap?.height ?: 0,
            sourceWidth = decoded?.sourceWidth ?: stamp?.panoW ?: 0,
            sourceHeight = decoded?.sourceHeight ?: stamp?.panoH ?: 0,
        )
        // 通过替换引用让 Compose 下一帧平滑切换新图，严禁对在用 ImageBitmap 提前调用 recycle()
        _uiState.update {
            it.copy(
                isLoading = false,
                loadingIslandId = null,
                selectedIslandId = islandId,
                publishedGeneration = nextPubGen,
                meta = bundle.meta,
                rawObjects = bundle.objects,
                mergedObjects = merged,
                overrides = bundle.overrides,
                dailyProgress = bundle.dailyProgress,
                calibration = bundle.calibration,
                minimapState = bundle.minimapState,
                grid = bundle.grid,
                panoramaBitmap = bitmap,
                evaluated = evaluated,
                undoDepth = undoStack.size,
                selectedNodeForDialog = null,
                isSelectedNodeCustom = false,
                lastSavedRevision = bundle.overrides.revision,
            )
        }
    }

    /** 启动实时位姿、每日进度、外部覆写与全景缓存失效轮询。 */
    fun startLivePolling(intervalMs: Long = DEFAULT_POLL_INTERVAL_MS) {
        if (pollJob?.isActive == true) return
        val safeInterval = intervalMs.coerceIn(100L, 5000L)
        pollJob = viewModelScope.launch {
            while (currentCoroutineContext().isActive) {
                val islandId = _uiState.value.selectedIslandId
                if (islandId != null) {
                    pollOnce(islandId)
                }
                delay(safeInterval)
            }
        }
    }

    fun stopLivePolling() {
        pollJob?.cancel()
        pollJob = null
    }

    internal suspend fun pollOnce(islandId: String) {
        val capturedGen = loadGeneration
        val followActive = autoFollowActiveIsland && watermarkReady
        val minSiblingUpdatedAtMs = siblingWatermarkUpdatedAtMs
        val minSiblingFileMtimeMs = siblingWatermarkMtimeMs
        val poll = withContext(ioDispatcher) {
            val live = if (followActive) {
                repository.loadLatestActiveMinimapState(
                    currentIslandId = islandId,
                    minSiblingUpdatedAtMs = minSiblingUpdatedAtMs,
                    minSiblingFileMtimeMs = minSiblingFileMtimeMs,
                )
            } else {
                repository.loadMinimapState(islandId)
            }
            val progress = repository.loadDailyProgress(islandId)
            val diskOverrides = repository.loadOverrides(islandId)
            val diskStamp = repository.readPanoCacheStamp(islandId)
            PollSnapshot(live, progress, diskOverrides, diskStamp)
        }
        if (capturedGen != loadGeneration || _uiState.value.selectedIslandId != islandId) return

        val decision = panoCacheTracker.evaluate(
            currentIslandId = islandId,
            minimapState = poll.live,
            diskStamp = poll.diskStamp,
            autoFollowActiveIsland = autoFollowActiveIsland,
            detectPhaseReadyBump = true,
        )
        if (decision != null) {
            val canSwitch = decision.reason != PanoReloadReason.ISLAND_SWITCHED ||
                withContext(ioDispatcher) {
                    repository.islandDirOrNull(decision.targetIslandId)?.isDirectory == true
                }
            if (canSwitch) {
                Timber.d(
                    "Invalidating map panorama cache for %s -> %s (reason=%s)",
                    islandId,
                    decision.targetIslandId,
                    decision.reason,
                )
                reloadPanoramaInBackground(
                    expectedCurrentId = islandId,
                    decision = decision,
                    triggerMinimapState = poll.live,
                    capturedGen = capturedGen,
                )
                return
            }
        }

        val live = poll.live
        val progress = poll.progress
        val diskOverrides = poll.diskOverrides
        _uiState.update { cur ->
            if (cur.selectedIslandId != islandId) return@update cur
            val liveChanged = live != cur.minimapState
            val progressChanged = progress != cur.dailyProgress
            val externalOverrideChanged = diskOverrides.revision > cur.lastSavedRevision &&
                !saveMutex.isLocked &&
                pendingSaves.get() == 0
            if (!liveChanged && !progressChanged && !externalOverrideChanged) {
                return@update cur
            }
            val nextOverrides = if (externalOverrideChanged) diskOverrides else cur.overrides
            val nextMerged = if (externalOverrideChanged) {
                IslandTargetFilter.mergeObjects(cur.rawObjects, nextOverrides)
            } else {
                cur.mergedObjects
            }
            val nextEvaluated = if (progressChanged || externalOverrideChanged) {
                IslandTargetFilter.evaluate(
                    objects = cur.rawObjects,
                    overrides = nextOverrides,
                    taskTag = cur.activeTaskTag,
                    completedIds = progress.completedIds,
                )
            } else {
                cur.evaluated
            }
            cur.copy(
                minimapState = live,
                dailyProgress = progress,
                overrides = nextOverrides,
                mergedObjects = nextMerged,
                evaluated = nextEvaluated,
                lastSavedRevision = if (externalOverrideChanged) diskOverrides.revision else cur.lastSavedRevision,
            )
        }
    }

    /** 后台线程重载全景图与地图结构数据，完成后原子替换 UI 状态中的 Bitmap 引用。 */
    private suspend fun reloadPanoramaInBackground(
        expectedCurrentId: String,
        decision: PanoReloadDecision,
        triggerMinimapState: MinimapStateSnapshot?,
        capturedGen: Long,
    ) {
        val targetId = decision.targetIslandId
        val switchedIsland = targetId != expectedCurrentId
        val loaded = withContext(ioDispatcher) {
            val bundle = repository.loadIslandBundle(targetId)
            val decoded = if (bundle?.hasPanorama == true) {
                repository.decodePanoramaWithBounds(targetId)
            } else {
                null
            }
            val stamp = repository.readPanoCacheStamp(targetId)
            val refreshedIslands = if (switchedIsland) repository.listIslands() else null
            val watermark = repository.readMaxMinimapWatermark()
            ReloadPayload(bundle, decoded, stamp, refreshedIslands, watermark)
        }
        val bundle = loaded.bundle ?: return
        if (capturedGen != loadGeneration ||
            _uiState.value.selectedIslandId != expectedCurrentId ||
            _uiState.value.loadingIslandId != null
        ) {
            return
        }
        siblingWatermarkUpdatedAtMs = loaded.watermark.first
        siblingWatermarkMtimeMs = loaded.watermark.second
        watermarkReady = true
        if (switchedIsland) {
            undoStack.clear()
            publishedGeneration++
        }
        val nextPubGen = publishedGeneration
        val bitmap = loaded.decoded?.bitmap
        val effectiveLive = bundle.minimapState ?: if (switchedIsland) null else triggerMinimapState
        panoCacheTracker.recordLoaded(
            islandId = targetId,
            stamp = loaded.stamp,
            minimapState = bundle.minimapState,
            bitmapWidth = bitmap?.width ?: 0,
            bitmapHeight = bitmap?.height ?: 0,
            sourceWidth = loaded.decoded?.sourceWidth ?: loaded.stamp?.panoW ?: 0,
            sourceHeight = loaded.decoded?.sourceHeight ?: loaded.stamp?.panoH ?: 0,
            triggerMinimapState = if (switchedIsland) null else triggerMinimapState,
            triggeredDimReloadKey = decision.dimReloadKey,
        )
        _uiState.update { cur ->
            if (cur.selectedIslandId != expectedCurrentId) return@update cur
            val keepLocalOverrides = !switchedIsland &&
                (saveMutex.isLocked || bundle.overrides.revision < cur.lastSavedRevision)
            val nextOverrides = if (keepLocalOverrides) cur.overrides else bundle.overrides
            val nextSavedRev = if (keepLocalOverrides) cur.lastSavedRevision else bundle.overrides.revision
            val nextMerged = IslandTargetFilter.mergeObjects(bundle.objects, nextOverrides)
            val nextEvaluated = IslandTargetFilter.evaluate(
                objects = bundle.objects,
                overrides = nextOverrides,
                taskTag = cur.activeTaskTag,
                completedIds = bundle.dailyProgress.completedIds,
            )
            val nextIslands = loaded.refreshedIslands ?: cur.islands.map { summary ->
                if (summary.islandId == targetId) {
                    summary.copy(
                        displayName = bundle.meta.displayName.ifBlank { targetId },
                        objectCount = nextMerged.size,
                        treeCount = nextEvaluated.totalTrees,
                        overrideRevision = nextOverrides.revision,
                        includeZoneCount = nextOverrides.includeZones.size,
                        excludeZoneCount = nextOverrides.excludeZones.size,
                        updatedAt = bundle.meta.updatedAt,
                        hasPanorama = bundle.hasPanorama,
                    )
                } else {
                    summary
                }
            }
            cur.copy(
                islands = nextIslands,
                selectedIslandId = targetId,
                publishedGeneration = nextPubGen,
                meta = bundle.meta,
                rawObjects = bundle.objects,
                mergedObjects = nextMerged,
                overrides = nextOverrides,
                dailyProgress = bundle.dailyProgress,
                calibration = bundle.calibration,
                minimapState = effectiveLive,
                grid = bundle.grid,
                panoramaBitmap = bitmap,
                evaluated = nextEvaluated,
                undoDepth = undoStack.size,
                selectedNodeForDialog = if (switchedIsland) null else cur.selectedNodeForDialog,
                isSelectedNodeCustom = if (switchedIsland) false else cur.isSelectedNodeCustom,
                lastSavedRevision = nextSavedRev,
            )
        }
    }

    private data class LoadPayload(
        val bundle: IslandMapBundle?,
        val decoded: DecodedPanorama?,
        val stamp: PanoCacheStamp?,
        val watermark: Pair<Long, Long>,
    )

    private data class PollSnapshot(
        val live: MinimapStateSnapshot?,
        val progress: DailyProgress,
        val diskOverrides: UserMapOverrides,
        val diskStamp: PanoCacheStamp?,
    )

    private data class ReloadPayload(
        val bundle: IslandMapBundle?,
        val decoded: DecodedPanorama?,
        val stamp: PanoCacheStamp?,
        val refreshedIslands: List<IslandSummary>?,
        val watermark: Pair<Long, Long>,
    )

    // ── 交互模式与图层开关 ──

    fun setEditMode(mode: MapEditMode) {
        _uiState.update { it.copy(editMode = mode) }
    }

    fun setCameraMode(mode: MapCameraMode) {
        _uiState.update { it.copy(cameraMode = mode) }
    }

    fun toggleCameraMode() {
        _uiState.update {
            val next = if (it.cameraMode == MapCameraMode.OVERVIEW) {
                MapCameraMode.FOLLOW_PLAYER
            } else {
                MapCameraMode.OVERVIEW
            }
            it.copy(cameraMode = next)
        }
    }

    fun updateLayers(transform: (MapLayerVisibility) -> MapLayerVisibility) {
        _uiState.update { it.copy(layers = transform(it.layers)) }
    }

    fun setAddNodeSpecies(species: String) {
        if (species in MapSpecies.TREE_SPECIES || species == MapSpecies.START_POINT) {
            _uiState.update { it.copy(addNodeSpecies = species) }
        }
    }

    fun setBlockBrushKind(kind: String) {
        if (kind in CellOverrideKind.ALL) {
            _uiState.update { it.copy(blockBrushKind = kind) }
        }
    }

    fun openNodeDialog(node: MapObject) {
        val state = _uiState.value
        if (!canMutateCurrentIsland(state)) return
        val isCustom = state.overrides.customNodes.any { it.id == node.id }
        _uiState.update {
            it.copy(selectedNodeForDialog = node, isSelectedNodeCustom = isCustom)
        }
    }

    fun dismissNodeDialog() {
        _uiState.update {
            it.copy(selectedNodeForDialog = null, isSelectedNodeCustom = false)
        }
    }

    fun clearStatusMessage() {
        _uiState.update { it.copy(statusMessage = null) }
    }

    // ── 覆写编辑动作（全部入 Undo 栈并原子持久化） ──

    /** 单点树木状态循环：normal -> excluded -> force-included -> normal。 */
    fun cycleNodeStatus(nodeId: String) {
        mutateOverrides { cur ->
            val excluded = cur.excludedIds.toMutableList()
            val forced = cur.forceIncludedIds.toMutableList()
            when {
                nodeId in excluded -> {
                    excluded.removeAll { it == nodeId }
                    if (nodeId !in forced) forced += nodeId
                }

                nodeId in forced -> {
                    forced.removeAll { it == nodeId }
                }

                else -> {
                    excluded += nodeId
                }
            }
            cur.copy(excludedIds = excluded, forceIncludedIds = forced)
        }
    }

    fun setNodeSpeciesOverride(nodeId: String, species: String) {
        if (species !in MapSpecies.ALL) return
        mutateOverrides { cur ->
            val isCustom = cur.customNodes.any { it.id == nodeId }
            if (isCustom) {
                val updatedCustom = cur.customNodes.map { node ->
                    if (node.id == nodeId) node.copy(species = species) else node
                }
                val cleanedOverrides = cur.typeOverrides - nodeId
                cur.copy(customNodes = updatedCustom, typeOverrides = cleanedOverrides)
            } else {
                val rawSpecies = _uiState.value.rawObjects.firstOrNull { it.id == nodeId }?.species
                val nextMap = cur.typeOverrides.toMutableMap()
                if (rawSpecies == species) {
                    nextMap.remove(nodeId)
                } else {
                    nextMap[nodeId] = species
                }
                cur.copy(typeOverrides = nextMap)
            }
        }
        dismissNodeDialog()
    }

    fun deleteCustomNode(nodeId: String) {
        mutateOverrides { cur ->
            cur.copy(
                customNodes = cur.customNodes.filterNot { it.id == nodeId },
                excludedIds = cur.excludedIds.filterNot { it == nodeId },
                forceIncludedIds = cur.forceIncludedIds.filterNot { it == nodeId },
                typeOverrides = cur.typeOverrides - nodeId,
            )
        }
        dismissNodeDialog()
    }

    fun addIncludeZone(
        x: Float,
        y: Float,
        w: Float,
        h: Float,
        defaultLabel: String,
    ) {
        val probe = MapZone(
            id = "inc_001",
            label = defaultLabel,
            x = round2(x),
            y = round2(y),
            w = round2(w),
            h = round2(h),
            tasks = listOf(_uiState.value.activeTaskTag),
        ).normalized()
        if (probe.w < MIN_ZONE_SIZE_TILES && probe.h < MIN_ZONE_SIZE_TILES) return
        val taskTag = _uiState.value.activeTaskTag
        mutateOverrides { cur ->
            val raw = probe.copy(
                id = nextZoneId("inc", cur.includeZones),
                tasks = listOf(taskTag),
            )
            cur.copy(includeZones = cur.includeZones + raw)
        }
    }

    fun addExcludeZone(
        x: Float,
        y: Float,
        w: Float,
        h: Float,
        defaultLabel: String,
    ) {
        val probe = MapZone(
            id = "exc_001",
            label = defaultLabel,
            x = round2(x),
            y = round2(y),
            w = round2(w),
            h = round2(h),
            tasks = listOf(_uiState.value.activeTaskTag),
        ).normalized()
        if (probe.w < MIN_ZONE_SIZE_TILES && probe.h < MIN_ZONE_SIZE_TILES) return
        val taskTag = _uiState.value.activeTaskTag
        mutateOverrides { cur ->
            val raw = probe.copy(
                id = nextZoneId("exc", cur.excludeZones),
                tasks = listOf(taskTag),
            )
            cur.copy(excludeZones = cur.excludeZones + raw)
        }
    }

    fun renameZone(isInclude: Boolean, zoneId: String, newLabel: String) {
        val trimmed = newLabel.trim().take(48)
        if (trimmed.isEmpty()) return
        mutateOverrides { cur ->
            if (isInclude) {
                cur.copy(includeZones = cur.includeZones.map { if (it.id == zoneId) it.copy(label = trimmed) else it })
            } else {
                cur.copy(excludeZones = cur.excludeZones.map { if (it.id == zoneId) it.copy(label = trimmed) else it })
            }
        }
    }

    fun setActiveTaskTag(taskTag: String) {
        val normalized = taskTag.trim()
        if (normalized.isEmpty() || normalized == _uiState.value.activeTaskTag) return
        _uiState.update { cur ->
            val evaluated = IslandTargetFilter.evaluate(
                objects = cur.rawObjects,
                overrides = cur.overrides,
                taskTag = normalized,
                completedIds = cur.dailyProgress.completedIds,
            )
            cur.copy(activeTaskTag = normalized, evaluated = evaluated)
        }
    }

    fun toggleZoneTaskScope(isInclude: Boolean, zoneId: String) {
        val fallbackTag = _uiState.value.activeTaskTag.ifBlank { MapFilterConstants.TASK_WOODCUTTING }
        mutateOverrides { cur ->
            val mapper: (MapZone) -> MapZone = { zone ->
                if (zone.id != zoneId) {
                    zone
                } else {
                    val isAll = MapFilterConstants.TASK_ALL in zone.tasks
                    zone.copy(
                        tasks = if (isAll) {
                            listOf(fallbackTag)
                        } else {
                            listOf(MapFilterConstants.TASK_ALL)
                        },
                    )
                }
            }
            if (isInclude) {
                cur.copy(includeZones = cur.includeZones.map(mapper))
            } else {
                cur.copy(excludeZones = cur.excludeZones.map(mapper))
            }
        }
    }

    fun setZoneTaskScope(isInclude: Boolean, zoneId: String, tasks: List<String>) {
        val cleaned = tasks.map { it.trim() }.filter { it.isNotEmpty() }.distinct()
        if (cleaned.isEmpty()) return
        mutateOverrides { cur ->
            val mapper: (MapZone) -> MapZone = { zone ->
                if (zone.id == zoneId) zone.copy(tasks = cleaned) else zone
            }
            if (isInclude) {
                cur.copy(includeZones = cur.includeZones.map(mapper))
            } else {
                cur.copy(excludeZones = cur.excludeZones.map(mapper))
            }
        }
    }

    fun deleteZone(isInclude: Boolean, zoneId: String) {
        mutateOverrides { cur ->
            if (isInclude) {
                cur.copy(includeZones = cur.includeZones.filterNot { it.id == zoneId })
            } else {
                cur.copy(excludeZones = cur.excludeZones.filterNot { it.id == zoneId })
            }
        }
    }

    fun addCustomNode(x: Float, y: Float, species: String = _uiState.value.addNodeSpecies) {
        if (species == MapSpecies.START_POINT) {
            setTaskStartPoint(x, y)
            return
        }
        val safeSpecies = species.takeIf { it in MapSpecies.ALL } ?: MapSpecies.FRUIT
        mutateOverrides { cur ->
            val id = nextCustomNodeId(cur.customNodes)
            val node = CustomMapNode(
                id = id,
                species = safeSpecies,
                x = round2(x),
                y = round2(y),
                note = "",
            )
            cur.copy(customNodes = cur.customNodes + node)
        }
    }

    /** 标定或更新指定任务的地图寻路开始点（每个任务至多保留 1 个开始点）。 */
    fun setTaskStartPoint(
        x: Float,
        y: Float,
        taskTag: String = _uiState.value.activeTaskTag,
    ) {
        val safeTag = taskTag.trim().ifEmpty { MapFilterConstants.TASK_WOODCUTTING }
        mutateOverrides(successResId = R.string.map_msg_start_point_saved) { cur ->
            val filtered = cur.startPoints.filterNot { it.taskTag.equals(safeTag, ignoreCase = true) }
            val nextPt = TaskStartPoint(
                taskTag = safeTag,
                x = round2(x),
                y = round2(y),
                yawDeg = 0f,
                hasYaw = false,
                label = safeTag,
            )
            cur.copy(startPoints = filtered + nextPt)
        }
    }

    fun removeTaskStartPoint(taskTag: String) {
        if (taskTag.isBlank()) return
        mutateOverrides { cur ->
            cur.copy(startPoints = cur.startPoints.filterNot { it.taskTag.equals(taskTag, ignoreCase = true) })
        }
    }

    /** 笔刷切换网格通行覆写：同类型再刷一次即擦除，否则覆写为目标类型。 */
    fun toggleCellOverride(gx: Int, gy: Int, kind: String = _uiState.value.blockBrushKind) {
        val meta = _uiState.value.meta ?: return
        if (gx < 0 || gy < 0 || gx >= meta.gridW || gy >= meta.gridH) return
        if (kind !in CellOverrideKind.ALL) return
        mutateOverrides { cur ->
            val existing = cur.cellOverrides.firstOrNull { it.gx == gx && it.gy == gy }
            val next = cur.cellOverrides.filterNot { it.gx == gx && it.gy == gy }.toMutableList()
            if (existing?.kind != kind) {
                next += CellOverride(gx = gx, gy = gy, kind = kind)
            }
            cur.copy(cellOverrides = next)
        }
    }

    fun clearZones() {
        val cur = _uiState.value.overrides
        if (cur.includeZones.isEmpty() && cur.excludeZones.isEmpty()) return
        mutateOverrides(successResId = R.string.map_msg_zones_cleared) {
            it.copy(includeZones = emptyList(), excludeZones = emptyList())
        }
    }

    fun resetFalsePositives() {
        if (_uiState.value.overrides.runtimeFalsePositives.isEmpty()) return
        mutateOverrides(successResId = R.string.map_msg_fp_reset) {
            it.copy(runtimeFalsePositives = emptyList())
        }
    }

    fun undo() {
        val state = _uiState.value
        if (!canMutateCurrentIsland(state)) return
        val islandId = state.selectedIslandId ?: return
        val previous = undoStack.removeLastOrNull() ?: return
        applyAndPersistOverrides(
            islandId = islandId,
            expectedGeneration = state.publishedGeneration,
            expectedBaseRevision = state.lastSavedRevision,
            next = previous.copy(revision = state.lastSavedRevision),
            rebaseTransform = null,
            customSuccessResId = R.string.map_msg_undone,
        )
    }

    /** 按发起导出时冻结的 [islandId] 在 IO 协程内统一开流、写入与 `.use` 关流，防止异步切岛或主线程开流泄漏。 */
    fun exportIslandZip(islandId: String, openOutput: () -> OutputStream) {
        viewModelScope.launch {
            val result = withContext(ioDispatcher) {
                runCatching {
                    val dir = repository.islandDirOrNull(islandId)
                    if (dir == null || !dir.isDirectory) return@runCatching 0
                    openOutput().use { output ->
                        repository.exportIslandZip(islandId, output)
                    }
                }
            }
            result.onSuccess { count ->
                if (count > 0) {
                    postMessage(R.string.map_msg_export_ok, listOf(count))
                } else {
                    postMessage(R.string.map_msg_export_empty, isError = true)
                }
            }.onFailure { err ->
                Timber.w(err, "Failed to export island zip: %s", islandId)
                postMessage(R.string.map_msg_export_failed, isError = true)
            }
        }
    }

    fun exportCurrentIslandZip(output: OutputStream) {
        val islandId = _uiState.value.selectedIslandId
        if (islandId == null) {
            runCatching { output.close() }
            return
        }
        viewModelScope.launch {
            val result = withContext(ioDispatcher) {
                runCatching {
                    output.use { out ->
                        repository.exportIslandZip(islandId, out)
                    }
                }
            }
            result.onSuccess { count ->
                if (count > 0) {
                    postMessage(R.string.map_msg_export_ok, listOf(count))
                } else {
                    postMessage(R.string.map_msg_export_empty, isError = true)
                }
            }.onFailure { err ->
                Timber.w(err, "Failed to export island zip: %s", islandId)
                postMessage(R.string.map_msg_export_failed, isError = true)
            }
        }
    }

    /** 在 IO 协程内统一打开、读取并 `.use` 关闭 SAF 输入流，避免主线程阻塞或提前异常泄漏流句柄。 */
    fun importIslandZip(openInput: () -> InputStream) {
        viewModelScope.launch {
            val result = withContext(ioDispatcher) {
                runCatching {
                    openInput().use { input ->
                        repository.importIslandZip(input)
                    }
                }
            }
            result.onSuccess { imported ->
                postMessage(R.string.map_msg_import_ok, listOf(imported.islandId, imported.importedFiles.size))
                refreshIslands(preferredIslandId = imported.islandId)
            }.onFailure { err ->
                Timber.w(err, "Failed to import island zip")
                postMessage(R.string.map_msg_import_failed, isError = true)
            }
        }
    }

    fun importIslandZip(input: InputStream) {
        importIslandZip { input }
    }

    private fun canMutateCurrentIsland(state: IslandMapUiState): Boolean =
        state.selectedIslandId != null &&
            state.meta != null &&
            !state.isLoading &&
            state.loadingIslandId == null

    private fun mutateOverrides(
        @StringRes successResId: Int? = null,
        transform: (UserMapOverrides) -> UserMapOverrides,
    ) {
        val state = _uiState.value
        if (!canMutateCurrentIsland(state)) return
        val islandId = state.selectedIslandId ?: return
        val before = state.overrides
        val after = transform(before)
        if (after == before) return
        if (undoStack.size >= MAX_UNDO_SNAPSHOTS) {
            undoStack.removeFirst()
        }
        undoStack.addLast(before)
        applyAndPersistOverrides(
            islandId = islandId,
            expectedGeneration = state.publishedGeneration,
            expectedBaseRevision = state.lastSavedRevision,
            next = after,
            rebaseTransform = transform,
            customSuccessResId = successResId,
        )
    }

    private fun applyAndPersistOverrides(
        islandId: String,
        expectedGeneration: Long,
        expectedBaseRevision: Long,
        next: UserMapOverrides,
        rebaseTransform: ((UserMapOverrides) -> UserMapOverrides)?,
        @StringRes customSuccessResId: Int? = null,
    ) {
        _uiState.update { cur ->
            if (cur.selectedIslandId != islandId || cur.publishedGeneration != expectedGeneration) {
                return@update cur
            }
            val merged = IslandTargetFilter.mergeObjects(cur.rawObjects, next)
            val evaluated = IslandTargetFilter.evaluate(
                objects = cur.rawObjects,
                overrides = next,
                taskTag = cur.activeTaskTag,
                completedIds = cur.dailyProgress.completedIds,
            )
            cur.copy(
                overrides = next,
                mergedObjects = merged,
                evaluated = evaluated,
                undoDepth = undoStack.size,
            )
        }
        pendingSaves.incrementAndGet()
        viewModelScope.launch {
            try {
                saveMutex.withLock {
                    val savedResult = withContext(ioDispatcher) {
                        runCatching {
                            if (rebaseTransform != null) {
                                repository.updateOverridesOptimistically(
                                    islandId = islandId,
                                    expectedRevision = expectedBaseRevision,
                                    optimisticSnapshot = next,
                                    transform = rebaseTransform,
                                )
                            } else {
                                // undo 属于整份快照回退，严禁覆盖外部（如浮窗）新提交的版本；冲突时显式回读
                                repository.saveOverrides(
                                    islandId = islandId,
                                    overrides = next,
                                    expectedRevision = expectedBaseRevision,
                                )
                            }
                        }
                    }
                    val remainingPending = pendingSaves.get() - 1
                    savedResult.onSuccess { saved ->
                        _uiState.update { cur ->
                            if (cur.selectedIslandId != islandId || cur.publishedGeneration != expectedGeneration) {
                                return@update cur
                            }
                            // 若无更晚的本地乐观队列，直接同步权威 saved（包含重放合并后的浮窗修改）
                            val effectiveOverrides = if (remainingPending == 0) {
                                saved
                            } else {
                                cur.overrides.copy(revision = saved.revision)
                            }
                            val merged = if (remainingPending == 0) {
                                IslandTargetFilter.mergeObjects(cur.rawObjects, effectiveOverrides)
                            } else {
                                cur.mergedObjects
                            }
                            val evaluated = if (remainingPending == 0) {
                                IslandTargetFilter.evaluate(
                                    objects = cur.rawObjects,
                                    overrides = effectiveOverrides,
                                    taskTag = cur.activeTaskTag,
                                    completedIds = cur.dailyProgress.completedIds,
                                )
                            } else {
                                cur.evaluated
                            }
                            val updatedList = cur.islands.map { summary ->
                                if (summary.islandId == islandId) {
                                    summary.copy(
                                        overrideRevision = saved.revision,
                                        includeZoneCount = saved.includeZones.size,
                                        excludeZoneCount = saved.excludeZones.size,
                                        objectCount = merged.size,
                                        treeCount = evaluated.totalTrees,
                                    )
                                } else {
                                    summary
                                }
                            }
                            cur.copy(
                                islands = updatedList,
                                overrides = effectiveOverrides,
                                mergedObjects = merged,
                                evaluated = evaluated,
                                lastSavedRevision = saved.revision,
                            )
                        }
                        if (customSuccessResId != null) {
                            postMessage(customSuccessResId)
                        } else {
                            postMessage(R.string.map_msg_saved_rev, listOf(saved.revision))
                        }
                    }.onFailure { err ->
                        Timber.e(err, "Failed to persist overrides for island %s", islandId)
                        // 落盘失败或整快照版本冲突时回读磁盘权威快照，绝不把未落盘修改伪装成已保存
                        val authoritative = (err as? OverrideRevisionConflictException)?.latestOverrides
                            ?: withContext(ioDispatcher) {
                                runCatching { repository.loadOverrides(islandId) }.getOrNull()
                            }
                        if (authoritative != null && remainingPending == 0) {
                            if (rebaseTransform != null && undoStack.isNotEmpty()) {
                                undoStack.removeLastOrNull()
                            }
                            _uiState.update { cur ->
                                if (cur.selectedIslandId != islandId || cur.publishedGeneration != expectedGeneration) {
                                    return@update cur
                                }
                                val merged = IslandTargetFilter.mergeObjects(cur.rawObjects, authoritative)
                                val evaluated = IslandTargetFilter.evaluate(
                                    objects = cur.rawObjects,
                                    overrides = authoritative,
                                    taskTag = cur.activeTaskTag,
                                    completedIds = cur.dailyProgress.completedIds,
                                )
                                cur.copy(
                                    overrides = authoritative,
                                    mergedObjects = merged,
                                    evaluated = evaluated,
                                    undoDepth = undoStack.size,
                                    lastSavedRevision = authoritative.revision,
                                )
                            }
                        }
                        postMessage(R.string.map_msg_save_failed, isError = true)
                    }
                }
            } finally {
                pendingSaves.decrementAndGet()
            }
        }
    }

    private fun postMessage(
        @StringRes resId: Int,
        args: List<Any> = emptyList(),
        isError: Boolean = false,
    ) {
        messageSeq++
        _uiState.update {
            it.copy(statusMessage = MapStatusMessage(id = messageSeq, resId = resId, args = args, isError = isError))
        }
    }

    override fun onCleared() {
        stopLivePolling()
        super.onCleared()
    }

    companion object {
        const val MAX_UNDO_SNAPSHOTS = 30
        const val DEFAULT_POLL_INTERVAL_MS = 250L
        private const val MIN_ZONE_SIZE_TILES = 0.25f

        private fun round2(value: Float): Float = kotlin.math.round(value * 100f) / 100f

        private fun nextZoneId(prefix: String, existing: List<MapZone>): String {
            val used = existing.mapTo(HashSet(existing.size)) { it.id }
            var idx = existing.size + 1
            while (true) {
                val candidate = String.format(Locale.ROOT, "%s_%03d", prefix, idx)
                if (candidate !in used) return candidate
                idx++
            }
        }

        private fun nextCustomNodeId(existing: List<CustomMapNode>): String {
            val used = existing.mapTo(HashSet(existing.size)) { it.id }
            var idx = existing.size + 1
            while (true) {
                val candidate = String.format(Locale.ROOT, "user_%03d", idx)
                if (candidate !in used) return candidate
                idx++
            }
        }
    }
}
