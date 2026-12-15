package com.aliothmoon.maafw.notification.qqbot

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import com.aliothmoon.maafw.util.HttpClientHelper
import com.aliothmoon.maafw.util.readBody
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.longOrNull
import timber.log.Timber
import java.io.IOException

/** Token 获取结果，严格仅在内存流转。 */
sealed interface QqBotTokenResult {
    data class Success(val accessToken: String, val expiresAtMs: Long) : QqBotTokenResult
    data class Failed(
        val message: UiText,
        val errCode: Int? = null,
        val httpCode: Int = 0,
        val rawReason: String = "",
    ) : QqBotTokenResult

    data class Transient(
        val message: UiText,
        val errCode: Int? = null,
        val httpCode: Int = 0,
        val rawReason: String = "",
    ) : QqBotTokenResult
}

/**
 * QQ 官方 Bot AccessToken 内存单飞管理器。
 *
 * - 严格遵守官方刷新窗口：默认 7200s 有效期，仅在距过期 `<= 60s` 内或收到 401/11243 强刷时发起刷新；
 * - 使用 [Mutex] 双检实现并发单飞，防止多条通知与网关握手同时轰炸 `100001` 限频；
 * - 响应先验 HTTP 200 JSON 业务 `code`（QQ 开放平台凭据错误常在 HTTP 200 下返回非零 `code`）；
 * - 宽容解析 `expires_in`（官方文档正文为 number，示例为 string `"7200"`，两者均兼容）；
 * - `access_token` 仅缓存在内存，绝不落盘或打印日志。
 */
class QqBotTokenManager(
    private val httpClient: HttpClientHelper,
    private val tokenUrl: String = QqBotApiEndpoints.DEFAULT_TOKEN_URL,
    private val clock: () -> Long = System::currentTimeMillis,
) {
    private val mutex = Mutex()

    @Volatile
    private var cached: CachedToken? = null

    private var lastFetchAtMs: Long = 0L

    private data class CachedToken(
        val appId: String,
        val secretFingerprint: String,
        val accessToken: String,
        val expiresAtMs: Long,
        val fetchedAtMs: Long,
    )

    suspend fun getAccessToken(
        credentials: QqBotCredentials,
        forceRefresh: Boolean = false,
    ): QqBotTokenResult {
        val appId = credentials.appId.trim()
        val appSecret = credentials.appSecret.trim()
        if (appId.isEmpty()) {
            return QqBotTokenResult.Failed(uiTextOf(R.string.notification_err_qqbot_appid_empty))
        }
        if (appSecret.isEmpty()) {
            return QqBotTokenResult.Failed(uiTextOf(R.string.notification_err_qqbot_secret_empty))
        }

        val entryTimeMs = clock()
        if (!forceRefresh) {
            cached?.takeIf { it.isValidFor(appId, credentials.secretFingerprint, entryTimeMs) }?.let {
                return QqBotTokenResult.Success(it.accessToken, it.expiresAtMs)
            }
        }

        return mutex.withLock {
            val nowMs = clock()
            val current = cached
            if (current != null && current.matches(appId, credentials.secretFingerprint)) {
                val stillFresh = nowMs < current.expiresAtMs - REFRESH_LEAD_MS
                // 等锁期间已有另一协程完成刷新时直接复用，避免并发重复请求
                if (!forceRefresh && stillFresh) {
                    return@withLock QqBotTokenResult.Success(current.accessToken, current.expiresAtMs)
                }
                if (forceRefresh && current.fetchedAtMs > entryTimeMs && stillFresh) {
                    return@withLock QqBotTokenResult.Success(current.accessToken, current.expiresAtMs)
                }
                // 服务端在接近到期窗口仍返回相同旧 token 时，至少退避 5s 防止刷爆 100001
                if (!forceRefresh && nowMs < current.expiresAtMs && nowMs - lastFetchAtMs < MIN_RETRY_GAP_MS) {
                    return@withLock QqBotTokenResult.Success(current.accessToken, current.expiresAtMs)
                }
            }
            fetchAndCacheLocked(appId, appSecret, credentials.secretFingerprint)
        }
    }

    /** 收到 OpenAPI 401 或 11243 后作废当前内存 Token。 */
    suspend fun invalidate(expectedToken: String? = null) {
        mutex.withLock {
            val cur = cached ?: return@withLock
            if (expectedToken == null || cur.accessToken == expectedToken) {
                cached = null
            }
        }
    }

    /** 凭据清空或停机时清理内存缓存。 */
    suspend fun clear() {
        mutex.withLock {
            cached = null
            lastFetchAtMs = 0L
        }
    }

    private suspend fun fetchAndCacheLocked(
        appId: String,
        appSecret: String,
        secretFingerprint: String,
    ): QqBotTokenResult {
        val payload = qqBotJson.encodeToString(QqBotTokenRequest(appId = appId, clientSecret = appSecret))
        val response = try {
            httpClient.post(url = tokenUrl, body = payload)
        } catch (e: CancellationException) {
            throw e
        } catch (e: IOException) {
            Timber.w("QqBotTokenManager: network error fetching access token (%s)", e.javaClass.simpleName)
            return QqBotTokenResult.Transient(
                message = uiTextOf(R.string.notification_err_network),
                rawReason = e.javaClass.simpleName,
            )
        } catch (t: Throwable) {
            Timber.w("QqBotTokenManager: unexpected error fetching access token (%s)", t.javaClass.simpleName)
            return QqBotTokenResult.Transient(
                message = uiTextOf(R.string.notification_err_network),
                rawReason = t.javaClass.simpleName,
            )
        }

        val httpCode = response.code
        val rawBody = try {
            response.readBody()
        } catch (e: CancellationException) {
            throw e
        } catch (_: Throwable) {
            ""
        }
        val parsedObj = runCatching { qqBotJson.parseToJsonElement(rawBody) as? JsonObject }.getOrNull()

        val errCode = parsedObj?.readInt("code")
        val errMsg = parsedObj?.readString("message") ?: parsedObj?.readString("msg")

        // 官方接口即使在凭据错误时也可能返回 HTTP 200 + 非零 code，必须优先检查 code
        if (errCode != null && errCode != 0) {
            return mapTokenError(httpCode = httpCode, errCode = errCode, rawMsg = errMsg)
        }

        if (httpCode == 429 || httpCode >= 500) {
            return QqBotTokenResult.Transient(
                message = if (httpCode == 429) {
                    uiTextOf(R.string.notification_err_qqbot_rate_limited)
                } else {
                    uiTextOf(R.string.notification_err_network)
                },
                errCode = errCode,
                httpCode = httpCode,
                rawReason = sanitizeReason(errMsg, "HTTP $httpCode"),
            )
        }

        if (httpCode !in 200..299) {
            return mapTokenError(httpCode = httpCode, errCode = errCode, rawMsg = errMsg)
        }

        val accessToken = parsedObj?.readString("access_token")?.trim().orEmpty()
        if (accessToken.isEmpty()) {
            return QqBotTokenResult.Failed(
                message = uiTextOf(R.string.notification_err_qqbot_auth_failed),
                httpCode = httpCode,
                rawReason = "missing_access_token",
            )
        }

        val expiresInSecs = parsedObj?.readFlexibleLong("expires_in")
            ?.takeIf { it > 0L }
            ?: DEFAULT_EXPIRES_IN_SECS
        val fetchedAt = clock()
        val expiresAt = fetchedAt + expiresInSecs * 1_000L
        lastFetchAtMs = fetchedAt
        cached = CachedToken(
            appId = appId,
            secretFingerprint = secretFingerprint,
            accessToken = accessToken,
            expiresAtMs = expiresAt,
            fetchedAtMs = fetchedAt,
        )
        return QqBotTokenResult.Success(accessToken = accessToken, expiresAtMs = expiresAt)
    }

    private fun mapTokenError(httpCode: Int, errCode: Int?, rawMsg: String?): QqBotTokenResult {
        val reason = sanitizeReason(rawMsg, "HTTP $httpCode")
        return when {
            errCode == QqBotErrorCodes.TOKEN_RATE_LIMITED || httpCode == 429 -> QqBotTokenResult.Transient(
                message = uiTextOf(R.string.notification_err_qqbot_rate_limited),
                errCode = errCode,
                httpCode = httpCode,
                rawReason = reason,
            )

            errCode in QqBotErrorCodes.IP_WHITELIST_CODES -> QqBotTokenResult.Failed(
                message = uiTextOf(R.string.notification_err_qqbot_ip_whitelist),
                errCode = errCode,
                httpCode = httpCode,
                rawReason = reason,
            )

            errCode in QqBotErrorCodes.AUTH_FAILURE_CODES || httpCode == 401 || httpCode == 403 ->
                QqBotTokenResult.Failed(
                    message = uiTextOf(R.string.notification_err_qqbot_auth_failed),
                    errCode = errCode,
                    httpCode = httpCode,
                    rawReason = reason,
                )

            else -> QqBotTokenResult.Failed(
                message = uiTextOf(
                    R.string.notification_err_qqbot_api_error,
                    (errCode ?: httpCode).toString(),
                    reason,
                ),
                errCode = errCode,
                httpCode = httpCode,
                rawReason = reason,
            )
        }
    }

    private fun CachedToken.matches(appId: String, secretFingerprint: String): Boolean =
        this.appId == appId && this.secretFingerprint == secretFingerprint

    private fun CachedToken.isValidFor(appId: String, secretFingerprint: String, nowMs: Long): Boolean =
        matches(appId, secretFingerprint) && nowMs < expiresAtMs - REFRESH_LEAD_MS

    companion object {
        /** 提前 60 秒进入刷新窗口，对齐 QQ 开放平台 `<= 60s` 签发新 Token 规则。 */
        const val REFRESH_LEAD_MS: Long = 60_000L
        const val MIN_RETRY_GAP_MS: Long = 5_000L
        const val DEFAULT_EXPIRES_IN_SECS: Long = 7_200L
    }
}

internal fun JsonObject.readString(key: String): String? =
    (this[key] as? JsonPrimitive)?.contentOrNull

internal fun JsonObject.readInt(key: String): Int? {
    val prim = this[key] as? JsonPrimitive ?: return null
    return prim.intOrNull ?: prim.contentOrNull?.trim()?.toIntOrNull()
}

internal fun JsonObject.readFlexibleLong(key: String): Long? {
    val prim = this[key] as? JsonPrimitive ?: return null
    return prim.longOrNull ?: prim.contentOrNull?.trim()?.toLongOrNull()
}

internal fun sanitizeReason(rawMsg: String?, fallback: String): String {
    val cleaned = NotificationTextSanitizer.sanitizeInline(rawMsg.orEmpty(), 120)
    return cleaned.ifEmpty { fallback }
}
