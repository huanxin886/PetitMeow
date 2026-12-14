package com.aliothmoon.maafw.redeem

import com.aliothmoon.maafw.runner.LiveRunMetricsBus
import com.aliothmoon.maafw.runner.parsePetitMetricLine
import java.io.File
import java.time.LocalDateTime
import java.time.ZoneOffset
import java.util.concurrent.atomic.AtomicInteger
import kotlinx.coroutines.test.runTest
import okhttp3.Interceptor
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Protocol
import okhttp3.Response
import okhttp3.ResponseBody.Companion.toResponseBody
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class RedeemCodeSyncRepositoryTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @After
    fun tearDown() {
        RedeemCodeSyncBus.resetForTest()
    }

    private fun utc8Millis(year: Int, month: Int, day: Int, hour: Int = 0, minute: Int = 0, second: Int = 0): Long =
        LocalDateTime.of(year, month, day, hour, minute, second)
            .toInstant(ZoneOffset.ofHours(8))
            .toEpochMilli()

    private fun fakeOkHttp(handler: (okhttp3.Request) -> Pair<Int, String>): Pair<OkHttpClient, AtomicInteger> {
        val calls = AtomicInteger(0)
        val client = OkHttpClient.Builder()
            .addInterceptor(Interceptor { chain ->
                calls.incrementAndGet()
                val req = chain.request()
                val (code, body) = handler(req)
                Response.Builder()
                    .request(req)
                    .protocol(Protocol.HTTP_1_1)
                    .code(code)
                    .message(if (code == 200) "OK" else "ERR")
                    .body(body.toResponseBody("application/json".toMediaType()))
                    .build()
            })
            .build()
        return client to calls
    }

    @Test
    fun `offline load and default pre-run resolution never trigger network calls`() = runTest {
        val bundled = File(tempFolder.root, "bundled.json").apply {
            writeText("""{"updated_at":"2026-12-04","codes":["BUNDLED01","BUNDLED02"]}""", Charsets.UTF_8)
        }
        val (client, calls) = fakeOkHttp {
            throw AssertionError("Silent network request is strictly forbidden!")
        }
        val repo = RedeemCodeSyncRepository(
            storageDir = File(tempFolder.root, "store"),
            okHttpClient = client,
            bundledCodesFileProvider = { bundled },
            clockMillis = { utc8Millis(2026, 12, 14, 12, 0) },
        )

        val snap = repo.loadOfflineSnapshot()
        assertEquals(RedeemCatalogSource.BUNDLED, snap.catalog.source)
        assertEquals(listOf("BUNDLED01", "BUNDLED02"), snap.catalog.codes.map { it.code })

        val injection = repo.resolveInjectionForRun(
            allowNetworkSync = false,
            extraCustomCsv = "CUSTOM01",
            selectedAccountHash = RedeemCodeSyncRepository.DEFAULT_ACCOUNT_HASH,
        )
        assertEquals(0, calls.get())
        assertEquals("BUNDLED01,BUNDLED02", injection.onlineCodesCsv)
        assertEquals("CUSTOM01", injection.customCodesCsv)
        assertEquals(RedeemCatalogSource.BUNDLED, injection.source)
    }

    @Test
    fun `utc+8 expires_at parsing handles datetime, date-only, iso, and blank boundaries`() {
        val exactMinute = RedeemCodeSyncRepository.parseExpiresAtEpochMs("2027-01-03 10:00")
        assertEquals(utc8Millis(2027, 1, 3, 10, 0, 0), exactMinute)

        val dateOnly = RedeemCodeSyncRepository.parseExpiresAtEpochMs("2026-12-14")
        assertEquals(utc8Millis(2026, 12, 14, 23, 59, 59), dateOnly)

        val slashFormat = RedeemCodeSyncRepository.parseExpiresAtEpochMs("2026/12/14 18:30:15")
        assertEquals(utc8Millis(2026, 12, 14, 18, 30, 15), slashFormat)

        val isoUtc = RedeemCodeSyncRepository.parseExpiresAtEpochMs("2026-12-14T10:00:00Z")
        assertEquals(utc8Millis(2026, 12, 14, 18, 0, 0), isoUtc)

        assertNull(RedeemCodeSyncRepository.parseExpiresAtEpochMs(""))
        assertNull(RedeemCodeSyncRepository.parseExpiresAtEpochMs("   "))

        val entry = RedeemCodeEntry(code = "TIME01", expiresAt = "2026-12-14 20:00")
        val atBoundary = utc8Millis(2026, 12, 14, 20, 0, 0)
        assertFalse(RedeemCodeSyncRepository.isCodeExpired(entry, atBoundary))
        assertTrue(RedeemCodeSyncRepository.isCodeExpired(entry, atBoundary + 1L))
        assertFalse(RedeemCodeSyncRepository.isCodeExpired(RedeemCodeEntry(code = "PERMANENT"), atBoundary + 999999L))
    }

    @Test
    fun `online sync validates schema, filters expired codes, persists cache, and preserves cache on failure`() = runTest {
        val bundled = File(tempFolder.root, "bundled.json").apply {
            writeText("""{"updated_at":"2026-12-04","codes":["FALLBACK01"]}""", Charsets.UTF_8)
        }
        var nextStatus = 200
        var nextBody = """
            {
              "author": "MortalCat",
              "codes": [
                {"code": "ACTIVE01", "reward": "Whistle*10", "expires_at": "2027-01-03 10:00"},
                {"code": "active01", "reward": "Duplicate", "expires_at": ""},
                {"code": "EXPIRED01", "reward": "Old", "expires_at": "2026-12-01 09:00"},
                {"code": "PERMA01", "reward": "Coins*500", "expires_at": ""}
              ]
            }
        """.trimIndent()
        val (client, calls) = fakeOkHttp { nextStatus to nextBody }
        val storageDir = File(tempFolder.root, "store")
        val nowMs = utc8Millis(2026, 12, 14, 22, 0)

        val repo = RedeemCodeSyncRepository(
            storageDir = storageDir,
            okHttpClient = client,
            bundledCodesFileProvider = { bundled },
            clockMillis = { nowMs },
        )

        val okRes = repo.syncOnlineCodes()
        assertTrue("Expected Success, got $okRes", okRes is RedeemSyncResult.Success)
        okRes as RedeemSyncResult.Success
        assertEquals(1, calls.get())
        assertEquals(RedeemCatalogSource.REMOTE, okRes.snapshot.catalog.source)
        assertEquals("MortalCat", okRes.snapshot.catalog.author)
        assertEquals(2, okRes.activeCount)
        assertEquals(1, okRes.expiredFilteredCount)

        // Bad schema must be rejected and preserve previous cache
        nextBody = """{"author":"Bad","codes":[]}"""
        val badRes = repo.syncOnlineCodes()
        assertTrue(badRes is RedeemSyncResult.Failure)
        badRes as RedeemSyncResult.Failure
        assertEquals(RedeemCodeSyncRepository.ERROR_INVALID_SCHEMA, badRes.errorCode)
        assertEquals(RedeemCatalogSource.CACHE, badRes.fallback.catalog.source)
        assertEquals(listOf("ACTIVE01", "EXPIRED01", "PERMA01"), badRes.fallback.catalog.codes.map { it.code })

        // Oversize response (> 512 KiB) must be rejected without clobbering cache
        nextBody = "{" + " ".repeat(RedeemCodeSyncRepository.MAX_RESPONSE_BYTES + 128) + "}"
        val bigRes = repo.syncOnlineCodes()
        assertTrue(bigRes is RedeemSyncResult.Failure)
        assertEquals(RedeemCodeSyncRepository.ERROR_RESPONSE_TOO_LARGE, (bigRes as RedeemSyncResult.Failure).errorCode)

        // Non-200 HTTP must fall back cleanly to cached catalog
        nextStatus = 503
        nextBody = "service unavailable"
        val errRes = repo.syncOnlineCodes()
        assertTrue(errRes is RedeemSyncResult.Failure)
        assertEquals(RedeemCodeSyncRepository.ERROR_NETWORK, (errRes as RedeemSyncResult.Failure).errorCode)

        // Pre-run resolution with allowNetworkSync=false filters EXPIRED01 and returns only active codes
        val injection = repo.resolveInjectionForRun(allowNetworkSync = false)
        assertEquals("ACTIVE01,PERMA01", injection.onlineCodesCsv)
        assertEquals(2, injection.activeCount)
        assertEquals(1, injection.expiredFilteredCount)
    }

    @Test
    fun `hashed UID buckets isolate redemption records and never persist raw UID on disk`() = runTest {
        val rawUidA = "987654321"
        val rawUidB = "111222333"
        val hashA = requireNotNull(RedeemCodeSyncRepository.hashAccountUid("UID: $rawUidA"))
        val hashB = requireNotNull(RedeemCodeSyncRepository.hashAccountUid(rawUidB))
        assertTrue(hashA.startsWith("acct_"))
        assertEquals(21, hashA.length)
        assertFalse(hashA == hashB)
        assertFalse(hashA.contains(rawUidA))
        assertEquals(RedeemCodeSyncRepository.DEFAULT_ACCOUNT_HASH, RedeemCodeSyncRepository.sanitizeAccountHash(rawUidA))
        assertEquals(hashA, RedeemCodeSyncRepository.sanitizeAccountHash(hashA))

        val storageDir = File(tempFolder.root, "store")
        val bundled = File(tempFolder.root, "bundled.json").apply {
            writeText("""{"codes":["CODE_A","CODE_B","CODE_C"]}""", Charsets.UTF_8)
        }
        val (client, _) = fakeOkHttp { throw AssertionError("No network expected") }
        val repo = RedeemCodeSyncRepository(
            storageDir = storageDir,
            okHttpClient = client,
            bundledCodesFileProvider = { bundled },
        )

        repo.recordCodeOutcome(hashA, "CODE_A", RedeemCodeOutcome.REDEEMED)
        repo.recordCodeOutcome(hashB, "CODE_B", RedeemCodeOutcome.INVALID)
        // Attempting to pass raw UID directly must be coerced to "default", never saved as raw UID
        repo.recordCodeOutcome(rawUidA, "CODE_C", RedeemCodeOutcome.REDEEMED)

        val injA = repo.resolveInjectionForRun(allowNetworkSync = false, selectedAccountHash = hashA)
        val injB = repo.resolveInjectionForRun(allowNetworkSync = false, selectedAccountHash = hashB)
        val injDefault = repo.resolveInjectionForRun(allowNetworkSync = false, selectedAccountHash = "default")

        assertEquals("CODE_A", injA.skipCodesCsv)
        assertEquals("CODE_B", injB.skipCodesCsv)
        assertEquals("CODE_C", injDefault.skipCodesCsv)

        val rawHistoryText = File(storageDir, RedeemCodeSyncRepository.HISTORY_FILE_NAME).readText(Charsets.UTF_8)
        assertFalse("Raw UID A leaked onto disk!", rawHistoryText.contains(rawUidA))
        assertFalse("Raw UID B leaked onto disk!", rawHistoryText.contains(rawUidB))
        assertTrue(rawHistoryText.contains(hashA))
        assertTrue(rawHistoryText.contains(hashB))
    }

    @Test
    fun `LiveRunMetricsBus forwards redeem_codes metric lines into RedeemCodeSyncBus`() = runTest {
        val storageDir = File(tempFolder.root, "store")
        val bundled = File(tempFolder.root, "bundled.json").apply {
            writeText("""{"codes":["METRIC01","METRIC02"]}""", Charsets.UTF_8)
        }
        val (client, _) = fakeOkHttp { throw AssertionError("No network expected") }
        val repo = RedeemCodeSyncRepository(
            storageDir = storageDir,
            okHttpClient = client,
            bundledCodesFileProvider = { bundled },
        )
        RedeemCodeSyncBus.initialize(repo)

        val acctHash = RedeemCodeSyncRepository.hashAccountUid("555666777")!!
        val acctMetric = parsePetitMetricLine(
            """@@PETIT:METRIC@@ {"task":"redeem_codes","phase":"redeem_account","account_hash":"$acctHash"}""",
        )!!
        val outcomeMetric = parsePetitMetricLine(
            """@@PETIT:METRIC@@ {"task":"redeem_codes","phase":"redeem_outcome","account_hash":"$acctHash","code":"METRIC01","outcome":"redeemed"}""",
        )!!

        LiveRunMetricsBus.recordMetric(acctMetric)
        LiveRunMetricsBus.recordMetric(outcomeMetric)

        val snap = RedeemCodeSyncBus.state.value
        assertEquals(acctHash, snap.activeAccountHash)
        assertTrue(acctHash in snap.knownAccountHashes)
        assertEquals(
            RedeemCodeOutcome.REDEEMED,
            snap.recordsFor(acctHash)["METRIC01"]?.outcomeOrNull(),
        )
        val inj = repo.resolveInjectionForRun(allowNetworkSync = false, selectedAccountHash = acctHash)
        assertEquals("METRIC01", inj.skipCodesCsv)

        // 默认设置仍为 "default" 且 default 桶为空时，次轮运行必须自动跟随已识别的 acct_* 桶跳过已兑码
        val autoFollowInj = repo.resolveInjectionForRun(
            allowNetworkSync = false,
            selectedAccountHash = RedeemCodeSyncRepository.DEFAULT_ACCOUNT_HASH,
        )
        assertEquals(acctHash, autoFollowInj.activeAccountHash)
        assertEquals("METRIC01", autoFollowInj.skipCodesCsv)

        // 若显式指定另一个未记录的 acct_* 桶，仍严格按该桶隔离（不串用 acctHash 的记录）
        val otherHash = requireNotNull(RedeemCodeSyncRepository.hashAccountUid("888999000"))
        val otherInj = repo.resolveInjectionForRun(allowNetworkSync = false, selectedAccountHash = otherHash)
        assertEquals(otherHash, otherInj.activeAccountHash)
        assertEquals("", otherInj.skipCodesCsv)

        // 若 default 桶本身已有记录，则 selectedAccountHash="default" 尊重 default 桶自身记录
        repo.recordCodeOutcome(RedeemCodeSyncRepository.DEFAULT_ACCOUNT_HASH, "METRIC02", RedeemCodeOutcome.INVALID)
        val defaultOwnInj = repo.resolveInjectionForRun(
            allowNetworkSync = false,
            selectedAccountHash = RedeemCodeSyncRepository.DEFAULT_ACCOUNT_HASH,
        )
        assertEquals(RedeemCodeSyncRepository.DEFAULT_ACCOUNT_HASH, defaultOwnInj.activeAccountHash)
        assertEquals("METRIC02", defaultOwnInj.skipCodesCsv)
    }
}
