package com.aliothmoon.maafw.stats

import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.AtomicReadResult
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import timber.log.Timber

const val NEIGHBOR_STORE_SCHEMA_VERSION = 1

val NeighborStoreJson: Json = Json {
    ignoreUnknownKeys = true
    encodeDefaults = true
    prettyPrint = true
}

enum class NeighborFilter {
    ALL,
    SETTLED,
    MET,
    UNMET,
}

@Serializable
data class NeighborProfile(
    val id: String,
    val nameZh: String,
    val nameEn: String,
    val nameTw: String = nameZh,
    val roleTag: String = "",
    val preferredGifts: List<String> = emptyList(),
)

/** 居民图鉴默认目录（用于 #422 邻里入住标记与每日待办联动送礼偏好查询）。 */
object NeighborCatalog {
    val defaultNeighbors: List<NeighborProfile> = listOf(
        NeighborProfile("glenn", "格连", "Glenn", "格連", "杂货铺", listOf("咖啡豆", "蓝莓派", "鲜花束")),
        NeighborProfile("morse", "莫斯", "Morse", "莫斯", "园艺师", listOf("萤光草", "苹果", "野蘑菇")),
        NeighborProfile("sylvie", "希尔薇", "Sylvie", "希爾薇", "裁缝", listOf("树莓", "丝绸布", "薰衣草")),
        NeighborProfile("bob", "鲍勃", "Bob", "鮑勃", "木匠", listOf("橡木", "烤鱼", "松果")),
        NeighborProfile("nana", "娜娜", "Nana", "娜娜", "烘焙师", listOf("蓝莓", "蜂蜜", "小麦")),
        NeighborProfile("leo", "里奥", "Leo", "里奧", "渔夫", listOf("海星", "贝壳", "海鲜汤")),
        NeighborProfile("iris", "艾瑞丝", "Iris", "艾瑞絲", "花艺师", listOf("玫瑰", "郁金香", "花蜜")),
        NeighborProfile("kael", "凯尔", "Kael", "凱爾", "探险家", listOf("牛肝菌", "矿石", "烤蘑菇")),
        NeighborProfile("mira", "米拉", "Mira", "米拉", "星象师", listOf("星尘砂", "星光蝶", "水晶")),
        NeighborProfile("toby", "托比", "Toby", "托比", "牧场主", listOf("牛奶", "柑橘", "干草")),
        NeighborProfile("claire", "克莱尔", "Claire", "克萊爾", "音乐家", listOf("风铃草", "热可可", "贝壳")),
        NeighborProfile("owen", "欧文", "Owen", "歐文", "厨师", listOf("红蘑菇", "奶油", "新鲜鱼")),
    )

    val byId: Map<String, NeighborProfile> = defaultNeighbors.associateBy { it.id }

    fun validIds(catalog: List<NeighborProfile> = defaultNeighbors): Set<String> =
        catalog.mapTo(LinkedHashSet()) { it.id }
}

@Serializable
data class SettledNeighborsFile(
    val schemaVersion: Int = NEIGHBOR_STORE_SCHEMA_VERSION,
    val updatedAtMs: Long = 0L,
    val metIds: List<String> = emptyList(),
    val settledIds: List<String> = emptyList(),
)

data class SettledNeighborsSnapshot(
    val updatedAtMs: Long = 0L,
    val metIds: Set<String> = emptySet(),
    val settledIds: Set<String> = emptySet(),
    val catalog: List<NeighborProfile> = NeighborCatalog.defaultNeighbors,
) {
    fun filter(mode: NeighborFilter): List<NeighborProfile> = when (mode) {
        NeighborFilter.ALL -> catalog
        NeighborFilter.SETTLED -> catalog.filter { it.id in settledIds }
        NeighborFilter.MET -> catalog.filter { it.id in metIds }
        NeighborFilter.UNMET -> catalog.filter { it.id !in metIds }
    }

    fun settledProfiles(): List<NeighborProfile> = catalog.filter { it.id in settledIds }

    companion object {
        val EMPTY = SettledNeighborsSnapshot()
    }
}

/**
 * #422 居民「已入住 / 已结识」持久化仓库：
 * - 账号隔离持久化；
 * - 加载与写入时自动过滤非法居民 ID；
 * - 标记「已入住」时自动同步标记「已结识」；取消「已结识」时同步取消「已入住」；
 * - 支持变化回调联动 [DailyTodoStore] 保留剩余已入住居民的对话/送礼勾选态。
 */
class SettledNeighborsStore(
    private val storageDir: File,
    private val catalog: List<NeighborProfile> = NeighborCatalog.defaultNeighbors,
    private val clock: () -> Long = System::currentTimeMillis,
    private val onSettledChanged: ((Set<String>) -> Unit)? = null,
) {
    private val lock = Any()
    private val storeFile = File(storageDir, FILE_NAME)
    private val validIds = NeighborCatalog.validIds(catalog)
    private val metIds = LinkedHashSet<String>()
    private val settledIds = LinkedHashSet<String>()

    private val _state = MutableStateFlow(SettledNeighborsSnapshot(catalog = catalog))
    val state: StateFlow<SettledNeighborsSnapshot> = _state.asStateFlow()

    private val _lastStorageError = MutableStateFlow<StorageErrorInfo?>(null)
    val lastStorageError: StateFlow<StorageErrorInfo?> = _lastStorageError.asStateFlow()

    @Volatile
    private var persistBlocked: Boolean = false
    val isPersistBlocked: Boolean get() = persistBlocked

    internal val storageDirectory: File
        get() = storageDir

    init {
        reload()
    }

    fun snapshot(): SettledNeighborsSnapshot = synchronized(lock) { _state.value }

    fun reload() {
        synchronized(lock) {
            metIds.clear()
            settledIds.clear()
            val nowMs = clock()
            val parsed = when (
                val read = AtomicFileStore.readText(
                    primaryFile = storeFile,
                    nowEpochMs = nowMs,
                    decoder = ::decodeValidFile,
                )
            ) {
                AtomicReadResult.NotFound -> {
                    persistBlocked = false
                    _lastStorageError.value = null
                    null
                }
                is AtomicReadResult.Loaded -> {
                    persistBlocked = false
                    _lastStorageError.value = null
                    read.value
                }
                is AtomicReadResult.RecoveredFromBackup -> {
                    persistBlocked = false
                    Timber.w(read.primaryError, "SettledNeighborsStore recovered from .bak: %s", read.message)
                    _lastStorageError.value = read.toErrorInfo(nowMs)
                    read.value
                }
                is AtomicReadResult.Corrupted -> {
                    persistBlocked = read.isDualCorruption
                    Timber.e(read.primaryError, "SettledNeighborsStore corruption [%s] dual=%s: %s", read.errorCode, read.isDualCorruption, read.message)
                    _lastStorageError.value = read.toErrorInfo(nowMs)
                    null
                }
            }
            if (parsed != null) {
                for (id in parsed.metIds) {
                    if (id in validIds) metIds.add(id)
                }
                for (id in parsed.settledIds) {
                    if (id in validIds) {
                        settledIds.add(id)
                        metIds.add(id) // 入住必然已结识
                    }
                }
            }
            publishLocked(clock())
        }
    }

    fun setSettled(neighborId: String, settled: Boolean): Boolean {
        val id = neighborId.trim()
        if (id !in validIds) return false
        val updatedSettled: Set<String>
        synchronized(lock) {
            if (persistBlocked) return false
            val prevMet = LinkedHashSet(metIds)
            val prevSettled = LinkedHashSet(settledIds)
            val changed = if (settled) {
                val a = settledIds.add(id)
                val b = metIds.add(id)
                a || b
            } else {
                settledIds.remove(id)
            }
            if (!changed) return false
            val now = clock()
            if (!persistLocked(now)) {
                metIds.clear()
                metIds.addAll(prevMet)
                settledIds.clear()
                settledIds.addAll(prevSettled)
                return false
            }
            publishLocked(now)
            updatedSettled = LinkedHashSet(settledIds)
        }
        onSettledChanged?.invoke(updatedSettled)
        return true
    }

    fun setMet(neighborId: String, met: Boolean): Boolean {
        val id = neighborId.trim()
        if (id !in validIds) return false
        var settledChanged = false
        val updatedSettled: Set<String>
        synchronized(lock) {
            if (persistBlocked) return false
            val prevMet = LinkedHashSet(metIds)
            val prevSettled = LinkedHashSet(settledIds)
            val changed = if (met) {
                metIds.add(id)
            } else {
                val removedMet = metIds.remove(id)
                val removedSettled = settledIds.remove(id)
                settledChanged = removedSettled
                removedMet || removedSettled
            }
            if (!changed) return false
            val now = clock()
            if (!persistLocked(now)) {
                metIds.clear()
                metIds.addAll(prevMet)
                settledIds.clear()
                settledIds.addAll(prevSettled)
                return false
            }
            publishLocked(now)
            updatedSettled = LinkedHashSet(settledIds)
        }
        if (settledChanged) {
            onSettledChanged?.invoke(updatedSettled)
        }
        return true
    }

    fun replaceSettledIds(ids: Collection<String>): Boolean {
        val filtered = ids.map { it.trim() }.filter { it in validIds }.toCollection(LinkedHashSet())
        val updatedSettled: Set<String>
        synchronized(lock) {
            if (persistBlocked) return false
            if (filtered == settledIds) return false
            val prevMet = LinkedHashSet(metIds)
            val prevSettled = LinkedHashSet(settledIds)
            settledIds.clear()
            settledIds.addAll(filtered)
            metIds.addAll(filtered)
            val now = clock()
            if (!persistLocked(now)) {
                metIds.clear()
                metIds.addAll(prevMet)
                settledIds.clear()
                settledIds.addAll(prevSettled)
                return false
            }
            publishLocked(now)
            updatedSettled = LinkedHashSet(settledIds)
        }
        onSettledChanged?.invoke(updatedSettled)
        return true
    }

    private fun publishLocked(nowMs: Long) {
        _state.value = SettledNeighborsSnapshot(
            updatedAtMs = nowMs,
            metIds = LinkedHashSet(metIds),
            settledIds = LinkedHashSet(settledIds),
            catalog = catalog,
        )
    }

    private fun decodeValidFile(raw: String): SettledNeighborsFile {
        val parsed = NeighborStoreJson.decodeFromString<SettledNeighborsFile>(raw)
        require(parsed.schemaVersion > 0) { "Invalid settled neighbors schemaVersion=${parsed.schemaVersion}" }
        return parsed
    }

    private fun isValidFileJson(raw: String): Boolean =
        runCatching { decodeValidFile(raw) }.isSuccess

    private fun persistLocked(nowMs: Long): Boolean {
        if (persistBlocked) {
            Timber.e("Blocked settled neighbors persist due to unresolved dual corruption: %s", storeFile.absolutePath)
            return false
        }
        val payload = SettledNeighborsFile(
            schemaVersion = NEIGHBOR_STORE_SCHEMA_VERSION,
            updatedAtMs = nowMs,
            metIds = metIds.toList(),
            settledIds = settledIds.toList(),
        )
        val content = runCatching { NeighborStoreJson.encodeToString(payload) }
            .onFailure { err -> Timber.w(err, "Failed to encode settled neighbors") }
            .getOrNull() ?: return false
        val result = AtomicFileStore.writeTextAtomic(
            target = storeFile,
            content = content,
            maintainBackup = true,
            existingValidator = ::isValidFileJson,
        )
        if (!result.ok) {
            Timber.w(result.cause, "Failed to persist settled neighbors [%s]: %s", result.errorCode, result.errorMessage)
            _lastStorageError.value = result.toErrorInfo(nowMs)
            return false
        }
        return true
    }

    companion object {
        const val FILE_NAME = "settled_neighbors.json"
    }
}

object NeighborHandbookBus {
    private val lock = Any()
    private var store: SettledNeighborsStore? = null
    private var clockProvider: () -> Long = System::currentTimeMillis
    private var onSettledChangedCallback: ((Set<String>) -> Unit)? = null

    private val _state = MutableStateFlow(SettledNeighborsSnapshot.EMPTY)
    val state: StateFlow<SettledNeighborsSnapshot> = _state.asStateFlow()

    fun initialize(
        storageDir: File,
        clock: () -> Long = System::currentTimeMillis,
        onSettledChanged: ((Set<String>) -> Unit)? = null,
    ): SettledNeighborsStore {
        val created = SettledNeighborsStore(
            storageDir = storageDir,
            clock = clock,
            onSettledChanged = { next ->
                onSettledChanged?.invoke(next)
                DailyTodoBus.syncSettledNeighbors(next)
            },
        )
        synchronized(lock) {
            clockProvider = clock
            onSettledChangedCallback = onSettledChanged
            store = created
            _state.value = created.state.value
        }
        DailyTodoBus.syncSettledNeighbors(created.state.value.settledIds)
        return created
    }

    fun switchStorageDir(storageDir: File): SettledNeighborsStore {
        val created = synchronized(lock) {
            val current = store
            if (current != null && AtomicFileStore.sameCanonicalPath(current.storageDirectory, storageDir)) {
                return@synchronized current
            }
            val next = SettledNeighborsStore(
                storageDir = storageDir,
                clock = clockProvider,
                onSettledChanged = { ids ->
                    onSettledChangedCallback?.invoke(ids)
                    DailyTodoBus.syncSettledNeighbors(ids)
                },
            )
            store = next
            _state.value = next.state.value
            next
        }
        DailyTodoBus.syncSettledNeighbors(created.state.value.settledIds)
        return created
    }

    fun setSettled(neighborId: String, settled: Boolean): Boolean {
        val active = synchronized(lock) { store } ?: return false
        val ok = active.setSettled(neighborId, settled)
        if (ok) {
            synchronized(lock) { _state.value = active.state.value }
        }
        return ok
    }

    fun setMet(neighborId: String, met: Boolean): Boolean {
        val active = synchronized(lock) { store } ?: return false
        val ok = active.setMet(neighborId, met)
        if (ok) {
            synchronized(lock) { _state.value = active.state.value }
        }
        return ok
    }

    fun currentStore(): SettledNeighborsStore? = synchronized(lock) { store }

    internal fun resetForTest() {
        synchronized(lock) {
            store = null
            onSettledChangedCallback = null
            _state.value = SettledNeighborsSnapshot.EMPTY
        }
    }
}
