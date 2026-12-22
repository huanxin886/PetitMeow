package com.aliothmoon.maafw.notification.remote

import com.aliothmoon.maafw.ai.SecretCipher
import com.aliothmoon.maafw.notification.qqbot.QqBotSecretStore
import com.aliothmoon.maafw.notification.qqbot.QqBotWebSocketConnector
import com.aliothmoon.maafw.notification.qqbot.QqBotWebSocketListener
import com.aliothmoon.maafw.notification.qqbot.QqBotWebSocketSession
import com.aliothmoon.maafw.notification.remote.wechat.WeChatSecretStore
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import kotlinx.coroutines.withContext
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class ReconnectingCommandListenerRunnerTest {

    private data class DummySettings(val enabled: Boolean, val token: String)

    @Test
    fun exponentialBackoffCapsAt30sAndResetsOnSuccess() = runTest {
        val settingsFlow = MutableStateFlow(DummySettings(enabled = true, token = "t1"))
        val attemptTimes = mutableListOf<Long>()
        val stepIndex = AtomicInteger(0)

        val runner = ReconnectingCommandListenerRunner(
            tag = "TestRunner",
            settingsFlow = settingsFlow,
            appScope = backgroundScope,
            extractConfig = { s -> if (s.enabled) s.token else null },
            runStep = {
                attemptTimes.add(testScheduler.currentTime)
                when (stepIndex.getAndIncrement()) {
                    0, 1, 2, 3, 4 -> ListenerStepOutcome.RETRY_WITH_BACKOFF // 2s, 4s, 8s, 16s, 30s
                    5 -> ListenerStepOutcome.RESET_AND_DELAY // resets to 2s and delays 2s
                    else -> {
                        delay(60_000L)
                        ListenerStepOutcome.CONTINUE_IMMEDIATELY
                    }
                }
            },
        )

        runner.startWatching()
        runCurrent()
        // 触发前 6 次步骤后的全部退避延迟：2000 + 4000 + 8000 + 16000 + 30000 + 2000 = 62000ms
        advanceTimeBy(63_000L)
        runCurrent()
        runner.stop()

        assertEquals(listOf(0L, 2_000L, 6_000L, 14_000L, 30_000L, 60_000L, 62_000L), attemptTimes)
    }

    @Test
    fun cancellationRunsNonCancellableCleanupAndNeverSwallowsCancellationException() = runTest {
        val settingsFlow = MutableStateFlow(DummySettings(enabled = true, token = "t1"))
        val enteredStep = CompletableDeferred<Unit>()
        val cleanupCompleted = AtomicBoolean(false)
        val forceClosed = AtomicBoolean(false)
        val loopRuns = AtomicInteger(0)

        val runner = ReconnectingCommandListenerRunner(
            tag = "CancelRunner",
            settingsFlow = settingsFlow,
            appScope = backgroundScope,
            extractConfig = { s -> if (s.enabled) s.token else null },
            onForceClose = { forceClosed.set(true) },
            onCleanup = {
                // 若非 NonCancellable，此处挂起会立刻抛 CancellationException 而无法置位
                delay(50L)
                cleanupCompleted.set(true)
            },
            runStep = {
                loopRuns.incrementAndGet()
                enteredStep.complete(Unit)
                delay(60_000L)
                ListenerStepOutcome.CONTINUE_IMMEDIATELY
            },
        )

        runner.startWatching()
        runCurrent()
        assertTrue(enteredStep.isCompleted)

        // 配置关闭后立即取消并执行 NonCancellable 清理
        settingsFlow.value = DummySettings(enabled = false, token = "")
        runCurrent()
        advanceTimeBy(100L)
        runCurrent()

        assertTrue(cleanupCompleted.get())
        assertTrue(forceClosed.get())
        assertFalse(runner.running.value)
        assertEquals(1, loopRuns.get())
        runner.stop()
    }

    @Test
    fun explicitCancellationExceptionInsideStepTerminatesLoopImmediately() = runTest {
        val settingsFlow = MutableStateFlow(DummySettings(enabled = true, token = "t1"))
        val attempts = AtomicInteger(0)
        val cleanupRan = AtomicBoolean(false)

        val runner = ReconnectingCommandListenerRunner(
            tag = "RethrowRunner",
            settingsFlow = settingsFlow,
            appScope = backgroundScope,
            extractConfig = { s -> if (s.enabled) s.token else null },
            onCleanup = { cleanupRan.set(true) },
            runStep = {
                attempts.incrementAndGet()
                throw CancellationException("simulated cancel")
            },
        )

        runner.startWatching()
        runCurrent()
        advanceTimeBy(10_000L)
        runCurrent()

        assertEquals("CancellationException must not trigger retry loop", 1, attempts.get())
        assertTrue(cleanupRan.get())
        assertFalse(runner.running.value)
        runner.stop()
    }

    @Test
    fun awaitWebSocketSessionCancelsSessionSupervisorJobWhenConnectThrows() = runTest {
        val settingsFlow = MutableStateFlow(DummySettings(enabled = false, token = ""))
        val runner = ReconnectingCommandListenerRunner(
            tag = "WsLeakTestRunner",
            settingsFlow = settingsFlow,
            appScope = backgroundScope,
            extractConfig = { null },
            runStep = { ListenerStepOutcome.CONTINUE_IMMEDIATELY },
        )
        val failingConnector = object : QqBotWebSocketConnector {
            override fun connect(url: String, listener: QqBotWebSocketListener): QqBotWebSocketSession {
                throw IllegalStateException("simulated connect failure")
            }
        }
        val activeRef = AtomicReference<QqBotWebSocketSession?>(null)
        val parentJob = Job()

        val result = withContext(parentJob) {
            runCatching {
                runner.awaitWebSocketSession(
                    wsConnector = failingConnector,
                    wsUrl = "wss://example.invalid/ws",
                    activeSessionRef = activeRef,
                ) { _, _, _ -> }
            }
        }

        assertTrue(result.isFailure)
        assertNull(activeRef.get())
        assertFalse(runner.running.value)
        val activeChildren = parentJob.children.filter { it.isActive }.toList()
        assertTrue("Expected zero active child jobs under parentJob after connect() failure", activeChildren.isEmpty())
        parentJob.cancel()
    }

    @Test
    fun notificationSecretStorePreservesQqBot16HexAndWeChat12HexContracts() {
        val passCipher = object : SecretCipher {
            override fun encrypt(plaintext: String): String = "v1:sealed:$plaintext"
            override fun decrypt(sealed: String): String = sealed.removePrefix("v1:sealed:")
        }

        val qqKv = InMemoryKeyValueStore()
        val qqStore = QqBotSecretStore(qqKv, passCipher)
        qqStore.setAppSecret("qq-secret-abc")
        assertEquals("v1:sealed:qq-secret-abc", qqKv.getString("qqbot_app_secret_sealed"))
        assertEquals(16, qqKv.getString("qqbot_app_secret_fp")!!.length)
        assertEquals(16, qqStore.secretFingerprint().length)

        val wxKv = InMemoryKeyValueStore()
        val wxStore = WeChatSecretStore(wxKv, passCipher)
        wxStore.setBotToken("wx-token-xyz")
        assertEquals("v1:sealed:wx-token-xyz", wxKv.getString("wechat_bot_token_sealed"))
        assertEquals(12, wxKv.getString("wechat_bot_token_fp")!!.length)
        assertEquals(12, wxStore.tokenFingerprintFlow.value.length)
        assertFalse(wxStore.toString().contains("wx-token-xyz"))
    }
}
