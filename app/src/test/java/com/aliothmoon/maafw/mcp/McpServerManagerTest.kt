package com.aliothmoon.maafw.mcp

import android.content.SharedPreferences
import com.aliothmoon.maafw.capability.CapabilityContext
import com.aliothmoon.maafw.capability.CapabilityRegistry
import com.aliothmoon.maafw.capability.PermissionTier
import io.mockk.mockk
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withTimeout
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.BufferedInputStream
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.nio.charset.StandardCharsets
import java.util.concurrent.CopyOnWriteArrayList

/** [McpServerManager] 生命周期、FGS 拒绝降级与急停 JVM 单测。 */
class McpServerManagerTest {

    @Test
    fun degradesGracefullyWhenForegroundServiceDeniedAndStopsOnEmergencyStop() = runBlocking {
        val freePort = ServerSocket(0, 1, InetAddress.getByName("127.0.0.1")).use { it.localPort }
        val prefs = SimplePrefs()
        val store = McpSettingsStore(prefs)
        store.setPort(freePort)

        var startFgsCalls = 0
        var stopFgsCalls = 0
        val deniedBridge = object : McpForegroundBridge {
            override fun startForeground(): Boolean {
                startFgsCalls++
                return false
            }

            override fun stopForeground() {
                stopFgsCalls++
            }
        }

        val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
        val manager = McpServerManager(
            settingsStore = store,
            registry = CapabilityRegistry(emptyList(), emptyList()),
            capabilityContext = mockk<CapabilityContext>(relaxed = true),
            appScope = scope,
            appVersion = "1.0.0-test",
            foregroundBridge = deniedBridge,
            lanAddressProvider = { listOf("192.168.10.8") },
            logInfo = {},
            logWarn = { _, _ -> },
        )
        try {
            store.setEnabled(true)
            manager.syncNow()

            val runningState = manager.runtimeState.value
            assertTrue(runningState.running)
            assertEquals(freePort, runningState.port)
            assertTrue(runningState.fgsDegraded)
            assertFalse(runningState.fgsActive)
            assertEquals(1, startFgsCalls)
            assertEquals(listOf("192.168.10.8"), runningState.lanAddresses)

            // 急停必须同步关闭持久化 enabled 并停止监听端口与 FGS
            manager.emergencyStop()
            assertFalse(store.current().enabled)
            assertFalse(manager.runtimeState.value.running)
            assertFalse(manager.runtimeState.value.fgsDegraded)
            assertTrue(stopFgsCalls >= 1)
        } finally {
            manager.shutdown()
            scope.cancel()
        }
    }

    @Test
    fun setupImmediatelyStartsLanServerAndAuthenticatesDefaultTokenOnColdStart() = runBlocking {
        val freePort = ServerSocket(0, 1, InetAddress.getByName("0.0.0.0")).use { it.localPort }
        val debugToken = "1029384756abcdef".repeat(4)
        val wrongToken = "f".repeat(64)
        val lanIp = "192.168.10.42"

        // 仅预置随机测试端口，不写入 enabled / lan_opt_in / bind_host / bearer_token，模拟首次冷启路径
        val prefs = SimplePrefs().apply {
            edit().putInt("port", freePort).apply()
        }
        val store = McpSettingsStore(
            prefs = prefs,
            defaultEnabled = true,
            defaultBearerToken = debugToken,
            defaultLanOptIn = true,
        )
        assertTrue(store.current().enabled)
        assertEquals(debugToken, store.current().bearerToken)
        assertEquals("0.0.0.0", store.current().bindHost)
        assertTrue(store.current().lanOptIn)

        val logs = CopyOnWriteArrayList<String>()
        val bridge = object : McpForegroundBridge {
            override fun startForeground(): Boolean = true
            override fun stopForeground() = Unit
        }
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
        val manager = McpServerManager(
            settingsStore = store,
            registry = CapabilityRegistry(emptyList(), emptyList()),
            capabilityContext = mockk<CapabilityContext>(relaxed = true),
            appScope = scope,
            appVersion = "1.0.0-debug-test",
            foregroundBridge = bridge,
            lanAddressProvider = { listOf(lanIp) },
            logInfo = { logs.add(it) },
            logWarn = { msg, _ -> logs.add(msg) },
        )
        try {
            manager.setup()

            val runningState = withTimeout(5_000L) {
                manager.runtimeState.first { it.running }
            }
            assertTrue(runningState.running)
            assertEquals("0.0.0.0", runningState.bindHost)
            assertTrue(runningState.lanOptIn)
            assertEquals(freePort, runningState.port)

            // 局域网 Host + 正确默认开发密钥请求 /mcp/v1/health 应立即鉴权成功（200）
            assertEquals(200, sendHealthRequest(freePort, "$lanIp:$freePort", debugToken))

            // 回环 Host + 正确默认开发密钥同样应鉴权成功（200）
            assertEquals(200, sendHealthRequest(freePort, "127.0.0.1:$freePort", debugToken))

            // 局域网 Host + 错误令牌必须被 401 拒绝
            assertEquals(401, sendHealthRequest(freePort, "$lanIp:$freePort", wrongToken))

            // 非本机局域网 IP 的未知 Host 必须被 403 拒绝（Host 白名单仍生效）
            assertEquals(403, sendHealthRequest(freePort, "192.168.99.99:$freePort", debugToken))

            // 日志中严禁泄漏明文 Token，应包含掩码
            assertTrue(logs.none { it.contains(debugToken) })
            assertTrue(logs.any { it.contains(McpTokenCodec.maskToken(debugToken)) })
        } finally {
            manager.shutdown()
            scope.cancel()
        }
    }

    @Test
    fun setupImmediatelyExposesAllThreePermissionTiersOnDebugColdStartAndRespectsManualDisable() = runBlocking {
        val freePort = ServerSocket(0, 1, InetAddress.getByName("0.0.0.0")).use { it.localPort }
        val debugToken = "0f1e2d3c4b5a6978".repeat(4)
        val lanIp = "192.168.10.43"
        val allThreeTiers = setOf(
            PermissionTier.READ_ONLY,
            PermissionTier.CONFIG_WRITE,
            PermissionTier.VIRTUAL_DISPLAY_CONTROL,
        )

        val prefs = SimplePrefs().apply {
            edit().putInt("port", freePort).apply()
        }
        val store = McpSettingsStore(
            prefs = prefs,
            defaultEnabled = true,
            defaultBearerToken = debugToken,
            defaultLanOptIn = true,
            defaultAllowConfigWrite = true,
            defaultAllowVirtualDisplayControl = true,
        )
        assertEquals(allThreeTiers, store.allowedTiers())

        val bridge = object : McpForegroundBridge {
            override fun startForeground(): Boolean = true
            override fun stopForeground() = Unit
        }
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
        val manager = McpServerManager(
            settingsStore = store,
            registry = CapabilityRegistry(emptyList(), emptyList()),
            capabilityContext = mockk<CapabilityContext>(relaxed = true),
            appScope = scope,
            appVersion = "1.0.0-debug-test",
            foregroundBridge = bridge,
            lanAddressProvider = { listOf(lanIp) },
            logInfo = {},
            logWarn = { _, _ -> },
        )
        try {
            manager.setup()

            val runningState = withTimeout(5_000L) {
                manager.runtimeState.first { it.running }
            }
            assertEquals(allThreeTiers, runningState.allowedTiers)

            // 冷启后 /mcp/v1/health 应立即暴露全部三档权限
            val (statusAll, bodyAll) = sendHealthRequestFull(freePort, "$lanIp:$freePort", debugToken)
            assertEquals(200, statusAll)
            assertTrue(bodyAll.contains("READ_ONLY"))
            assertTrue(bodyAll.contains("CONFIG_WRITE"))
            assertTrue(bodyAll.contains("VIRTUAL_DISPLAY_CONTROL"))

            // 手动关闭两项高权限档后，运行态与 HTTP 健康端点立即热收敛，且重启保留关闭态
            manager.setAllowVirtualDisplayControl(false)
            manager.setAllowConfigWrite(false)
            assertEquals(setOf(PermissionTier.READ_ONLY), manager.runtimeState.value.allowedTiers)
            val (statusReadOnly, bodyReadOnly) = sendHealthRequestFull(freePort, "$lanIp:$freePort", debugToken)
            assertEquals(200, statusReadOnly)
            assertTrue(bodyReadOnly.contains("READ_ONLY"))
            assertFalse(bodyReadOnly.contains("CONFIG_WRITE"))
            assertFalse(bodyReadOnly.contains("VIRTUAL_DISPLAY_CONTROL"))

            val reloadedStore = McpSettingsStore(
                prefs = prefs,
                defaultEnabled = true,
                defaultBearerToken = debugToken,
                defaultLanOptIn = true,
                defaultAllowConfigWrite = true,
                defaultAllowVirtualDisplayControl = true,
            )
            assertEquals(setOf(PermissionTier.READ_ONLY), reloadedStore.allowedTiers())
        } finally {
            manager.shutdown()
            scope.cancel()
        }
    }

    private fun sendHealthRequest(port: Int, hostHeader: String, bearerToken: String): Int =
        sendHealthRequestFull(port, hostHeader, bearerToken).first

    private fun sendHealthRequestFull(port: Int, hostHeader: String, bearerToken: String): Pair<Int, String> {
        Socket("127.0.0.1", port).use { socket ->
            socket.soTimeout = 5_000
            val request = buildString {
                append("GET /mcp/v1/health HTTP/1.1\r\n")
                append("Host: $hostHeader\r\n")
                append("Authorization: Bearer $bearerToken\r\n")
                append("Connection: close\r\n")
                append("\r\n")
            }
            socket.getOutputStream().apply {
                write(request.toByteArray(StandardCharsets.ISO_8859_1))
                flush()
            }
            val raw = BufferedInputStream(socket.getInputStream()).readBytes()
            val response = String(raw, StandardCharsets.UTF_8)
            val statusLine = response.substringBefore("\r\n")
            val body = response.substringAfter("\r\n\r\n", "")
            return statusLine.split(' ')[1].toInt() to body
        }
    }

    private class SimplePrefs : SharedPreferences {
        private val map = linkedMapOf<String, Any?>()
        override fun getAll(): MutableMap<String, *> = map.toMutableMap()
        override fun getString(key: String?, defValue: String?): String? = (map[key] as? String) ?: defValue
        @Suppress("UNCHECKED_CAST")
        override fun getStringSet(key: String?, defValues: MutableSet<String>?): MutableSet<String>? =
            (map[key] as? Set<String>)?.toMutableSet() ?: defValues
        override fun getInt(key: String?, defValue: Int): Int = (map[key] as? Int) ?: defValue
        override fun getLong(key: String?, defValue: Long): Long = (map[key] as? Long) ?: defValue
        override fun getFloat(key: String?, defValue: Float): Float = (map[key] as? Float) ?: defValue
        override fun getBoolean(key: String?, defValue: Boolean): Boolean = (map[key] as? Boolean) ?: defValue
        override fun contains(key: String?): Boolean = map.containsKey(key)
        override fun edit(): SharedPreferences.Editor = object : SharedPreferences.Editor {
            private val pending = linkedMapOf<String, Any?>()
            override fun putString(key: String?, value: String?) = apply { if (key != null) pending[key] = value }
            override fun putStringSet(key: String?, values: MutableSet<String>?) = apply { if (key != null) pending[key] = values?.toSet() }
            override fun putInt(key: String?, value: Int) = apply { if (key != null) pending[key] = value }
            override fun putLong(key: String?, value: Long) = apply { if (key != null) pending[key] = value }
            override fun putFloat(key: String?, value: Float) = apply { if (key != null) pending[key] = value }
            override fun putBoolean(key: String?, value: Boolean) = apply { if (key != null) pending[key] = value }
            override fun remove(key: String?) = apply { if (key != null) pending.remove(key) }
            override fun clear() = apply { pending.clear() }
            override fun commit(): Boolean { apply(); return true }
            override fun apply() { map.putAll(pending) }
        }
        override fun registerOnSharedPreferenceChangeListener(listener: SharedPreferences.OnSharedPreferenceChangeListener?) = Unit
        override fun unregisterOnSharedPreferenceChangeListener(listener: SharedPreferences.OnSharedPreferenceChangeListener?) = Unit
    }
}
