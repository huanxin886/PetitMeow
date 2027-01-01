package com.aliothmoon.maafw.bot

import io.github.huanxin886.petitmeow.core.crypto.sha256Hex
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import timber.log.Timber
import java.io.File
import java.nio.charset.StandardCharsets
import java.security.MessageDigest

/**
 * 统一恒定时间字符串比对工具（防止管理员 ID / 鉴权标识的时序侧信道）。
 *
 * 双方经 `trim()` 后任一为空一律返回 `false`，避免空字符串误通过鉴权。
 */
fun constantTimeEquals(expected: String, actual: String): Boolean {
    val left = expected.trim()
    val right = actual.trim()
    if (left.isEmpty() || right.isEmpty()) return false
    return MessageDigest.isEqual(
        left.toByteArray(StandardCharsets.UTF_8),
        right.toByteArray(StandardCharsets.UTF_8),
    )
}

/**
 * 10 分钟 TTL + 有界容量（默认 1024）的跨平台入站消息去重表，支持脱敏指纹原子持久化与两阶段 claim/commit/release。
 *
 * 各平台网关与长轮询为确保消息可达或进程重启后可能重复推送相同事件；
 * 磁盘仅持久化 128-bit SHA-256 指纹与到期时间（绝不落明文消息 ID 或指令正文），文件损坏时自动回退空表。
 */
class BotMessageDeduplicator(
    private val clock: () -> Long = System::currentTimeMillis,
    private val ttlMs: Long = DEFAULT_TTL_MS,
    private val maxEntries: Int = DEFAULT_MAX_ENTRIES,
    private val storageFile: File? = null,
) {
    @Serializable
    private data class PersistedEntry(
        val key: String = "",
        @SerialName("expires_at_ms") val expiresAtMs: Long = 0L,
    )

    @Serializable
    private data class PersistedSeen(
        val entries: List<PersistedEntry> = emptyList(),
    )

    private val lock = Any()
    private val inFlight = HashSet<String>()

    // 键为 128-bit SHA-256 指纹，值为到期时间（ms）；按插入顺序维护，支持时钟回拨清理
    private val seenExpiresAt = LinkedHashMap<String, Long>(64, 0.75f, false)
    private var loaded: Boolean = false

    /**
     * 兼容入口：首次见到 [msgId] 返回 `true` 并立即提交记录（若配置了 [storageFile] 则原子落盘）；
     * 有效期内重复投递返回 `false`。
     */
    fun markIfNew(msgId: String): Boolean {
        val key = msgId.trim()
        if (key.isEmpty()) return false
        val digest = fingerprintKey(key)
        val now = clock()
        return synchronized(lock) {
            ensureLoadedLocked(now)
            pruneExpiredLocked(now)
            if (seenExpiresAt.containsKey(digest) || inFlight.contains(digest)) {
                return@synchronized false
            }
            recordCommittedLocked(digest, now)
            true
        }
    }

    /**
     * 两阶段认领入站指令键：未命中已提交表且未在执行中时返回 `true` 并占位；
     * 处理完成后必须调用 [commit] 固化或调用 [release] 释放以允许重试。
     */
    fun claim(rawKey: String): Boolean {
        val key = rawKey.trim()
        if (key.isEmpty()) return false
        val digest = fingerprintKey(key)
        val now = clock()
        return synchronized(lock) {
            ensureLoadedLocked(now)
            pruneExpiredLocked(now)
            if (seenExpiresAt.containsKey(digest)) {
                return@synchronized false
            }
            inFlight.add(digest)
        }
    }

    /** 提交已认领的入站指令并原子落盘脱敏指纹。 */
    fun commit(rawKey: String) {
        val key = rawKey.trim()
        if (key.isEmpty()) return
        val digest = fingerprintKey(key)
        val now = clock()
        synchronized(lock) {
            ensureLoadedLocked(now)
            if (!inFlight.remove(digest)) return
            pruneExpiredLocked(now)
            recordCommittedLocked(digest, now)
        }
    }

    /** 释放未完成投递的认领占位（如队列满、被取消或鉴权前中止），避免误吞后续重试。 */
    fun release(rawKey: String) {
        val key = rawKey.trim()
        if (key.isEmpty()) return
        val digest = fingerprintKey(key)
        synchronized(lock) {
            inFlight.remove(digest)
        }
    }

    /** 构造缺失消息 ID 时的 30 秒时间桶回退去重键（含平台、发送者与规范化指令）。 */
    fun buildFallbackKey(
        platformId: String,
        senderId: String,
        normalizedContent: String,
        nowMs: Long = clock(),
    ): String {
        val bucket = (nowMs.coerceAtLeast(0L)) / FALLBACK_BUCKET_MS
        val plat = platformId.trim().lowercase()
        val sender = senderId.trim()
        val content = normalizedContent.trim()
        return "fallback|$plat|$sender|$content|$bucket"
    }

    private fun recordCommittedLocked(digest: String, nowMs: Long) {
        val expiresAt = if (Long.MAX_VALUE - ttlMs < nowMs) Long.MAX_VALUE else nowMs + ttlMs
        seenExpiresAt.remove(digest)
        seenExpiresAt[digest] = expiresAt
        pruneOverflowLocked()
        persistLocked(nowMs)
    }

    private fun ensureLoadedLocked(nowMs: Long) {
        if (loaded) return
        loaded = true
        val file = storageFile ?: return
        if (!file.isFile) return
        val persisted = runCatching {
            AppJson.Lenient.decodeFromString<PersistedSeen>(file.readText(Charsets.UTF_8))
        }.onFailure {
            Timber.w("BotMessageDeduplicator: seen store corrupt or unreadable; falling back to empty table")
        }.getOrNull() ?: return
        for (entry in persisted.entries) {
            if (entry.key.isBlank()) continue
            if (entry.expiresAtMs > nowMs && entry.expiresAtMs <= nowMs + ttlMs && !seenExpiresAt.containsKey(entry.key)) {
                seenExpiresAt[entry.key] = entry.expiresAtMs
            }
        }
        pruneOverflowLocked()
    }

    private fun pruneExpiredLocked(nowMs: Long) {
        val it = seenExpiresAt.entries.iterator()
        while (it.hasNext()) {
            val expiresAt = it.next().value
            // 若已过期，或系统/测试时钟回拨导致 expiresAt - nowMs > ttlMs，一律清理防止陈旧项阻塞
            if (nowMs >= expiresAt || (expiresAt - nowMs) > ttlMs) {
                it.remove()
            } else {
                break
            }
        }
    }

    private fun pruneOverflowLocked() {
        val it = seenExpiresAt.entries.iterator()
        while (seenExpiresAt.size > maxEntries && it.hasNext()) {
            it.next()
            it.remove()
        }
    }

    private fun persistLocked(nowMs: Long) {
        val file = storageFile ?: return
        pruneExpiredLocked(nowMs)
        val entries = seenExpiresAt.entries.map { (k, exp) ->
            PersistedEntry(key = k, expiresAtMs = exp)
        }
        val payload = AppJson.Lenient.encodeToString(PersistedSeen(entries = entries))
        val res = AtomicFileStore.writeTextAtomic(
            target = file,
            content = payload,
            maintainBackup = false,
        )
        if (!res.ok) {
            Timber.w("BotMessageDeduplicator: atomic persist failed: %s", res.errorMessage)
        }
    }

    companion object {
        const val DEFAULT_TTL_MS: Long = 10L * 60L * 1_000L
        const val DEFAULT_MAX_ENTRIES: Int = 1024
        const val FALLBACK_BUCKET_MS: Long = 30L * 1_000L
        const val SEEN_FILENAME: String = "bot-seen-commands.json"

        internal fun fingerprintKey(rawKey: String): String =
            sha256Hex("bot-seen:$rawKey").take(32)
    }
}
