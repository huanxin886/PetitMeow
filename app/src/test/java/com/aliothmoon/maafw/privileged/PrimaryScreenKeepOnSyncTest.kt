package com.aliothmoon.maafw.privileged

import com.aliothmoon.maafw.RemoteService
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.flow.MutableStateFlow
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class PrimaryScreenKeepOnSyncTest {

    @Test
    fun `cold connect with screen saver off skips redundant ipc`() {
        val showing = MutableStateFlow(false)
        val sent = mutableListOf<Boolean>()
        val port = FakePrivilegedServicePort(service = FakePrivilegedService())
        port.emit(PrivilegedServiceState.Disconnected)
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.Unconfined)
        try {
            PrimaryScreenKeepOnSync(showing, port, scope, Dispatchers.Unconfined) { _, enabled ->
                sent += enabled
            }.start()
            port.emit(PrivilegedServiceState.Connected)
            assertTrue(sent.isEmpty())
        } finally {
            scope.cancel()
        }
    }

    @Test
    fun `screen saver toggle syncs and deduplicates`() {
        val showing = MutableStateFlow(false)
        val sent = mutableListOf<Boolean>()
        val port = FakePrivilegedServicePort(service = FakePrivilegedService())
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.Unconfined)
        try {
            PrimaryScreenKeepOnSync(showing, port, scope, Dispatchers.Unconfined) { _, enabled ->
                sent += enabled
            }.start()
            assertTrue(sent.isEmpty())

            showing.value = true
            showing.value = true
            showing.value = false
            showing.value = false

            assertEquals(listOf(true, false), sent)
        } finally {
            scope.cancel()
        }
    }

    @Test
    fun `activity and screen savers are or-combined and deduplicated`() {
        val showing = MutableStateFlow(false)
        val pureBlack = MutableStateFlow(false)
        val sent = mutableListOf<Boolean>()
        val port = FakePrivilegedServicePort(service = FakePrivilegedService())
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.Unconfined)
        try {
            val sync = PrimaryScreenKeepOnSync(
                screenSaverShowing = showing,
                servicePort = port,
                scope = scope,
                dispatcher = Dispatchers.Unconfined,
                pureBlackScreensaverShowing = pureBlack,
            ) { _, enabled ->
                sent += enabled
            }
            sync.start()

            sync.setActivityKeepOn(true)
            showing.value = true
            pureBlack.value = true
            sync.setActivityKeepOn(false)
            showing.value = false
            assertEquals(listOf(true), sent)

            pureBlack.value = false
            assertEquals(listOf(true, false), sent)
        } finally {
            scope.cancel()
        }
    }

    @Test
    fun `reconnect while screen saver active resyncs to new service`() {
        val showing = MutableStateFlow(true)
        val service1 = FakePrivilegedService()
        val service2 = FakePrivilegedService()
        val sent = mutableListOf<Pair<RemoteService, Boolean>>()
        val port = FakePrivilegedServicePort(service = service1)
        port.emit(PrivilegedServiceState.Disconnected)
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.Unconfined)
        try {
            PrimaryScreenKeepOnSync(showing, port, scope, Dispatchers.Unconfined) { svc, enabled ->
                sent += svc to enabled
            }.start()
            port.emit(PrivilegedServiceState.Connected)
            port.emit(PrivilegedServiceState.Died)
            port.service = service2
            port.emit(PrivilegedServiceState.Connected)

            assertEquals(listOf(service1 to true, service2 to true), sent)
        } finally {
            scope.cancel()
        }
    }

    @Test
    fun `remote error clears cache and retries on next connect`() {
        val showing = MutableStateFlow(true)
        val failing = FakePrivilegedService()
        val healthy = FakePrivilegedService()
        val sent2 = mutableListOf<Boolean>()
        val port = FakePrivilegedServicePort(service = failing)
        port.emit(PrivilegedServiceState.Disconnected)
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.Unconfined)
        try {
            PrimaryScreenKeepOnSync(showing, port, scope, Dispatchers.Unconfined) { svc, enabled ->
                if (svc === failing) throw RuntimeException("binder dead")
                sent2 += enabled
            }.start()
            port.emit(PrivilegedServiceState.Connected)
            port.emit(PrivilegedServiceState.Died)
            port.service = healthy
            port.emit(PrivilegedServiceState.Connected)

            assertEquals(listOf(true), sent2)
        } finally {
            scope.cancel()
        }
    }

    @Test
    fun `default sender invokes RemoteService setPrimaryScreenKeepOn AIDL`() {
        val showing = MutableStateFlow(false)
        val service = FakePrivilegedService()
        val port = FakePrivilegedServicePort(service = service)
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.Unconfined)
        try {
            PrimaryScreenKeepOnSync(showing, port, scope, Dispatchers.Unconfined).start()
            showing.value = true
            showing.value = false
            assertEquals(listOf(true, false), service.primaryScreenKeepOnCalls)
        } finally {
            scope.cancel()
        }
    }
}
