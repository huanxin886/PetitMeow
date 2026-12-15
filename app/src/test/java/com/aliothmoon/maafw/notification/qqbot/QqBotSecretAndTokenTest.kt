package com.aliothmoon.maafw.notification.qqbot

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.notification.NotificationRunPermit
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import io.mockk.every
import io.mockk.mockkObject
import io.mockk.unmockkObject
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.test.runTest
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.util.concurrent.atomic.AtomicInteger

/**
 * 覆盖 QQ Bot 密钥库加密存储、运行许可指纹隔离、文本脱敏扩展，
 * 以及 AccessToken HTTP 200 错误码先验、数字/字符串 expires_in 兼容与并发单飞刷新。
 */
class QqBotSecretAndTokenTest {

    @Before
    fun setUp() {
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.IO } returns Dispatchers.Unconfined
    }

    @After
    fun tearDown() {
        unmockkObject(MaaDispatchers)
    }

    @Test
    fun secretStoreEncryptsReadsClearsAndNeverExposesPlaintextInToString() {
        val kv = InMemoryQqBotKeyValueStore()
        val store = QqBotSecretStore(kvStore = kv, cipher = FakeSecretCipher())

        assertFalse(store.hasAppSecret.value)
        assertNull(store.readAppSecretOrNull())
        assertEquals("", store.secretFingerprint())

        store.setAppSecret("  TOP_SECRET_QQ_KEY_123  ")
        assertTrue(store.hasAppSecret.value)
        assertEquals("TOP_SECRET_QQ_KEY_123", store.readAppSecretOrNull())
        val fp1 = store.secretFingerprint()
        assertEquals(16, fp1.length)
        // 磁盘中绝不存明文
        assertFalse(kv.getString("qqbot_app_secret_sealed").orEmpty().contains("TOP_SECRET_QQ_KEY_123"))
        assertFalse(store.toString().contains("TOP_SECRET_QQ_KEY_123"))

        // 更新密钥后指纹必须变化
        store.setAppSecret("ANOTHER_SECRET_456")
        val fp2 = store.secretFingerprint()
        assertNotEquals(fp1, fp2)

        // 解密异常容错：安全返回 null 而不崩溃
        val brokenStore = QqBotSecretStore(kvStore = kv, cipher = FakeSecretCipher(failDecrypt = true))
        assertNull(brokenStore.readAppSecretOrNull())

        store.clearAppSecret()
        assertFalse(store.hasAppSecret.value)
        assertNull(store.readAppSecretOrNull())
        assertEquals("", store.secretFingerprint())
    }

    @Test
    fun runPermitFingerprintDetectsQqBotConfigAndSecretChanges() {
        val base = NotificationSettings(
            qqBotAppId = "102000001",
            qqBotOwnerOpenId = "OPENID_ADMIN_A",
            qqBotMarkdownMode = "auto",
            qqBotSandbox = "false",
        )
        var secretFp = "fp_secret_v1"
        val fpProvider: (String) -> String = { id -> if (id == "QQBot") secretFp else "" }

        val initial = NotificationRunPermit.destinationFingerprint("QQBot", base, fpProvider)
        assertEquals(initial, NotificationRunPermit.destinationFingerprint("QQBot", base, fpProvider))

        // 修改接收者 OpenID -> 指纹变更
        assertNotEquals(
            initial,
            NotificationRunPermit.destinationFingerprint("QQBot", base.copy(qqBotOwnerOpenId = "OPENID_OTHER"), fpProvider),
        )
        // 修改 AppID -> 指纹变更
        assertNotEquals(
            initial,
            NotificationRunPermit.destinationFingerprint("QQBot", base.copy(qqBotAppId = "102000002"), fpProvider),
        )
        // 修改 AppSecret（外部加密库摘要变了）-> 指纹变更
        secretFp = "fp_secret_v2"
        assertNotEquals(
            initial,
            NotificationRunPermit.destinationFingerprint("QQBot", base, fpProvider),
        )
    }

    @Test
    fun textSanitizerRedactsQqBotTokenAndAppSecret() {
        val raw = "Authorization: QQBot eyJhbGciOiJIUzI1NiJ9.token12345 client_secret=MY_SECRET_VALUE app_secret:SECRET_999"
        val scrubbed = NotificationTextSanitizer.redactSecrets(raw)

        assertFalse(scrubbed.contains("token12345"))
        assertFalse(scrubbed.contains("MY_SECRET_VALUE"))
        assertFalse(scrubbed.contains("SECRET_999"))
        assertTrue(scrubbed.contains("QQBot [REDACTED]"))
        assertTrue(scrubbed.contains("client_secret=[REDACTED]"))
        assertTrue(scrubbed.contains("app_secret:[REDACTED]"))
    }

    @Test
    fun tokenManagerChecksHttp200ErrorCodeAndSupportsStringOrNumericExpiresIn() = runTest {
        var nowMs = 1_000_000L
        val credentials = QqBotCredentials("102001", "sec_abc", "fp_abc")

        // 1. HTTP 200 但 JSON 携带业务错误码 100016 -> Failed(auth_failed)
        val errHarness = OfflineHttpHarness { 200 to """{"code":100016,"message":"invalid appid or secret"}""" }
        val errMgr = QqBotTokenManager(errHarness.helper, clock = { nowMs })
        val authErr = errMgr.getAccessToken(credentials)
        assertTrue(authErr is QqBotTokenResult.Failed)
        assertEquals(R.string.notification_err_qqbot_auth_failed, ((authErr as QqBotTokenResult.Failed).message as UiText.Resource).resId)

        // 2. HTTP 200 下 100001 限频 -> Transient
        val rateHarness = OfflineHttpHarness { 200 to """{"code":100001,"message":"Too many requests"}""" }
        val rateRes = QqBotTokenManager(rateHarness.helper, clock = { nowMs }).getAccessToken(credentials)
        assertTrue(rateRes is QqBotTokenResult.Transient)

        // 3. HTTP 200 下 11298 IP 白名单 -> Failed(ip_whitelist)
        val ipHarness = OfflineHttpHarness { 200 to """{"code":11298,"message":"ip not in whitelist"}""" }
        val ipRes = QqBotTokenManager(ipHarness.helper, clock = { nowMs }).getAccessToken(credentials)
        assertTrue(ipRes is QqBotTokenResult.Failed)
        assertEquals(R.string.notification_err_qqbot_ip_whitelist, ((ipRes as QqBotTokenResult.Failed).message as UiText.Resource).resId)

        // 4. expires_in 为字符串 "7200" 与数字 3600 均能正确解析并在 <= 60s 窗口触发刷新
        val fetchCount = AtomicInteger(0)
        val okHarness = OfflineHttpHarness {
            val idx = fetchCount.incrementAndGet()
            if (idx == 1) {
                200 to """{"access_token":"tok_str_1","expires_in":"7200"}"""
            } else {
                200 to """{"access_token":"tok_num_2","expires_in":3600}"""
            }
        }
        val okMgr = QqBotTokenManager(okHarness.helper, clock = { nowMs })
        val first = okMgr.getAccessToken(credentials) as QqBotTokenResult.Success
        assertEquals("tok_str_1", first.accessToken)
        assertEquals(nowMs + 7_200_000L, first.expiresAtMs)

        // 距过期还有 61s -> 命中缓存不发请求
        nowMs += 7_139_000L
        val cached = okMgr.getAccessToken(credentials) as QqBotTokenResult.Success
        assertEquals("tok_str_1", cached.accessToken)
        assertEquals(1, fetchCount.get())

        // 距过期 <= 60s -> 触发刷新并拿到新 token
        nowMs += 2_000L
        val refreshed = okMgr.getAccessToken(credentials) as QqBotTokenResult.Success
        assertEquals("tok_num_2", refreshed.accessToken)
        assertEquals(2, fetchCount.get())
    }

    @Test
    fun tokenManagerSingleFlightCoalescesConcurrentRefreshes() = runTest {
        val fetchCount = AtomicInteger(0)
        val harness = OfflineHttpHarness {
            fetchCount.incrementAndGet()
            Thread.sleep(30L)
            200 to """{"access_token":"single_flight_tok","expires_in":7200}"""
        }
        val mgr = QqBotTokenManager(harness.helper)
        val creds = QqBotCredentials("102002", "sec_sf", "fp_sf")

        val results = (1..8).map {
            async(Dispatchers.Default) { mgr.getAccessToken(creds) }
        }.awaitAll()

        assertEquals(1, fetchCount.get())
        assertTrue(results.all { it is QqBotTokenResult.Success && it.accessToken == "single_flight_tok" })
    }
}
