package com.aliothmoon.maafw.aggregator

import android.content.Context
import io.github.huanxin886.petitmeow.core.crypto.sha256ShortHex
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import java.text.Normalizer
import java.util.Locale
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.Serializable
import kotlinx.serialization.decodeFromString
import kotlinx.serialization.encodeToString
import timber.log.Timber

/** 格连商店购物清单单条想买物品。 */
@Serializable
data class ShoppingListItem(
    val itemName: String,
    val quantity: Int = 1,
    val catalogCategory: String = "",
    val catalogQuality: String = "",
    val addedAtMs: Long = 0L,
)

/** 按账号隔离持久化的购物清单快照（文件内不保存明文 UID 或账号键）。 */
@Serializable
data class AccountShoppingListState(
    val schemaVersion: Int = SCHEMA_VERSION,
    val items: List<ShoppingListItem> = emptyList(),
    val updatedAtMs: Long = 0L,
) {
    companion object {
        const val SCHEMA_VERSION: Int = 1
    }
}

/**
 * 聚合站购物清单按账号隔离持久化存储。
 *
 * - 每个账号落盘至 `shopping_<sha256前32位>.json`，文件名、JSON 正文与日志均零明文 UID；
 * - 底层复用 [GuardedJsonStore] 保证原子写盘、`.bak` 恢复与主备双损坏 fail-closed 保护。
 */
class ShoppingListStore(
    private val rootDir: File,
    private val clock: () -> Long = System::currentTimeMillis,
) {
    constructor(context: Context) : this(
        rootDir = File((context.applicationContext ?: context).filesDir, DIR_NAME),
    )

    private val ioLock = Any()
    private val guardsByDigest = HashMap<String, GuardedJsonStore<AccountShoppingListState>>()
    private val probedDigests = HashSet<String>()

    private val _lastStorageError = MutableStateFlow<StorageErrorInfo?>(null)
    val lastStorageError: StateFlow<StorageErrorInfo?> = _lastStorageError.asStateFlow()

    fun isPersistBlocked(accountKey: String): Boolean = synchronized(ioLock) {
        guardForLocked(accountKey).isPersistBlocked
    }

    fun load(accountKey: String): AccountShoppingListState = synchronized(ioLock) {
        val digest = accountDigest(accountKey)
        val guard = guardForLocked(accountKey)
        probedDigests.add(digest)
        val loaded = guard.load(nowMs = clock()) ?: return@synchronized AccountShoppingListState()
        sanitize(loaded)
    }

    fun addOrIncrement(
        accountKey: String,
        itemName: String,
        delta: Int = 1,
        catalogCategory: String = "",
        catalogQuality: String = "",
    ): AccountShoppingListState = synchronized(ioLock) {
        val cleanName = itemName.trim()
        if (cleanName.isEmpty() || delta <= 0) return@synchronized load(accountKey)
        val current = load(accountKey)
        val norm = normalizeItemName(cleanName)
        val existing = current.items.firstOrNull { normalizeItemName(it.itemName) == norm }
        val targetQty = ((existing?.quantity ?: 0) + delta).coerceIn(1, MAX_QUANTITY)
        setQuantityLocked(
            accountKey = accountKey,
            current = current,
            cleanName = existing?.itemName ?: cleanName,
            quantity = targetQty,
            catalogCategory = catalogCategory.ifBlank { existing?.catalogCategory.orEmpty() },
            catalogQuality = catalogQuality.ifBlank { existing?.catalogQuality.orEmpty() },
        )
    }

    fun setQuantity(
        accountKey: String,
        itemName: String,
        quantity: Int,
        catalogCategory: String = "",
        catalogQuality: String = "",
    ): AccountShoppingListState = synchronized(ioLock) {
        val cleanName = itemName.trim()
        val current = load(accountKey)
        if (cleanName.isEmpty()) return@synchronized current
        setQuantityLocked(accountKey, current, cleanName, quantity, catalogCategory, catalogQuality)
    }

    fun remove(accountKey: String, itemName: String): AccountShoppingListState =
        setQuantity(accountKey, itemName, 0)

    fun contains(accountKey: String, itemName: String): Boolean {
        val norm = normalizeItemName(itemName)
        if (norm.isEmpty()) return false
        return load(accountKey).items.any { normalizeItemName(it.itemName) == norm }
    }

    fun clear(accountKey: String): Boolean = synchronized(ioLock) {
        val digest = accountDigest(accountKey)
        val guard = guardForLocked(accountKey)
        probedDigests.add(digest)
        guard.clearAndUnblock(AccountShoppingListState(updatedAtMs = clock()), nowMs = clock())
    }

    /**
     * 原子条件替换整份购物清单（对齐上游 PR #1933 `replaceShoppingBatch`）：
     * 仅当当前落盘清单与 [expected] 逐项一致时才写入 [next]，防止过期点击或并发编辑互相覆盖。
     */
    fun replaceBatch(
        accountKey: String,
        expected: List<ShoppingListItem>,
        next: List<ShoppingListItem>,
    ): Boolean = synchronized(ioLock) {
        val guard = guardForLocked(accountKey)
        if (guard.isPersistBlocked) return@synchronized false
        val current = load(accountKey)
        if (!sameItemList(current.items, expected)) return@synchronized false
        val now = clock()
        val sanitized = sanitize(
            AccountShoppingListState(
                schemaVersion = AccountShoppingListState.SCHEMA_VERSION,
                items = next,
                updatedAtMs = now,
            ),
        )
        guard.save(sanitized, nowMs = now)
    }

    private fun sameItemList(a: List<ShoppingListItem>, b: List<ShoppingListItem>): Boolean {
        if (a.size != b.size) return false
        for (i in a.indices) {
            val left = a[i]
            val right = b[i]
            if (normalizeItemName(left.itemName) != normalizeItemName(right.itemName) ||
                left.quantity != right.quantity ||
                left.catalogCategory.trim() != right.catalogCategory.trim() ||
                left.catalogQuality.trim() != right.catalogQuality.trim()
            ) {
                return false
            }
        }
        return true
    }

    internal fun fileForAccount(accountKey: String): File =
        File(rootDir, "shopping_${accountDigest(accountKey)}.json")

    private fun setQuantityLocked(
        accountKey: String,
        current: AccountShoppingListState,
        cleanName: String,
        quantity: Int,
        catalogCategory: String,
        catalogQuality: String,
    ): AccountShoppingListState {
        val norm = normalizeItemName(cleanName)
        val list = current.items.toMutableList()
        val idx = list.indexOfFirst { normalizeItemName(it.itemName) == norm }
        val now = clock()
        if (quantity <= 0) {
            if (idx < 0) return current
            list.removeAt(idx)
        } else {
            val clamped = quantity.coerceIn(1, MAX_QUANTITY)
            if (idx >= 0) {
                val prev = list[idx]
                list[idx] = prev.copy(
                    quantity = clamped,
                    catalogCategory = catalogCategory.ifBlank { prev.catalogCategory },
                    catalogQuality = catalogQuality.ifBlank { prev.catalogQuality },
                )
            } else {
                if (list.size >= MAX_ITEMS) return current
                list.add(
                    ShoppingListItem(
                        itemName = cleanName,
                        quantity = clamped,
                        catalogCategory = catalogCategory.trim(),
                        catalogQuality = catalogQuality.trim(),
                        addedAtMs = now,
                    ),
                )
            }
        }
        val next = AccountShoppingListState(
            schemaVersion = AccountShoppingListState.SCHEMA_VERSION,
            items = list,
            updatedAtMs = now,
        )
        val guard = guardForLocked(accountKey)
        if (probedDigests.add(accountDigest(accountKey))) {
            guard.load(nowMs = now)
        }
        return if (guard.save(next, nowMs = now)) next else current
    }

    private fun guardForLocked(accountKey: String): GuardedJsonStore<AccountShoppingListState> {
        val digest = accountDigest(accountKey)
        return guardsByDigest.getOrPut(digest) {
            val target = File(rootDir, "shopping_$digest.json")
            GuardedJsonStore(
                storeName = "ShoppingListStore",
                fileProvider = { target },
                decoder = ::decodeState,
                encoder = { data -> AppJson.DefaultEncoded.encodeToString(data) },
                clock = clock,
                sharedErrorFlow = _lastStorageError,
                onWarn = { err, msg -> Timber.w(err, "%s", msg) },
                onError = { err, msg -> Timber.e(err, "%s", msg) },
            )
        }
    }

    private fun decodeState(raw: String): AccountShoppingListState {
        val parsed = AppJson.Lenient.decodeFromString<AccountShoppingListState>(raw)
        require(parsed.schemaVersion == AccountShoppingListState.SCHEMA_VERSION) {
            "Unsupported shopping list schemaVersion=${parsed.schemaVersion}"
        }
        return parsed
    }

    private fun sanitize(state: AccountShoppingListState): AccountShoppingListState {
        val seen = HashSet<String>()
        val cleaned = ArrayList<ShoppingListItem>(state.items.size)
        for (item in state.items.take(MAX_ITEMS)) {
            val name = item.itemName.trim()
            val norm = normalizeItemName(name)
            if (name.isEmpty() || item.quantity <= 0 || !seen.add(norm)) continue
            cleaned.add(
                item.copy(
                    itemName = name,
                    quantity = item.quantity.coerceIn(1, MAX_QUANTITY),
                    catalogCategory = item.catalogCategory.trim(),
                    catalogQuality = item.catalogQuality.trim(),
                ),
            )
        }
        return state.copy(items = cleaned)
    }

    companion object {
        const val DIR_NAME: String = "aggregator_shopping_list"
        const val MAX_ITEMS: Int = 200
        const val MAX_QUANTITY: Int = 999

        private val WHITESPACE_REGEX = Regex("\\s+")

        fun normalizeItemName(name: String): String {
            if (name.isEmpty()) return ""
            return Normalizer.normalize(name, Normalizer.Form.NFKC)
                .replace(WHITESPACE_REGEX, "")
                .lowercase(Locale.ROOT)
        }

        internal fun accountDigest(accountKey: String): String {
            val normalized = accountKey.trim().ifEmpty { "default" }
            return sha256ShortHex("shopping:$normalized", 32)
        }
    }
}
