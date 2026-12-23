package com.aliothmoon.maafw.announcement

import android.content.Context
import com.aliothmoon.maafw.MaaDispatchers
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.AtomicReadResult
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import timber.log.Timber
import java.io.File

/** 落盘的公告索引与正文缓存快照（存放在 `filesDir/announcements/cache.json`）。 */
@Serializable
data class AnnouncementCacheSnapshot(
    val schemaVersion: Int = SCHEMA_VERSION,
    val etag: String? = null,
    val lastSyncEpochMs: Long? = null,
    val indexItems: List<AnnouncementIndexItem> = emptyList(),
    val detailsById: Map<String, AnnouncementDetail> = emptyMap(),
) {
    companion object {
        const val SCHEMA_VERSION = 1
    }
}

/** 落盘的已读与弹窗确认状态（存放在 `filesDir/announcements/read_state.json`）。 */
@Serializable
data class AnnouncementReadState(
    val schemaVersion: Int = SCHEMA_VERSION,
    val readRevisions: Map<String, Int> = emptyMap(),
    val popupAckRevisions: Map<String, Int> = emptyMap(),
) {
    companion object {
        const val SCHEMA_VERSION = 1
    }
}

/**
 * 公告本地原子存储引擎：
 * - 所有磁盘 I/O 均调度至 [ioDispatcher] 并由单进程 [Mutex] 串行化；
 * - 通过 [AtomicFileStore] 保障写盘崩溃安全与 `.bak` 自动恢复；
 * - 写入缓存时裁剪已下线详情，写入已读态时按上限保留最近条目以防无限膨胀。
 */
class AnnouncementStore internal constructor(
    private val rootDir: File,
    private val ioDispatcher: CoroutineDispatcher = MaaDispatchers.IO,
) {
    constructor(context: Context) : this(
        rootDir = File(context.applicationContext.filesDir, DIR_NAME),
        ioDispatcher = MaaDispatchers.IO,
    )

    private val ioMutex = Mutex()
    private val cacheFile: File get() = File(rootDir, CACHE_FILE_NAME)
    private val readStateFile: File get() = File(rootDir, READ_STATE_FILE_NAME)

    suspend fun loadCache(): AnnouncementCacheSnapshot = withContext(ioDispatcher) {
        ioMutex.withLock {
            when (
                val result = AtomicFileStore.readText(cacheFile) { raw ->
                    val decoded = AppJson.Lenient.decodeFromString<AnnouncementCacheSnapshot>(raw)
                    if (decoded.schemaVersion != AnnouncementCacheSnapshot.SCHEMA_VERSION) {
                        error("Unsupported announcement cache schemaVersion=${decoded.schemaVersion}")
                    }
                    decoded
                }
            ) {
                AtomicReadResult.NotFound -> AnnouncementCacheSnapshot()
                is AtomicReadResult.Loaded -> result.value
                is AtomicReadResult.RecoveredFromBackup -> {
                    Timber.w("Recovered announcement cache from backup: %s", result.message)
                    result.value
                }
                is AtomicReadResult.Corrupted -> {
                    Timber.w("Announcement cache corrupted and quarantined: %s", result.message)
                    AnnouncementCacheSnapshot()
                }
            }
        }
    }

    suspend fun saveCache(snapshot: AnnouncementCacheSnapshot): Boolean = withContext(ioDispatcher) {
        ioMutex.withLock {
            val activeIds = snapshot.indexItems.mapTo(HashSet(snapshot.indexItems.size)) { it.id }
            val pruned = snapshot.copy(
                schemaVersion = AnnouncementCacheSnapshot.SCHEMA_VERSION,
                detailsById = snapshot.detailsById.filterKeys { it in activeIds },
            )
            val encoded = AppJson.DefaultEncoded.encodeToString(pruned)
            val writeResult = AtomicFileStore.writeTextAtomic(
                target = cacheFile,
                content = encoded,
                maintainBackup = true,
                existingValidator = { text ->
                    runCatching {
                        AppJson.Lenient.decodeFromString<AnnouncementCacheSnapshot>(text).schemaVersion ==
                            AnnouncementCacheSnapshot.SCHEMA_VERSION
                    }.getOrDefault(false)
                },
            )
            if (!writeResult.ok) {
                Timber.w(writeResult.cause, "Failed to persist announcement cache: %s", writeResult.errorMessage)
            }
            writeResult.ok
        }
    }

    suspend fun loadReadState(): AnnouncementReadState = withContext(ioDispatcher) {
        ioMutex.withLock {
            when (
                val result = AtomicFileStore.readText(readStateFile) { raw ->
                    val decoded = AppJson.Lenient.decodeFromString<AnnouncementReadState>(raw)
                    if (decoded.schemaVersion != AnnouncementReadState.SCHEMA_VERSION) {
                        error("Unsupported announcement read state schemaVersion=${decoded.schemaVersion}")
                    }
                    decoded
                }
            ) {
                AtomicReadResult.NotFound -> AnnouncementReadState()
                is AtomicReadResult.Loaded -> result.value
                is AtomicReadResult.RecoveredFromBackup -> {
                    Timber.w("Recovered announcement read state from backup: %s", result.message)
                    result.value
                }
                is AtomicReadResult.Corrupted -> {
                    Timber.w("Announcement read state corrupted and quarantined: %s", result.message)
                    AnnouncementReadState()
                }
            }
        }
    }

    suspend fun saveReadState(
        state: AnnouncementReadState,
        activeIds: Set<String> = emptySet(),
    ): Boolean = withContext(ioDispatcher) {
        ioMutex.withLock {
            val bounded = state.copy(
                schemaVersion = AnnouncementReadState.SCHEMA_VERSION,
                readRevisions = pruneRevisionMap(state.readRevisions, activeIds),
                popupAckRevisions = pruneRevisionMap(state.popupAckRevisions, activeIds),
            )
            val encoded = AppJson.DefaultEncoded.encodeToString(bounded)
            val writeResult = AtomicFileStore.writeTextAtomic(
                target = readStateFile,
                content = encoded,
                maintainBackup = true,
                existingValidator = { text ->
                    runCatching {
                        AppJson.Lenient.decodeFromString<AnnouncementReadState>(text).schemaVersion ==
                            AnnouncementReadState.SCHEMA_VERSION
                    }.getOrDefault(false)
                },
            )
            if (!writeResult.ok) {
                Timber.w(writeResult.cause, "Failed to persist announcement read state: %s", writeResult.errorMessage)
            }
            writeResult.ok
        }
    }

    /** 保留所有当前活跃 ID 的已读状态，其余历史 ID 保留末尾最近条目，总数不超上限。 */
    private fun pruneRevisionMap(
        source: Map<String, Int>,
        activeIds: Set<String>,
    ): Map<String, Int> {
        if (source.size <= MAX_READ_STATE_ENTRIES) return source
        val kept = LinkedHashMap<String, Int>(MAX_READ_STATE_ENTRIES)
        for ((id, rev) in source) {
            if (id in activeIds) {
                kept[id] = rev
            }
        }
        val remainingSlots = (MAX_READ_STATE_ENTRIES - kept.size).coerceAtLeast(0)
        if (remainingSlots > 0) {
            val inactiveEntries = source.entries.filter { it.key !in kept }
            val tail = if (inactiveEntries.size > remainingSlots) {
                inactiveEntries.subList(inactiveEntries.size - remainingSlots, inactiveEntries.size)
            } else {
                inactiveEntries
            }
            for ((id, rev) in tail) {
                kept[id] = rev
            }
        }
        return kept
    }

    companion object {
        const val DIR_NAME = "announcements"
        const val CACHE_FILE_NAME = "cache.json"
        const val READ_STATE_FILE_NAME = "read_state.json"
        const val MAX_READ_STATE_ENTRIES = 200
    }
}
