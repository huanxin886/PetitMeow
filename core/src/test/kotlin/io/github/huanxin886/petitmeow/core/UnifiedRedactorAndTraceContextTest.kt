package io.github.huanxin886.petitmeow.core

import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogLevel
import io.github.huanxin886.petitmeow.core.logging.LogQueryFilter
import io.github.huanxin886.petitmeow.core.logging.RedactionProfile
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.logging.SqliteLogBackend
import io.github.huanxin886.petitmeow.core.logging.TraceContext
import io.github.huanxin886.petitmeow.core.logging.UnifiedRedactor
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.runBlocking
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class UnifiedRedactorAndTraceContextTest {

    @Test
    fun `LOCAL_DIAG and EXTERNAL_TELEMETRY redact full sensitive matrix idempotently`() {
        val raw = listOf(
            "ipv4=192.168.1.42:5555",
            "ipv6_port=[fe80::1]:5555",
            "ipv6_bare=2001:db8::1",
            "adb=adb://10.0.0.8:5555",
            "tcp=tcp:18421",
            "raw_ocr=\"Player Lv99 Coin 88888\"",
            "device_serial=SN99887766",
            "[ro.serialno]: [HW_SERIAL_12345]",
            "UID: 100234567",
            "\"uid\": \"778899\"",
            "uuid=123456",
            "task_id=90001",
            "error_code=500",
            "Authorization: Bearer tok_live_secret_987654",
            "cookie=session_secret_abc",
            "unlock_pin=246810",
            "spin 123456",
            "bare=sk-proj-abc1234567890XYZ",
            "gcp=AIzaSyDummyKey123456789012345",
            "gh=ghp_1234567890abcdef123456",
            "code=XBGD2026GIFT",
            "redeem_code=CUSTOM99",
            "email=alice@example.com",
            "nickname=StarryCat",
            "android=/data/user/0/io.github.huanxin886.petitmeow/files/a.log",
            """win=C:\Users\alice\secret.txt""",
            "dyn=MyDynamicSecret99",
        ).joinToString(" | ")

        val forbidden = listOf(
            "192.168.1.42",
            "fe80::1",
            "2001:db8::1",
            "adb://10.0.0.8:5555",
            "tcp:18421",
            "Player Lv99 Coin 88888",
            "SN99887766",
            "HW_SERIAL_12345",
            "100234567",
            "778899",
            "tok_live_secret_987654",
            "session_secret_abc",
            "246810",
            "sk-proj-abc1234567890XYZ",
            "AIzaSyDummyKey123456789012345",
            "ghp_1234567890abcdef123456",
            "XBGD2026GIFT",
            "CUSTOM99",
            "alice@example.com",
            "StarryCat",
            "/data/user/0/io.github.huanxin886.petitmeow/files/a.log",
            """C:\Users\alice\secret.txt""",
            "MyDynamicSecret99",
        )

        for (profile in listOf(RedactionProfile.LOCAL_DIAG, RedactionProfile.EXTERNAL_TELEMETRY)) {
            val out = UnifiedRedactor.redactText(
                input = raw,
                profile = profile,
                dynamicSecrets = listOf("MyDynamicSecret99"),
            )
            for (secret in forbidden) {
                assertFalse("$profile leaked [$secret] in: $out", secret in out)
            }
            assertTrue("$profile must keep uuid intact: $out", "uuid=123456" in out)
            assertTrue("$profile must keep task_id intact: $out", "task_id=90001" in out)
            assertTrue("$profile must keep error_code intact: $out", "error_code=500" in out)
            assertTrue("$profile must keep spin intact: $out", "spin 123456" in out)
            assertTrue("$profile must keep Bearer prefix: $out", "Authorization: Bearer ${UnifiedRedactor.REDACTED_SECRET}" in out)
            assertTrue("$profile must include REDACTED_ADDRESS", UnifiedRedactor.REDACTED_ADDRESS in out)
            assertTrue("$profile must include REDACTED_OCR", UnifiedRedactor.REDACTED_OCR in out)
            assertTrue("$profile must include REDACTED_UID", UnifiedRedactor.REDACTED_UID in out)
            assertTrue("$profile must include REDACTED_CODE", UnifiedRedactor.REDACTED_CODE in out)
            assertTrue("$profile must include REDACTED_EMAIL", UnifiedRedactor.REDACTED_EMAIL in out)
            assertTrue("$profile must include REDACTED_NAME", UnifiedRedactor.REDACTED_NAME in out)
            assertTrue("$profile must include REDACTED_PATH", UnifiedRedactor.REDACTED_PATH in out)
            assertTrue("$profile must include REDACTED_PIN", UnifiedRedactor.REDACTED_PIN in out)

            // 严格幂等
            assertEquals(out, UnifiedRedactor.redactText(out, profile = profile))
        }
    }

    @Test
    fun `AI_REDEEM_EXTRACT preserves public redeem codes while stripping PII and credentials`() {
        val raw = listOf(
            "UID: 999111222",
            "email=player@example.com",
            "pin=654321",
            "nickname=HiddenHero",
            "api_key=sk-test-secret-1234567890",
            "path=/sdcard/DCIM/shot.png",
            "ip=192.168.1.99:5555",
            "Code: XBGD2026NEW",
            "Gift: MWDX88SPRING",
            "redeem_code=STAR2026GIFT",
            "CDK: MEOW9988",
            "Bonus token: PETIT7788",
        ).joinToString(" | ")

        val out = UnifiedRedactor.redactText(
            input = raw,
            profile = RedactionProfile.AI_REDEEM_EXTRACT,
            dynamicSecrets = listOf("sk-test-secret-1234567890"),
        )

        // PII 与凭据全部清除
        listOf(
            "999111222",
            "player@example.com",
            "654321",
            "HiddenHero",
            "sk-test-secret-1234567890",
            "/sdcard/DCIM/shot.png",
            "192.168.1.99",
        ).forEach { secret ->
            assertFalse("AI_REDEEM_EXTRACT leaked [$secret] in: $out", secret in out)
        }

        // 公开兑换码必须完好保留给后续提取流程
        listOf("XBGD2026NEW", "MWDX88SPRING", "STAR2026GIFT", "MEOW9988", "PETIT7788").forEach { code ->
            assertTrue("AI_REDEEM_EXTRACT must preserve redeem code [$code] in: $out", code in out)
        }
    }

    @Test
    fun `SingleWriterLogStore appendBatch redacts text fields before persistence and ring emission`() = runBlocking {
        val persisted = mutableListOf<LogEvent>()
        val backend = object : SqliteLogBackend {
            override fun initializeSchema() = Unit
            override fun insertBatch(events: List<LogEvent>) {
                persisted += events
            }
            override fun query(filter: LogQueryFilter): List<LogEvent> = persisted.toList()
            override fun pruneOldestBeyond(maxRows: Int): Int = 0
            override fun countAll(): Int = persisted.size
            override fun close() = Unit
        }

        val store = SingleWriterLogStore(
            backend = backend,
            baseDispatcher = Dispatchers.Default,
            appSessionId = "app-redaction-test",
        )
        store.use {
            store.appendBatch(
                listOf(
                    LogEvent(
                        timestampEpochMs = 1_000L,
                        sessionId = "exec-1",
                        taskId = "PetitFishing",
                        module = "runner",
                        level = LogLevel.INFO,
                        message = "UID: 102863335 ip=192.168.1.15:5555 email=test@example.com code=XBGD2026A",
                        extraJson = """{"raw_ocr":"FullScreenText","api_key":"sk-proj-secret12345678"}""",
                    ),
                ),
            )

            assertEquals(1, persisted.size)
            val saved = persisted.single()
            val ringEvent = store.recentInMemorySnapshot().single()
            for (ev in listOf(saved, ringEvent)) {
                val combined = "${ev.message} ${ev.extraJson}"
                listOf("102863335", "192.168.1.15", "test@example.com", "XBGD2026A", "FullScreenText", "sk-proj-secret12345678")
                    .forEach { secret ->
                        assertFalse("appendBatch leaked [$secret]: $combined", secret in combined)
                    }
                assertTrue(UnifiedRedactor.REDACTED_UID in ev.message)
                assertTrue(UnifiedRedactor.REDACTED_ADDRESS in ev.message)
                assertTrue(UnifiedRedactor.REDACTED_EMAIL in ev.message)
                assertTrue(UnifiedRedactor.REDACTED_CODE in ev.message)
                assertTrue(UnifiedRedactor.REDACTED_OCR in ev.extraJson)
                assertTrue(UnifiedRedactor.REDACTED_SECRET in ev.extraJson)
            }
        }
    }

    @Test
    fun `TraceContext immutable builders preserve and update correlation fields`() {
        val base = TraceContext(appSessionId = "app-1", executionId = "exec-1")
        assertEquals(TraceContext.UNSET_ROUND_INDEX, base.roundIndex)
        assertNull(base.taskInstanceId)

        val scoped = base
            .withTask(taskName = "PetitFishing", taskInstanceId = "fish#1", taskAttempt = 2)
            .withStage(opStage = "bite_detect", roundIndex = 3)
            .withSpan(traceId = "trace-abc", spanId = "span-xyz")
            .withError("MODEL_INFER_FAILED")

        assertEquals("app-1", scoped.appSessionId)
        assertEquals("exec-1", scoped.executionId)
        assertEquals("PetitFishing", scoped.taskName)
        assertEquals("fish#1", scoped.taskInstanceId)
        assertEquals(2, scoped.taskAttempt)
        assertEquals(3, scoped.roundIndex)
        assertEquals("bite_detect", scoped.opStage)
        assertEquals("trace-abc", scoped.traceId)
        assertEquals("span-xyz", scoped.spanId)
        assertEquals("MODEL_INFER_FAILED", scoped.errorCode)
        // 原实例不可变
        assertNull(base.taskName)
        assertNull(base.errorCode)
    }

    @Test
    fun `redacts escaped quotes, nested escaped JSON, and JSON double-backslash Windows paths cleanly`() {
        val rawPass = """{"password":"ab\"REAL_PASS_TAIL"}"""
        val outPass = UnifiedRedactor.redactText(rawPass, RedactionProfile.LOCAL_DIAG)
        assertFalse("Escaped-quote password tail leaked: $outPass", "REAL_PASS_TAIL" in outPass)
        assertEquals(UnifiedRedactor.REDACTED_SECRET, Json.parseToJsonElement(outPass).jsonObject["password"]!!.jsonPrimitive.content)
        assertEquals(outPass, UnifiedRedactor.redactText(outPass, RedactionProfile.LOCAL_DIAG))

        val rawOcr = """{"raw_ocr":"Player \"Vip\" Coin"}"""
        val outOcr = UnifiedRedactor.redactText(rawOcr, RedactionProfile.LOCAL_DIAG)
        assertFalse("Escaped-quote raw_ocr leaked: $outOcr", "Vip" in outOcr || "Coin" in outOcr)
        assertEquals(UnifiedRedactor.REDACTED_OCR, Json.parseToJsonElement(outOcr).jsonObject["raw_ocr"]!!.jsonPrimitive.content)
        assertEquals(outOcr, UnifiedRedactor.redactText(outOcr, RedactionProfile.LOCAL_DIAG))

        val rawNestedEscaped =
            """{"detail":"{\"password\":\"ab\\\"REAL_PASS_TAIL\",\"raw_ocr\":\"Player \\\"Vip\\\" Coin\",\"token\":\"tok_999\"}"}"""
        val outNested = UnifiedRedactor.redactText(rawNestedEscaped, RedactionProfile.LOCAL_DIAG)
        listOf("REAL_PASS_TAIL", "Vip", "Coin", "tok_999").forEach { secret ->
            assertFalse("Nested escaped JSON leaked [$secret]: $outNested", secret in outNested)
        }
        val innerJsonText = Json.parseToJsonElement(outNested).jsonObject["detail"]!!.jsonPrimitive.content
        val innerObj = Json.parseToJsonElement(innerJsonText).jsonObject
        assertEquals(UnifiedRedactor.REDACTED_SECRET, innerObj["password"]!!.jsonPrimitive.content)
        assertEquals(UnifiedRedactor.REDACTED_OCR, innerObj["raw_ocr"]!!.jsonPrimitive.content)
        assertEquals(UnifiedRedactor.REDACTED_SECRET, innerObj["token"]!!.jsonPrimitive.content)
        assertEquals(outNested, UnifiedRedactor.redactText(outNested, RedactionProfile.LOCAL_DIAG))

        val rawWinJson = """{"p":"C:\\Users\\alice\\secret.txt"}"""
        val outWinJson = UnifiedRedactor.redactText(rawWinJson, RedactionProfile.LOCAL_DIAG)
        assertFalse("Double-backslash Windows path leaked: $outWinJson", "alice" in outWinJson || "secret.txt" in outWinJson)
        assertEquals(UnifiedRedactor.REDACTED_PATH, Json.parseToJsonElement(outWinJson).jsonObject["p"]!!.jsonPrimitive.content)
        assertEquals(outWinJson, UnifiedRedactor.redactText(outWinJson, RedactionProfile.LOCAL_DIAG))
    }

    @Test
    fun `semantic key ASCII trim and AI_REDEEM_EXTRACT exact key allowlist prevent bypasses`() {
        assertTrue(UnifiedRedactor.isSensitiveSemanticKey(" star_code "))
        assertTrue(UnifiedRedactor.isSensitiveSemanticKey("\tSTAR_CODE\r\n"))
        assertFalse(UnifiedRedactor.isSensitiveSemanticKey(" prompt_tokens "))
        assertFalse(UnifiedRedactor.isSensitiveSemanticKey("\t total_tokens \n"))
        // 非 ASCII 空白（如全角空格 \u3000）不裁剪，与 C++ telemetry_redact.cpp 100% 一致
        assertFalse(UnifiedRedactor.isSensitiveSemanticKey("\u3000star_code"))

        // AI_REDEEM_EXTRACT 仅放行精确兑换码键，不放行组合敏感键
        assertFalse(UnifiedRedactor.isSensitiveKey("redeem_code", RedactionProfile.AI_REDEEM_EXTRACT))
        assertFalse(UnifiedRedactor.isSensitiveKey("gift_codes", RedactionProfile.AI_REDEEM_EXTRACT))
        assertTrue(UnifiedRedactor.isSensitiveKey("redeem_api_key", RedactionProfile.AI_REDEEM_EXTRACT))
        assertTrue(UnifiedRedactor.isSensitiveKey("redeem_secret", RedactionProfile.AI_REDEEM_EXTRACT))
        assertTrue(UnifiedRedactor.isSensitiveKey("gift_code_token", RedactionProfile.AI_REDEEM_EXTRACT))
    }

    @Test
    fun `semantic redaction locks 7 exact uid and account keys while allowing non-sensitive uid-like config keys`() {
        val sensitiveKeys = listOf(
            "uid",
            "player_uid",
            "playeruid",
            "account_id",
            "accountid",
            "user_id",
            "userid",
        )
        for (key in sensitiveKeys) {
            assertTrue("Expected sensitive semantic key: $key", UnifiedRedactor.isSensitiveSemanticKey(key))
            assertTrue(
                "Expected case-insensitive ASCII-trimmed sensitive semantic key: $key",
                UnifiedRedactor.isSensitiveSemanticKey("  ${key.uppercase()}\t"),
            )
        }

        val safeConfigKeys = listOf(
            "radiant_screenshot_mask_uid",
            "miracle_feast_screenshot_mask_uid",
            "bpp_uid",
            "uuid",
            "guide_modal",
            "water_watch_during_guide_back",
            "account_hash",
            "uid_hash",
        )
        for (key in safeConfigKeys) {
            assertFalse("Non-sensitive key MUST NOT be semantically redacted: $key", UnifiedRedactor.isSensitiveSemanticKey(key))
        }

        val payload = Json.parseToJsonElement(
            """
            {
              "uid": "102863335",
              "player_uid": 102863336,
              "playeruid": "102863337",
              "account_id": "acc_998877",
              "accountid": "acc_998878",
              "user_id": "usr_554433",
              "userid": "",
              "radiant_screenshot_mask_uid": true,
              "miracle_feast_screenshot_mask_uid": false,
              "bpp_uid": "tile_01",
              "uuid": "550e8400-e29b-41d4-a716-446655440000",
              "guide_modal": true,
              "water_watch_during_guide_back": true,
              "account_hash": "a1b2c3d4",
              "uid_hash": "e5f60718"
            }
            """.trimIndent(),
        ).jsonObject

        val sanitized = UnifiedRedactor.sanitizeSemanticJsonObject(payload)

        for (key in listOf("uid", "player_uid", "playeruid", "account_id", "accountid", "user_id")) {
            assertEquals(
                "Key $key must be redacted",
                UnifiedRedactor.REDACTED_SECRET,
                sanitized[key]!!.jsonPrimitive.content,
            )
        }
        // 空字符串按跨端契约原样保留
        assertEquals("", sanitized["userid"]!!.jsonPrimitive.content)

        // 8 个安全配置键与值必须 100% 原样放行
        assertEquals("true", sanitized["radiant_screenshot_mask_uid"]!!.jsonPrimitive.content)
        assertEquals("false", sanitized["miracle_feast_screenshot_mask_uid"]!!.jsonPrimitive.content)
        assertEquals("tile_01", sanitized["bpp_uid"]!!.jsonPrimitive.content)
        assertEquals("550e8400-e29b-41d4-a716-446655440000", sanitized["uuid"]!!.jsonPrimitive.content)
        assertEquals("true", sanitized["guide_modal"]!!.jsonPrimitive.content)
        assertEquals("true", sanitized["water_watch_during_guide_back"]!!.jsonPrimitive.content)
        assertEquals("a1b2c3d4", sanitized["account_hash"]!!.jsonPrimitive.content)
        assertEquals("e5f60718", sanitized["uid_hash"]!!.jsonPrimitive.content)
    }

    @Test
    fun `redacts bare github_pat fine-grained tokens and githubToken key-value pairs idempotently`() {
        val pat = "github_pat_11ABCDEFG0123456789_xyzXYZ9876543210"
        val raw = """auth failed with $pat and {"githubToken":"my_secret_pat_val","github_token":"other_secret"}"""
        val scrubbed = UnifiedRedactor.redactText(raw, RedactionProfile.LOCAL_DIAG)
        assertFalse("Fine-grained PAT leaked: $scrubbed", pat in scrubbed)
        assertFalse("githubToken value leaked: $scrubbed", "my_secret_pat_val" in scrubbed)
        assertFalse("github_token value leaked: $scrubbed", "other_secret" in scrubbed)
        assertEquals(scrubbed, UnifiedRedactor.redactText(scrubbed, RedactionProfile.LOCAL_DIAG))
        assertTrue(UnifiedRedactor.isSensitiveKey("githubToken", RedactionProfile.EXTERNAL_TELEMETRY))
        assertTrue(UnifiedRedactor.isSensitiveKey("github_token", RedactionProfile.LOCAL_DIAG))
    }
}
