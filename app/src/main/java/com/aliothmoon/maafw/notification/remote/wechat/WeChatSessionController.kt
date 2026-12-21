package com.aliothmoon.maafw.notification.remote.wechat

import androidx.compose.runtime.Immutable
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.pausedAutoProviderIds
import java.net.URI
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import timber.log.Timber

/** 微信 ClawBot 渠道生命周期阶段（#1098 E4）。 */
enum class WeChatSessionPhase {
    UNBOUND,
    BOUND,
    PAUSED,
    REBINDING,
    REVOKED,
    ERROR,
}

/**
 * 脱敏的微信 ClawBot 会话状态快照（#1098 E4）。
 *
 * - 严格按 [version] 单调递增，乱序旧快照绝不覆写新状态；
 * - 仅包含脱敏后的 [host]、短指纹 [tokenFingerprint] 与掩码 [maskedOwnerId]，绝不携带明文凭据；
 * - 切换账号或后台暂停时自动退出换绑（[rebindActive] = false）并保留删除/解绑入口可用。
 */
@Immutable
data class WeChatSessionSnapshot(
    val version: Long = 0L,
    val host: String = "",
    val phase: WeChatSessionPhase = WeChatSessionPhase.UNBOUND,
    val hasToken: Boolean = false,
    val tokenFingerprint: String = "",
    val maskedOwnerId: String = "",
    val listenerRunning: Boolean = false,
    val rebindActive: Boolean = false,
    val errorCode: String? = null,
) {
    val canDeleteBinding: Boolean
        get() = hasToken || phase == WeChatSessionPhase.ERROR || phase == WeChatSessionPhase.REVOKED
}

/**
 * 微信 ClawBot 凭据事务与暂停/恢复/换绑状态同步控制器（#1098 E4）。
 *
 * 关键不变量：
 * 1. 所有凭据写盘在锁内完成，**释放锁之后**再发布新快照，避免回调观察者重入死锁；
 * 2. 凭据写入失败时立即清空内存绑定与待确认换绑状态，递增 [version] 并写入 [WeChatSessionPhase.ERROR]，
 *    后续刷新绝不会通过缓存恢复旧绑定；
 * 3. 保存/确认过程中若收到更新的快照或处于暂停状态，仅发布最终一致状态并返回失败，避免先广播过期成功；
 * 4. 切换账号或暂停自动推送时退出换绑状态并恢复可用删除入口，严格维持 Bot 权限边界。
 */
class WeChatSessionController(
    private val secretStore: WeChatSecretStore,
    private val onCredentialChanged: (() -> Unit)? = null,
) {
    private val lock = Any()
    private var versionSeq: Long = 0L
    private var currentHost: String = ""
    private var currentOwnerId: String = ""
    private var autoPushPaused: Boolean = false
    private var listenerRunning: Boolean = false
    private var remoteRevoked: Boolean = false
    private var rebindActive: Boolean = false
    private var credentialWriteFailed: Boolean = false
    private var lastErrorCode: String? = null

    private val _snapshot = MutableStateFlow(buildInitialSnapshot())
    val snapshot: StateFlow<WeChatSessionSnapshot> = _snapshot.asStateFlow()

    private fun buildInitialSnapshot(): WeChatSessionSnapshot {
        val hasToken = secretStore.hasToken.value
        val fp = secretStore.tokenFingerprintFlow.value
        return WeChatSessionSnapshot(
            version = 0L,
            phase = if (hasToken) WeChatSessionPhase.BOUND else WeChatSessionPhase.UNBOUND,
            hasToken = hasToken,
            tokenFingerprint = fp,
        )
    }

    /**
     * 原子保存/换绑 ClawBot Bot Token。
     *
     * @return true 仅当凭据落盘成功且最终状态与预期一致；若落盘失败或期间被暂停/撤销则返回 false。
     */
    fun saveToken(rawToken: String): Boolean {
        val trimmed = rawToken.trim()
        if (trimmed.isEmpty()) {
            clearToken()
            return false
        }
        val (published, succeeded) = synchronized(lock) {
            if (autoPushPaused) {
                return false
            }
            val writeRes = runCatching { secretStore.setBotToken(trimmed) }
            if (writeRes.isFailure) {
                Timber.w(
                    "WeChatSessionController: credential write failed (%s), invalidating binding",
                    writeRes.exceptionOrNull()?.javaClass?.simpleName,
                )
                runCatching { secretStore.clearBotToken() }
                    .onFailure { Timber.w("WeChatSessionController: failed to clear bot token after write error (%s)", it.javaClass.simpleName) }
                rebindActive = false
                remoteRevoked = false
                credentialWriteFailed = true
                lastErrorCode = ERROR_CREDENTIAL_WRITE_FAILED
                val errSnap = nextSnapshotLocked(
                    phaseOverride = WeChatSessionPhase.ERROR,
                    hasTokenOverride = false,
                    fpOverride = "",
                )
                errSnap to false
            } else {
                credentialWriteFailed = false
                lastErrorCode = null
                remoteRevoked = false
                rebindActive = false
                val snap = nextSnapshotLocked()
                snap to !autoPushPaused
            }
        }
        emitSnapshot(published)
        onCredentialChanged?.invoke()
        return succeeded
    }

    /** 彻底清除已存凭据、退出换绑与错误态并发布 UNBOUND 快照。 */
    fun clearToken() {
        val published = synchronized(lock) {
            runCatching { secretStore.clearBotToken() }
                .onFailure { Timber.w("WeChatSessionController: failed to clear bot token (%s)", it.javaClass.simpleName) }
            rebindActive = false
            remoteRevoked = false
            credentialWriteFailed = false
            lastErrorCode = null
            nextSnapshotLocked(
                phaseOverride = WeChatSessionPhase.UNBOUND,
                hasTokenOverride = false,
                fpOverride = "",
            )
        }
        emitSnapshot(published)
        onCredentialChanged?.invoke()
    }

    /** 进入换绑流程（仅在已有绑定或错误/撤销态下有意义）。 */
    fun beginRebind(): Boolean {
        val published = synchronized(lock) {
            if (autoPushPaused) {
                return false
            }
            rebindActive = true
            nextSnapshotLocked()
        }
        emitSnapshot(published)
        return true
    }

    /** 取消换绑，回到实际底层状态（BOUND / PAUSED / UNBOUND / REVOKED）。 */
    fun cancelRebind() {
        val published = synchronized(lock) {
            if (!rebindActive) return
            rebindActive = false
            nextSnapshotLocked()
        }
        emitSnapshot(published)
    }

    /** 远端 `getupdates` 或 `sendmessage` 报告 `REVOKED` 时立即挂起本地绑定并退出换绑。 */
    fun onRemoteRevoked() {
        val published = synchronized(lock) {
            remoteRevoked = true
            rebindActive = false
            lastErrorCode = ERROR_REMOTE_REVOKED
            nextSnapshotLocked(phaseOverride = WeChatSessionPhase.REVOKED)
        }
        emitSnapshot(published)
    }

    /** 同步设置与监听器运行态；切换账号或后台暂停时自动退出换绑模式。 */
    fun syncFromSettings(
        settings: NotificationSettings,
        isListenerRunning: Boolean = listenerRunning,
    ) {
        val nextHost = sanitizeHost(settings.wechatApiBaseUrl)
        val nextOwner = settings.wechatOwnerUserId.trim()
        val nextPaused = PROVIDER_ID in settings.pausedAutoProviderIds()

        val published = synchronized(lock) {
            val ownerChanged = currentOwnerId.isNotEmpty() && nextOwner != currentOwnerId
            val becamePaused = nextPaused && !autoPushPaused
            val changed = nextHost != currentHost ||
                nextOwner != currentOwnerId ||
                nextPaused != autoPushPaused ||
                isListenerRunning != listenerRunning

            currentHost = nextHost
            currentOwnerId = nextOwner
            autoPushPaused = nextPaused
            listenerRunning = isListenerRunning

            if (ownerChanged || becamePaused) {
                rebindActive = false
            }
            if (!changed && !ownerChanged && !becamePaused) {
                return
            }
            nextSnapshotLocked()
        }
        emitSnapshot(published)
    }

    /** 仅当远端/外部快照版本严格更新时才接受（防御乱序事件覆写新状态）。 */
    fun applyExternalSnapshot(incoming: WeChatSessionSnapshot): Boolean {
        val accepted = synchronized(lock) {
            if (incoming.version <= maxOf(versionSeq, _snapshot.value.version)) {
                return false
            }
            versionSeq = maxOf(versionSeq, incoming.version)
            currentHost = incoming.host
            listenerRunning = incoming.listenerRunning
            rebindActive = incoming.rebindActive
            remoteRevoked = incoming.phase == WeChatSessionPhase.REVOKED
            credentialWriteFailed = incoming.phase == WeChatSessionPhase.ERROR
            lastErrorCode = incoming.errorCode
            incoming
        }
        emitSnapshot(accepted)
        return true
    }

    /** 刷新只读快照：若处于凭据写入失败态，绝不从旧缓存复活绑定。 */
    fun refreshSnapshot(): WeChatSessionSnapshot {
        val published = synchronized(lock) {
            if (credentialWriteFailed) {
                return@synchronized _snapshot.value
            }
            nextSnapshotLocked()
        }
        emitSnapshot(published)
        return published
    }

    private fun nextSnapshotLocked(
        phaseOverride: WeChatSessionPhase? = null,
        hasTokenOverride: Boolean? = null,
        fpOverride: String? = null,
    ): WeChatSessionSnapshot {
        val hasToken = hasTokenOverride ?: (!credentialWriteFailed && secretStore.hasToken.value)
        val fp = fpOverride ?: if (hasToken) secretStore.tokenFingerprintFlow.value else ""
        val phase = phaseOverride ?: when {
            credentialWriteFailed -> WeChatSessionPhase.ERROR
            remoteRevoked -> WeChatSessionPhase.REVOKED
            rebindActive -> WeChatSessionPhase.REBINDING
            !hasToken -> WeChatSessionPhase.UNBOUND
            autoPushPaused -> WeChatSessionPhase.PAUSED
            else -> WeChatSessionPhase.BOUND
        }
        versionSeq += 1L
        return WeChatSessionSnapshot(
            version = versionSeq,
            host = currentHost,
            phase = phase,
            hasToken = hasToken,
            tokenFingerprint = fp,
            maskedOwnerId = maskIdentifier(currentOwnerId),
            listenerRunning = listenerRunning,
            rebindActive = rebindActive,
            errorCode = lastErrorCode,
        )
    }

    private fun emitSnapshot(next: WeChatSessionSnapshot) {
        // 锁外发射，严格单调版本保护
        while (true) {
            val cur = _snapshot.value
            if (next.version < cur.version) return
            if (_snapshot.compareAndSet(cur, next)) return
        }
    }

    companion object {
        const val PROVIDER_ID: String = "WeChatClawBot"
        const val ERROR_CREDENTIAL_WRITE_FAILED: String = "credential_write_failed"
        const val ERROR_REMOTE_REVOKED: String = "remote_revoked"

        internal fun sanitizeHost(rawBaseUrl: String): String {
            val trimmed = rawBaseUrl.trim()
            if (trimmed.isEmpty()) return ""
            return runCatching {
                val uri = URI(trimmed)
                val host = uri.host?.trim().orEmpty()
                if (host.isEmpty()) "" else if (uri.port > 0) "$host:${uri.port}" else host
            }.getOrDefault("")
        }

        internal fun maskIdentifier(raw: String): String {
            val trimmed = raw.trim()
            if (trimmed.isEmpty()) return ""
            if (trimmed.length <= 4) return "****"
            return "${trimmed.take(2)}***${trimmed.takeLast(2)}"
        }
    }
}
