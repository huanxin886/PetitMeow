package com.aliothmoon.maafw.bot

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
 * 10 分钟 TTL + 有界容量 LRU 的跨平台入站消息去重表。
 *
 * 各平台网关与长轮询为确保消息可达可能重复推送相同事件 ID；客户端必须幂等过滤。
 */
class BotMessageDeduplicator(
    private val clock: () -> Long = { System.nanoTime() / 1_000_000L },
    private val ttlMs: Long = DEFAULT_TTL_MS,
    private val maxEntries: Int = DEFAULT_MAX_ENTRIES,
) {
    private val lock = Any()

    // 按插入顺序维护时间戳递增；若自定义时钟出现回拨（nowMs < ts）同样清理防阻塞早停
    private val seen = LinkedHashMap<String, Long>(64, 0.75f, false)

    /** 首次见到该 [msgId] 返回 `true` 并记录；有效期内重复投递返回 `false`。 */
    fun markIfNew(msgId: String): Boolean {
        val key = msgId.trim()
        if (key.isEmpty()) return false
        val now = clock()
        return synchronized(lock) {
            pruneExpiredLocked(now)
            if (seen.containsKey(key)) {
                return@synchronized false
            }
            seen[key] = now
            pruneOverflowLocked()
            true
        }
    }

    private fun pruneExpiredLocked(nowMs: Long) {
        val it = seen.entries.iterator()
        while (it.hasNext()) {
            val recorded = it.next().value
            if (nowMs < recorded || nowMs - recorded > ttlMs) {
                it.remove()
            } else {
                break
            }
        }
    }

    private fun pruneOverflowLocked() {
        val it = seen.entries.iterator()
        while (seen.size > maxEntries && it.hasNext()) {
            it.next()
            it.remove()
        }
    }

    companion object {
        const val DEFAULT_TTL_MS: Long = 10L * 60L * 1_000L
        const val DEFAULT_MAX_ENTRIES: Int = 512
    }
}
