package com.aliothmoon.maafw.notification.remote.wechat

import io.github.huanxin886.petitmeow.core.crypto.sha256Hex
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import timber.log.Timber
import java.io.File

/**
 * 微信 ClawBot 轮询游标原子持久化存储（`config/bot-weixin-cursor.json`）。
 *
 * - 磁盘仅保存 `bindingKey` 的 128-bit SHA-256 指纹与游标值，绝不落盘明文 URL、管理员 ID 或令牌；
 * - 仅在整批入站消息处理完成后提交，绑定变更或 `REVOKED` 时立即清空；
 * - 磁盘文件损坏或不可读时安全回退空游标，不抛异常阻塞轮询。
 */
class WeChatCursorStore(
    private val file: File,
) {
    @Serializable
    private data class PersistedCursor(
        @SerialName("binding_id") val bindingId: String = "",
        val cursor: String = "",
    )

    private val lock = Any()

    /** 若磁盘已存游标且与当前 [bindingKey] 匹配则返回该游标，否则返回空串。 */
    fun loadForBinding(bindingKey: String): String {
        val expectedHash = hashBindingKey(bindingKey)
        if (expectedHash.isEmpty()) return ""
        return synchronized(lock) {
            val saved = readLocked() ?: return@synchronized ""
            if (saved.bindingId == expectedHash) saved.cursor else ""
        }
    }

    /** 仅在整批处理完成且游标非空时原子写入磁盘。 */
    fun save(bindingKey: String, cursor: String) {
        val hashed = hashBindingKey(bindingKey)
        val trimmedCursor = cursor.trim()
        if (hashed.isEmpty() || trimmedCursor.isEmpty()) return
        synchronized(lock) {
            val existing = readLocked()
            if (existing != null && existing.bindingId == hashed && existing.cursor == trimmedCursor) {
                return
            }
            val payload = AppJson.Lenient.encodeToString(
                PersistedCursor(bindingId = hashed, cursor = trimmedCursor),
            )
            val result = AtomicFileStore.writeTextAtomic(
                target = file,
                content = payload,
                maintainBackup = false,
            )
            if (!result.ok) {
                Timber.w("WeChatCursorStore: atomic write failed: %s", result.errorMessage)
            }
        }
    }

    /** 绑定变更、解绑或收到 `REVOKED` 时立即删除持久化游标，防止重放旧绑定历史。 */
    fun clear() {
        synchronized(lock) {
            if (file.exists() && !file.delete()) {
                Timber.w("WeChatCursorStore: failed to delete persisted cursor file")
            }
        }
    }

    private fun readLocked(): PersistedCursor? {
        if (!file.isFile) return null
        return runCatching {
            val raw = file.readText(Charsets.UTF_8)
            val parsed = AppJson.Lenient.decodeFromString<PersistedCursor>(raw)
            if (parsed.bindingId.isNotBlank() && parsed.cursor.isNotBlank()) parsed else null
        }.onFailure {
            Timber.w("WeChatCursorStore: cursor file corrupt or unreadable; falling back to empty cursor")
        }.getOrNull()
    }

    companion object {
        const val CURSOR_FILENAME: String = "bot-weixin-cursor.json"

        internal fun hashBindingKey(bindingKey: String): String {
            val trimmed = bindingKey.trim()
            if (trimmed.isEmpty()) return ""
            return sha256Hex("wx-binding:$trimmed").take(32)
        }
    }
}
