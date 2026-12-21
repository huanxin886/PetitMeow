package com.aliothmoon.maafw.stats

import kotlinx.coroutines.async
import kotlinx.coroutines.delay
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class HarvestSnapshotCoordinatorTest {

    @Test
    fun commitCursorDeduplicatesStaleAndDetectsGaps() {
        val coord = HarvestSnapshotCoordinator()
        fun evt(rev: Long, sessionId: String = "s1") = HarvestSessionCommitEvent(
            runId = "run-1",
            dayKey = "2026-12-21",
            sessionId = sessionId,
            revision = rev,
            scene = "fish",
            reason = "catch",
            status = FishingSessionRecord.STATUS_RUNNING,
            catches = rev.toInt(),
            occurredAtMs = 1000L * rev,
        )

        assertEquals(CommitAcceptResult.ACCEPTED, coord.acceptCommit(evt(1)))
        assertEquals(CommitAcceptResult.ACCEPTED, coord.acceptCommit(evt(2)))
        assertEquals(CommitAcceptResult.STALE_IGNORED, coord.acceptCommit(evt(2)))
        assertEquals(CommitAcceptResult.STALE_IGNORED, coord.acceptCommit(evt(1)))
        assertEquals(CommitAcceptResult.GAP_DETECTED, coord.acceptCommit(evt(5)))
        assertEquals(CommitAcceptResult.ACCEPTED, coord.acceptCommit(evt(6)))
    }

    @Test
    fun staleFetchResponseAndTimeoutAreDropped() = runBlocking {
        val coord = HarvestSnapshotCoordinator(readTimeoutMs = 80L)

        val slowDeferred = async {
            coord.fetchWithGuard(timeoutMs = 500L) {
                delay(120L)
                "stale-payload"
            }
        }
        delay(20L)
        val fastResult = coord.fetchWithGuard(timeoutMs = 500L) {
            "fresh-payload"
        }
        assertEquals("fresh-payload", fastResult)
        assertNull("Older generation response must be dropped", slowDeferred.await())

        val timedOut = coord.fetchWithGuard(timeoutMs = 30L) {
            delay(150L)
            "too-late"
        }
        assertNull("Timed out read must return null", timedOut)
    }

    @Test
    fun stopSettlementRunsThreeAttemptsAndCancelsOnRestart() = runBlocking {
        val coord = HarvestSnapshotCoordinator(stopSettlementDelaysMs = listOf(0L, 25L, 60L))
        val attempts = mutableListOf<Int>()
        val job = coord.scheduleStopSettlement(this) { idx ->
            attempts.add(idx)
        }
        job.join()
        assertEquals(listOf(0, 1, 2), attempts)

        val cancelledAttempts = mutableListOf<Int>()
        val job2 = coord.scheduleStopSettlement(this) { idx ->
            cancelledAttempts.add(idx)
        }
        delay(10L)
        coord.cancelStopSettlement()
        job2.join()
        assertTrue(cancelledAttempts.size < 3)
        assertFalse(job2.isActive)
    }

    @Test
    fun selectRunSessionPrefersMatchingRunIdInAppendOrder() {
        val s1 = HarvestSessionRecord("s1", "2026-12-20", "shore", 100L, 200L, runId = "run-A")
        val s2 = HarvestSessionRecord("s1__d2026-12-21", "2026-12-21", "shore", 300L, 400L, runId = "run-A")
        val s3 = HarvestSessionRecord("s2", "2026-12-21", "shore", 500L, 600L, runId = "run-B")

        val chosen = HarvestSnapshotCoordinator.selectHarvestRunSession(listOf(s1, s2, s3), "run-A")
        assertNotNull(chosen)
        assertEquals("s1__d2026-12-21", chosen!!.sessionId)
        assertNull(HarvestSnapshotCoordinator.selectHarvestRunSession(listOf(s1, s2, s3), "run-missing"))
    }

    @Test
    fun fishProfitEstimatorAttributesSoupNetGainPerSpecies() {
        val estimator = FishProfitEstimator.fromJson(
            """
            {
              "datasetVersion": "test",
              "items": [
                {"name": "鲫鱼", "rarity": "normal", "prices": [100, 200, 300], "canSoup": true},
                {"name": "鲤鱼", "rarity": "normal", "prices": [50, 100, 150], "canSoup": true}
              ]
            }
            """.trimIndent(),
        )
        // 3 条鱼 -> 1 锅（2 条高价鱼：2 条鲫鱼入锅，1 条鲤鱼落单直卖）
        val estimate = estimator.estimateCounts(
            fishCounts = mapOf("鲫鱼" to 2, "鲤鱼" to 1),
            options = FishProfitOptions(
                starWeights = StarWeights.CONSERVATIVE, // 1★: 鲫鱼=100, 鲤鱼=50
                soupTier = SoupProficiencyTier.PERFECT, // 1.2x -> +20%
            ),
        )
        assertEquals(1, estimate.soupPotCount)
        assertEquals(40L, estimate.soupBonusCoins)
        assertEquals(40L, estimate.soupNetGainBySpecies["鲫鱼"])
        assertNull(estimate.soupNetGainBySpecies["鲤鱼"])
    }
}
