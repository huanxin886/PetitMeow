package com.aliothmoon.maafw.announcement

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.settings.AppSettingsGateway
import com.aliothmoon.maafw.util.HttpClientHelper
import com.aliothmoon.maafw.util.ResponseTooLargeException
import com.aliothmoon.maafw.util.readBodyCapped
import io.github.huanxin886.petitmeow.core.json.AppJson
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import okhttp3.HttpUrl.Companion.toHttpUrlOrNull
import timber.log.Timber
import java.io.IOException
import java.util.Locale

/**
 * 在线公告两阶段增量同步仓库：
 * 1. Stage 1：携带 `If-None-Match` 请求轻量索引 `/api/v1/public/announcements/index`（304 零正文开销）；
 * 2. 客户端本地按版本号、通道与时间窗筛选，仅对缺失或 `contentVersion` / `revision` 变更的活跃 ID 发起 Stage 2 批量拉取；
 * 3. 网络或协议异常时保留本地有效缓存并进入离线降级态，绝不清空既有缓存或崩掉界面。
 */
class AnnouncementRepository internal constructor(
    private val store: AnnouncementStore,
    private val httpClientHelper: HttpClientHelper,
    private val appSettings: AppSettingsGateway,
    private val baseUrl: String = PRODUCTION_BASE_URL,
    private val enforceProductionHost: Boolean = true,
    private val currentVersionProvider: () -> String = { BuildConfig.VERSION_NAME },
    private val localeProvider: () -> Locale = { Locale.getDefault() },
    private val clockMillis: () -> Long = System::currentTimeMillis,
    private val ioDispatcher: CoroutineDispatcher = MaaDispatchers.IO,
) {
    constructor(
        store: AnnouncementStore,
        httpClientHelper: HttpClientHelper,
        appSettings: AppSettingsGateway,
    ) : this(
        store = store,
        httpClientHelper = httpClientHelper,
        appSettings = appSettings,
        baseUrl = PRODUCTION_BASE_URL,
        enforceProductionHost = true,
    )

    private val mutex = Mutex()
    private var loadedFromDisk = false
    private var cacheSnapshot = AnnouncementCacheSnapshot()
    private var readState = AnnouncementReadState()
    /** 当前进程会话是否已消费过自动弹窗名额（严格保障单会话最多自动弹出 1 条，绝不连环弹窗）。 */
    private var sessionPopupConsumed = false

    private val _uiState = MutableStateFlow(AnnouncementUiState())
    val uiState: StateFlow<AnnouncementUiState> = _uiState.asStateFlow()

    /** 纯离线加载本地缓存与已读态，不触发任何网络请求。 */
    suspend fun ensureOfflineLoaded() {
        mutex.withLock {
            ensureLoadedLocked()
            publishStateLocked(
                syncStatus = _uiState.value.syncStatus.takeUnless { it == AnnouncementSyncStatus.SYNCING }
                    ?: AnnouncementSyncStatus.IDLE,
                lastError = _uiState.value.lastError,
            )
        }
    }

    /** 启动阶段自动同步入口：遵守 `autoFetchAnnouncements` 开关与 15 分钟冷却。 */
    suspend fun syncOnStartupIfEnabled() {
        sync(force = false)
    }

    /** 用户手动刷新入口：无视自动开关与 15 分钟冷却，立即向服务端校验最新公告。 */
    suspend fun refreshNow() {
        sync(force = true)
    }

    /** 执行两阶段增量同步；[force] 为 true 时跳过自动开关和冷却检查。 */
    suspend fun sync(force: Boolean = false) {
        if (!force) {
            appSettings.loaded.first { it }
        }
        mutex.withLock {
            ensureLoadedLocked()
            val now = clockMillis()

            if (!force) {
                if (!appSettings.autoFetchAnnouncements.value) {
                    publishStateLocked(syncStatus = AnnouncementSyncStatus.IDLE, lastError = null)
                    return
                }
                val lastSync = cacheSnapshot.lastSyncEpochMs
                if (lastSync != null && now >= lastSync && (now - lastSync) < AUTO_SYNC_COOLDOWN_MS) {
                    publishStateLocked(syncStatus = AnnouncementSyncStatus.IDLE, lastError = null)
                    return
                }
            }

            val normalizedBase = validateAndNormalizeBaseUrl()
            if (normalizedBase == null) {
                publishFailureLocked(AnnouncementSyncError.UNTRUSTED_ENDPOINT)
                return
            }

            publishStateLocked(syncStatus = AnnouncementSyncStatus.SYNCING, lastError = null)

            try {
                performTwoStageSyncLocked(normalizedBase = normalizedBase, nowEpochMs = now)
            } catch (e: CancellationException) {
                publishStateLocked(syncStatus = AnnouncementSyncStatus.IDLE, lastError = _uiState.value.lastError)
                throw e
            } catch (e: ResponseTooLargeException) {
                Timber.w(e, "Announcement response exceeded max size cap")
                publishFailureLocked(AnnouncementSyncError.RESPONSE_TOO_LARGE)
            } catch (e: InvalidAnnouncementSchemaException) {
                Timber.w(e, "Announcement payload schema invalid")
                publishFailureLocked(AnnouncementSyncError.INVALID_SCHEMA)
            } catch (e: AnnouncementHttpException) {
                Timber.w(e, "Announcement HTTP error: status=%d", e.statusCode)
                publishFailureLocked(AnnouncementSyncError.HTTP_ERROR)
            } catch (e: IOException) {
                Timber.w(e, "Announcement network sync failed")
                publishFailureLocked(AnnouncementSyncError.NETWORK)
            } catch (e: Exception) {
                Timber.w(e, "Unexpected announcement sync error")
                publishFailureLocked(AnnouncementSyncError.INVALID_SCHEMA)
            }
        }
    }

    /** 标记指定公告在当前 [revision] 已读（同时记录同版本弹窗已确认，避免刚在中心读完又弹窗）。 */
    suspend fun markRead(id: String, revision: Int) {
        if (!AnnouncementRules.isValidAnnouncementId(id) || revision < 1) return
        mutex.withLock {
            ensureLoadedLocked()
            val currentRead = readState.readRevisions[id] ?: 0
            val currentAck = readState.popupAckRevisions[id] ?: 0
            if (currentRead >= revision && currentAck >= revision) return

            val nextRead = LinkedHashMap(readState.readRevisions).apply {
                remove(id)
                put(id, maxOf(currentRead, revision))
            }
            val nextAck = LinkedHashMap(readState.popupAckRevisions).apply {
                remove(id)
                put(id, maxOf(currentAck, revision))
            }
            readState = readState.copy(readRevisions = nextRead, popupAckRevisions = nextAck)
            val activeIds = cacheSnapshot.indexItems.mapTo(HashSet()) { it.id }
            store.saveReadState(readState, activeIds)
            publishStateLocked(syncStatus = _uiState.value.syncStatus, lastError = _uiState.value.lastError)
        }
    }

    /** 一键将当前对本机生效的全部公告标为已读并确认弹窗。 */
    suspend fun markAllRead() {
        mutex.withLock {
            ensureLoadedLocked()
            val currentItems = buildCurrentDisplayItemsLocked(clockMillis())
            if (currentItems.isEmpty()) return

            val nextRead = LinkedHashMap(readState.readRevisions)
            val nextAck = LinkedHashMap(readState.popupAckRevisions)
            var changed = false
            for (item in currentItems) {
                val prevRead = nextRead[item.id] ?: 0
                if (prevRead < item.revision) {
                    nextRead.remove(item.id)
                    nextRead[item.id] = item.revision
                    changed = true
                }
                val prevAck = nextAck[item.id] ?: 0
                if (prevAck < item.revision) {
                    nextAck.remove(item.id)
                    nextAck[item.id] = item.revision
                    changed = true
                }
            }
            if (!changed) return

            readState = readState.copy(readRevisions = nextRead, popupAckRevisions = nextAck)
            val activeIds = cacheSnapshot.indexItems.mapTo(HashSet()) { it.id }
            store.saveReadState(readState, activeIds)
            publishStateLocked(syncStatus = _uiState.value.syncStatus, lastError = _uiState.value.lastError)
        }
    }

    /**
     * 确认首屏弹窗：同步写入 `popupAckRevisions` 与 `readRevisions`（消除对应红点未读态），
     * 并标记本会话弹窗名额已消耗，避免队列中其余 `popupMode=once` 公告在同一次会话内连环弹出。
     */
    suspend fun acknowledgePopup(id: String, revision: Int) {
        if (!AnnouncementRules.isValidAnnouncementId(id) || revision < 1) return
        mutex.withLock {
            ensureLoadedLocked()
            sessionPopupConsumed = true
            val currentRead = readState.readRevisions[id] ?: 0
            val currentAck = readState.popupAckRevisions[id] ?: 0
            if (currentRead < revision || currentAck < revision) {
                val nextRead = LinkedHashMap(readState.readRevisions).apply {
                    remove(id)
                    put(id, maxOf(currentRead, revision))
                }
                val nextAck = LinkedHashMap(readState.popupAckRevisions).apply {
                    remove(id)
                    put(id, maxOf(currentAck, revision))
                }
                readState = readState.copy(readRevisions = nextRead, popupAckRevisions = nextAck)
                val activeIds = cacheSnapshot.indexItems.mapTo(HashSet()) { it.id }
                store.saveReadState(readState, activeIds)
            }
            publishStateLocked(syncStatus = _uiState.value.syncStatus, lastError = _uiState.value.lastError)
        }
    }

    private suspend fun ensureLoadedLocked() {
        if (loadedFromDisk) return
        cacheSnapshot = store.loadCache()
        readState = store.loadReadState()
        loadedFromDisk = true
    }

    private fun validateAndNormalizeBaseUrl(): String? {
        val trimmed = baseUrl.trim().trimEnd('/')
        val parsed = trimmed.toHttpUrlOrNull() ?: return null
        if (enforceProductionHost) {
            if (!parsed.isHttps) return null
            if (!parsed.host.equals(PRODUCTION_HOST, ignoreCase = true)) return null
        }
        return trimmed
    }

    private data class DeltaFetchResult(
        val fetched: Map<String, AnnouncementDetail>,
        val error: Exception? = null,
    )

    /** 计算在当前客户端版本与时刻下生效、且本地缺失或 `contentVersion` / `revision` 已变化的待拉取 ID 列表。 */
    internal fun computeDeltaIds(
        indexItems: List<AnnouncementIndexItem>,
        detailsById: Map<String, AnnouncementDetail>,
        currentVersion: String,
        nowEpochMs: Long,
    ): List<String> = indexItems
        .filter { AnnouncementRules.matchesTargeting(it, currentVersion, nowEpochMs) }
        .filter { idx ->
            val cached = detailsById[idx.id]
            cached == null ||
                cached.contentVersion != idx.contentVersion ||
                cached.revision != idx.revision
        }
        .map { it.id }

    private suspend fun performTwoStageSyncLocked(normalizedBase: String, nowEpochMs: Long) {
        val indexHeaders = buildMap {
            put("Accept", "application/json")
            cacheSnapshot.etag?.takeIf(String::isNotBlank)?.let { put("If-None-Match", it) }
        }
        val indexUrl = "$normalizedBase$INDEX_PATH"
        val (indexCode, responseEtag, indexBody) = httpClientHelper
            .getNoRedirect(url = indexUrl, headers = indexHeaders)
            .use { resp ->
                when (resp.code) {
                    HTTP_NOT_MODIFIED -> Triple(HTTP_NOT_MODIFIED, null, null)
                    HTTP_OK -> Triple(
                        HTTP_OK,
                        resp.header("ETag")?.trim()?.takeIf(String::isNotEmpty),
                        resp.readBodyCapped(MAX_RESPONSE_BYTES),
                    )
                    else -> Triple(resp.code, null, null)
                }
            }

        val currentVersion = currentVersionProvider()

        if (indexCode == HTTP_NOT_MODIFIED) {
            // 304 仅代表服务端索引未变；若本地时间窗刚跨过 startsAt、升级后满足 minVersion 或上次部分缺漏，仍需自愈补拉
            val deltaIds = computeDeltaIds(
                indexItems = cacheSnapshot.indexItems,
                detailsById = cacheSnapshot.detailsById,
                currentVersion = currentVersion,
                nowEpochMs = nowEpochMs,
            )
            if (deltaIds.isEmpty()) {
                cacheSnapshot = cacheSnapshot.copy(lastSyncEpochMs = nowEpochMs)
                store.saveCache(cacheSnapshot)
                publishStateLocked(syncStatus = AnnouncementSyncStatus.IDLE, lastError = null)
                return
            }

            val deltaResult = fetchDetailsDelta(normalizedBase, deltaIds)
            val mergedDetails = LinkedHashMap(cacheSnapshot.detailsById)
            mergedDetails.putAll(deltaResult.fetched)
            val activeIndexIds = cacheSnapshot.indexItems.mapTo(HashSet(cacheSnapshot.indexItems.size)) { it.id }
            mergedDetails.keys.retainAll(activeIndexIds)

            cacheSnapshot = cacheSnapshot.copy(
                lastSyncEpochMs = nowEpochMs,
                detailsById = mergedDetails,
            )
            store.saveCache(cacheSnapshot)
            deltaResult.error?.let { throw it }
            publishStateLocked(syncStatus = AnnouncementSyncStatus.IDLE, lastError = null)
            return
        }

        if (indexCode != HTTP_OK || indexBody == null) {
            throw AnnouncementHttpException(indexCode)
        }

        val parsedIndex = decodeIndexResponse(indexBody)

        val validIndexItems = LinkedHashMap<String, AnnouncementIndexItem>()
        for (item in parsedIndex.items) {
            if (!AnnouncementRules.isValidAnnouncementId(item.id)) continue
            if (item.revision < 1 || item.contentVersion < 1) continue
            validIndexItems[item.id] = item
            if (validIndexItems.size >= MAX_INDEX_ITEMS) break
        }
        val normalizedIndexList = validIndexItems.values.toList()

        // 仅对本机当前版本/通道/时间窗命中的公告计算增量详情清单，节省带宽
        val deltaIds = computeDeltaIds(
            indexItems = normalizedIndexList,
            detailsById = cacheSnapshot.detailsById,
            currentVersion = currentVersion,
            nowEpochMs = nowEpochMs,
        )

        val mergedDetails = LinkedHashMap(cacheSnapshot.detailsById)
        val deltaResult = if (deltaIds.isNotEmpty()) {
            fetchDetailsDelta(normalizedBase, deltaIds)
        } else {
            DeltaFetchResult(emptyMap())
        }
        mergedDetails.putAll(deltaResult.fetched)

        // 裁剪已从服务端索引下线的过期详情，保持磁盘缓存紧凑有界
        val serverIndexIds = validIndexItems.keys
        mergedDetails.keys.retainAll(serverIndexIds)

        // 仅当本次全部 deltaIds 均拿到匹配 revision 与 contentVersion 的完整详情且无错误时，才推进 ETag
        val allDeltaSatisfied = deltaResult.error == null && deltaIds.all { id ->
            val idx = validIndexItems[id] ?: return@all false
            val det = mergedDetails[id] ?: return@all false
            det.revision == idx.revision && det.contentVersion == idx.contentVersion
        }
        val nextEtag = if (allDeltaSatisfied) responseEtag ?: cacheSnapshot.etag else cacheSnapshot.etag

        cacheSnapshot = AnnouncementCacheSnapshot(
            schemaVersion = AnnouncementCacheSnapshot.SCHEMA_VERSION,
            etag = nextEtag,
            lastSyncEpochMs = nowEpochMs,
            indexItems = normalizedIndexList,
            detailsById = mergedDetails,
        )
        store.saveCache(cacheSnapshot)
        deltaResult.error?.let { throw it }
        publishStateLocked(syncStatus = AnnouncementSyncStatus.IDLE, lastError = null)
    }

    private suspend fun fetchDetailsDelta(
        normalizedBase: String,
        deltaIds: List<String>,
    ): DeltaFetchResult {
        val fetched = LinkedHashMap<String, AnnouncementDetail>()
        val headers = mapOf("Accept" to "application/json")
        var firstError: Exception? = null

        for (chunk in deltaIds.chunked(BATCH_CHUNK_SIZE)) {
            val chunkSet = chunk.toHashSet()
            val batchUrl = "$normalizedBase$BATCH_PATH"
            try {
                val (batchCode, batchBody) = try {
                    httpClientHelper
                        .getNoRedirect(
                            url = batchUrl,
                            query = mapOf("ids" to chunk.joinToString(",")),
                            headers = headers,
                        )
                        .use { resp ->
                            if (resp.code == HTTP_OK) {
                                HTTP_OK to resp.readBodyCapped(MAX_RESPONSE_BYTES)
                            } else {
                                resp.code to null
                            }
                        }
                } catch (e: ResponseTooLargeException) {
                    // 多条大公告合并响应可能超出 256 KiB：平滑降级到逐条拉取（单条仍受 256 KiB 硬上限保护）
                    Timber.w(e, "Announcement batch response exceeded %d bytes; falling back per-id", MAX_RESPONSE_BYTES)
                    HTTP_BATCH_TOO_LARGE_FALLBACK to null
                }

                if (batchCode == HTTP_OK && batchBody != null) {
                    val parsed = decodeBatchResponse(batchBody)
                    if (parsed.missingIds.isNotEmpty()) {
                        Timber.w("Announcement batch response reported missingIds=%s", parsed.missingIds)
                    }
                    for (detail in parsed.items) {
                        if (AnnouncementRules.isValidAnnouncementId(detail.id) && detail.id in chunkSet) {
                            fetched[detail.id] = detail
                        }
                    }
                } else {
                    if (batchCode != HTTP_BATCH_TOO_LARGE_FALLBACK) {
                        Timber.d("Announcement batch endpoint returned HTTP %d; falling back per-id", batchCode)
                    }
                    val fallbackResult = fetchDetailsIndividually(normalizedBase, chunk, headers)
                    fetched.putAll(fallbackResult.fetched)
                    if (firstError == null && fallbackResult.error != null) {
                        firstError = fallbackResult.error
                    }
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                if (firstError == null) {
                    firstError = e
                }
            }
        }
        return DeltaFetchResult(fetched = fetched, error = firstError)
    }

    private suspend fun fetchDetailsIndividually(
        normalizedBase: String,
        ids: List<String>,
        headers: Map<String, String>,
    ): DeltaFetchResult {
        val fetched = LinkedHashMap<String, AnnouncementDetail>()
        var firstError: Exception? = null

        for (id in ids) {
            val singleUrl = "$normalizedBase$SINGLE_PATH_PREFIX$id"
            try {
                val (code, body) = httpClientHelper
                    .getNoRedirect(url = singleUrl, headers = headers)
                    .use { resp ->
                        if (resp.code == HTTP_OK) {
                            HTTP_OK to resp.readBodyCapped(MAX_RESPONSE_BYTES)
                        } else {
                            resp.code to null
                        }
                    }
                when (code) {
                    HTTP_OK -> {
                        val detail = body?.let { decodeSingleResponse(it, expectedId = id) }
                        if (detail != null) {
                            fetched[detail.id] = detail
                        }
                    }
                    HTTP_NOT_FOUND -> {
                        Timber.w("Announcement single fallback returned 404 for id=%s", id)
                    }
                    else -> {
                        if (firstError == null) {
                            firstError = AnnouncementHttpException(code)
                        }
                    }
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                if (firstError == null) {
                    firstError = e
                }
            }
        }
        return DeltaFetchResult(fetched = fetched, error = firstError)
    }

    private suspend fun decodeIndexResponse(raw: String): AnnouncementIndexResponse =
        withContext(ioDispatcher) {
            val parsed = runCatching {
                AppJson.Lenient.decodeFromString<AnnouncementIndexResponse>(raw)
            }.getOrElse { throw InvalidAnnouncementSchemaException("Failed to decode index response", it) }
            if (!parsed.ok || parsed.schemaVersion != EXPECTED_SCHEMA_VERSION) {
                throw InvalidAnnouncementSchemaException(
                    "Invalid index response envelope: ok=${parsed.ok}, schemaVersion=${parsed.schemaVersion}",
                )
            }
            parsed
        }

    private suspend fun decodeBatchResponse(raw: String): AnnouncementBatchResponse =
        withContext(ioDispatcher) {
            val parsed = runCatching {
                AppJson.Lenient.decodeFromString<AnnouncementBatchResponse>(raw)
            }.getOrElse { throw InvalidAnnouncementSchemaException("Failed to decode batch response", it) }
            if (!parsed.ok || parsed.schemaVersion != EXPECTED_SCHEMA_VERSION) {
                throw InvalidAnnouncementSchemaException(
                    "Invalid batch response envelope: ok=${parsed.ok}, schemaVersion=${parsed.schemaVersion}",
                )
            }
            parsed
        }

    private suspend fun decodeSingleResponse(raw: String, expectedId: String): AnnouncementDetail? =
        withContext(ioDispatcher) {
            val parsed = runCatching {
                AppJson.Lenient.decodeFromString<AnnouncementSingleResponse>(raw)
            }.getOrElse { throw InvalidAnnouncementSchemaException("Failed to decode single response", it) }
            if (!parsed.ok || parsed.schemaVersion != EXPECTED_SCHEMA_VERSION) {
                throw InvalidAnnouncementSchemaException(
                    "Invalid single response envelope: ok=${parsed.ok}, schemaVersion=${parsed.schemaVersion}",
                )
            }
            parsed.item?.takeIf {
                AnnouncementRules.isValidAnnouncementId(it.id) && it.id == expectedId
            }
        }

    private fun buildCurrentDisplayItemsLocked(nowEpochMs: Long): List<AnnouncementDisplayItem> =
        AnnouncementRules.buildDisplayItems(
            indexItems = cacheSnapshot.indexItems,
            detailsById = cacheSnapshot.detailsById,
            readRevisions = readState.readRevisions,
            popupAckRevisions = readState.popupAckRevisions,
            currentVersion = currentVersionProvider(),
            nowEpochMs = nowEpochMs,
            locale = localeProvider(),
        )

    private fun publishFailureLocked(error: AnnouncementSyncError) {
        val items = buildCurrentDisplayItemsLocked(clockMillis())
        val status = if (items.isNotEmpty() || cacheSnapshot.detailsById.isNotEmpty()) {
            AnnouncementSyncStatus.OFFLINE_FALLBACK
        } else {
            AnnouncementSyncStatus.ERROR
        }
        publishStateLocked(syncStatus = status, lastError = error)
    }

    private fun publishStateLocked(
        syncStatus: AnnouncementSyncStatus,
        lastError: AnnouncementSyncError?,
    ) {
        val items = buildCurrentDisplayItemsLocked(clockMillis())
        val (candidatePopup, candidateOtherUnread) = AnnouncementRules.selectPopup(items)
        val unreadTotal = items.count { !it.isRead }
        val activePopup = if (sessionPopupConsumed) null else candidatePopup
        val otherUnread = if (activePopup == null) unreadTotal else candidateOtherUnread
        _uiState.value = AnnouncementUiState(
            loaded = loadedFromDisk,
            items = items,
            unreadCount = unreadTotal,
            activePopup = activePopup,
            otherUnreadCount = otherUnread,
            syncStatus = syncStatus,
            lastError = lastError,
            lastSyncEpochMs = cacheSnapshot.lastSyncEpochMs,
            etag = cacheSnapshot.etag,
        )
    }

    private class InvalidAnnouncementSchemaException(message: String, cause: Throwable? = null) :
        Exception(message, cause)

    private class AnnouncementHttpException(val statusCode: Int) :
        IOException("Unexpected HTTP status $statusCode")

    companion object {
        const val PRODUCTION_HOST = "telemetry.petitmeow.cn"
        const val PRODUCTION_BASE_URL = "https://$PRODUCTION_HOST"
        const val INDEX_PATH = "/api/v1/public/announcements/index"
        const val BATCH_PATH = "/api/v1/public/announcements/batch"
        const val SINGLE_PATH_PREFIX = "/api/v1/public/announcements/"

        const val EXPECTED_SCHEMA_VERSION = 1
        const val MAX_RESPONSE_BYTES = 256 * 1024
        const val AUTO_SYNC_COOLDOWN_MS = 15L * 60L * 1000L
        const val BATCH_CHUNK_SIZE = 20
        const val MAX_INDEX_ITEMS = 100

        private const val HTTP_OK = 200
        private const val HTTP_NOT_MODIFIED = 304
        private const val HTTP_NOT_FOUND = 404
        private const val HTTP_BATCH_TOO_LARGE_FALLBACK = -413
    }
}
