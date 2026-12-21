package com.aliothmoon.maafw.mcp

import android.content.SharedPreferences
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.capability.PermissionTier
import com.aliothmoon.maafw.security.CredentialCipher
import com.aliothmoon.maafw.security.CredentialCipherBackend
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** [McpSettingsStore] 与 [McpTokenCodec] 纯 JVM 单元测试（内存 SharedPreferences，无 Robolectric）。 */
class McpSettingsStoreTest {

    @Test
    fun initializesSafeDefaultsAndGenerates256BitLowerHexToken() {
        val prefs = InMemorySharedPreferences()
        val store = McpSettingsStore(prefs)
        val initial = store.current()

        assertFalse(initial.enabled)
        assertEquals("127.0.0.1", initial.bindHost)
        assertEquals(18421, initial.port)
        assertFalse(initial.lanOptIn)
        assertFalse(initial.allowConfigWrite)
        assertFalse(initial.allowVirtualDisplayControl)
        assertEquals(setOf(PermissionTier.READ_ONLY), store.allowedTiers())
        assertTrue(McpTokenCodec.isValidToken(initial.bearerToken))
        assertFalse(initial.toString().contains(initial.bearerToken))
        assertTrue(initial.toString().contains(McpTokenCodec.maskToken(initial.bearerToken)))

        // 二次加载应复用同一持久化令牌
        val reloaded = McpSettingsStore(prefs).current()
        assertEquals(initial.bearerToken, reloaded.bearerToken)
    }

    @Test
    fun enforcesPortRangeAndLanBindHostRules() {
        val store = McpSettingsStore(InMemorySharedPreferences())

        val tooLow = runCatching { store.setPort(1023) }
        assertTrue(tooLow.isFailure)
        val tooHigh = runCatching { store.setPort(65536) }
        assertTrue(tooHigh.isFailure)

        assertEquals(19000, store.setPort(19000).port)

        // lanOptIn=false 时拒绝绑定 0.0.0.0
        assertTrue(runCatching { store.setBindHost("0.0.0.0") }.isFailure)
        assertEquals("127.0.0.1", store.current().bindHost)

        // 开启 LAN opt-in 自动切到 0.0.0.0，关闭后强制回退 127.0.0.1
        assertEquals("0.0.0.0", store.setLanOptIn(true).bindHost)
        assertEquals("127.0.0.1", store.setBindHost("127.0.0.1").bindHost)
        assertEquals("0.0.0.0", store.setBindHost("0.0.0.0").bindHost)
        assertEquals("127.0.0.1", store.setLanOptIn(false).bindHost)
    }

    @Test
    fun rotatesTokenMasksDisplayAndTracksPermissionTiers() {
        val store = McpSettingsStore(InMemorySharedPreferences())
        val first = store.current().bearerToken
        val second = store.rotateToken().bearerToken

        assertNotEquals(first, second)
        assertTrue(McpTokenCodec.isValidToken(second))
        assertEquals("${second.take(4)}...${second.takeLast(4)}", McpTokenCodec.maskToken(second))
        assertTrue(McpTokenCodec.constantTimeEquals(second, second))
        assertFalse(McpTokenCodec.constantTimeEquals(second, first))
        assertFalse(McpTokenCodec.constantTimeEquals(second, second.uppercase()))
        assertFalse(McpTokenCodec.constantTimeEquals(second, "short"))

        store.setAllowConfigWrite(true)
        assertEquals(
            setOf(PermissionTier.READ_ONLY, PermissionTier.CONFIG_WRITE),
            store.allowedTiers(),
        )
        store.setAllowVirtualDisplayControl(true)
        assertEquals(
            setOf(
                PermissionTier.READ_ONLY,
                PermissionTier.CONFIG_WRITE,
                PermissionTier.VIRTUAL_DISPLAY_CONTROL,
            ),
            store.allowedTiers(),
        )
    }

    @Test
    fun templatesNeverEmbedLiteralToken() {
        val adbJson = McpConfigTemplates.buildAdbProxyJson(18421)
        val lanJson = McpConfigTemplates.buildLanProxyJson("192.168.1.5", 18421)
        assertTrue(adbJson.contains("scripts/mcp/petitmeow_mcp_proxy.py"))
        assertTrue(adbJson.contains("--adb-forward"))
        assertTrue(adbJson.contains("PETITMEOW_MCP_TOKEN"))
        assertTrue(lanJson.contains("http://192.168.1.5:18421/mcp"))
        assertEquals("adb forward tcp:18421 tcp:18421", McpConfigTemplates.buildAdbForwardCommand(18421))
    }

    @Test
    fun coldStartWithDebugDefaultsEnablesLanAndUsesProvidedToken() {
        val prefs = InMemorySharedPreferences()
        val debugToken = "0123456789abcdef".repeat(4)

        val store = McpSettingsStore(
            prefs = prefs,
            defaultEnabled = true,
            defaultBearerToken = debugToken,
            defaultLanOptIn = true,
        )
        val initial = store.current()

        assertTrue(initial.enabled)
        assertEquals(debugToken, initial.bearerToken)
        assertEquals("0.0.0.0", initial.bindHost)
        assertTrue(initial.lanOptIn)
        assertEquals(18421, initial.port)
        assertFalse(initial.allowConfigWrite)
        assertFalse(initial.allowVirtualDisplayControl)
        assertTrue(prefs.contains("enabled"))
        assertTrue(prefs.getBoolean("enabled", false))
        assertTrue(prefs.contains("lan_opt_in"))
        assertTrue(prefs.getBoolean("lan_opt_in", false))
        assertEquals("0.0.0.0", prefs.getString("bind_host", null))
        val persistedToken = checkNotNull(prefs.getString("bearer_token", null))
        assertTrue(persistedToken.startsWith("enc:v1:"))
        assertFalse(persistedToken.contains(debugToken))
        assertEquals(debugToken, McpSettingsStore(prefs = prefs).current().bearerToken)
        assertFalse(initial.toString().contains(debugToken))
        assertTrue(initial.toString().contains(McpTokenCodec.maskToken(debugToken)))
    }

    @Test
    fun manualDisableLanPersistsAcrossRestartEvenWhenDefaultLanOptInIsTrue() {
        val prefs = InMemorySharedPreferences()
        val debugToken = "2468ace013579bdf".repeat(4)

        val firstStore = McpSettingsStore(
            prefs = prefs,
            defaultEnabled = true,
            defaultBearerToken = debugToken,
            defaultLanOptIn = true,
        )
        assertTrue(firstStore.current().lanOptIn)
        assertEquals("0.0.0.0", firstStore.current().bindHost)

        firstStore.setLanOptIn(false)
        assertFalse(firstStore.current().lanOptIn)
        assertEquals("127.0.0.1", firstStore.current().bindHost)

        val reloadedStore = McpSettingsStore(
            prefs = prefs,
            defaultEnabled = true,
            defaultBearerToken = debugToken,
            defaultLanOptIn = true,
        )
        assertTrue(reloadedStore.current().enabled)
        assertFalse(reloadedStore.current().lanOptIn)
        assertEquals("127.0.0.1", reloadedStore.current().bindHost)
        assertEquals(debugToken, reloadedStore.current().bearerToken)
    }

    @Test
    fun manualDisablePersistsAcrossRestartEvenWhenDefaultEnabledIsTrue() {
        val prefs = InMemorySharedPreferences()
        val debugToken = "fedcba9876543210".repeat(4)

        val firstStore = McpSettingsStore(
            prefs = prefs,
            defaultEnabled = true,
            defaultBearerToken = debugToken,
            defaultLanOptIn = true,
        )
        assertTrue(firstStore.current().enabled)
        firstStore.setEnabled(false)

        val reloadedStore = McpSettingsStore(
            prefs = prefs,
            defaultEnabled = true,
            defaultBearerToken = debugToken,
            defaultLanOptIn = true,
        )
        assertFalse(reloadedStore.current().enabled)
        assertEquals(debugToken, reloadedStore.current().bearerToken)
        assertEquals("0.0.0.0", reloadedStore.current().bindHost)
        assertTrue(reloadedStore.current().lanOptIn)
    }

    @Test
    fun manualRotateTokenPersistsAcrossRestartWithoutRevertingToDefaultToken() {
        val prefs = InMemorySharedPreferences()
        val debugToken = "a1b2c3d4e5f60718".repeat(4)

        val firstStore = McpSettingsStore(
            prefs = prefs,
            defaultEnabled = true,
            defaultBearerToken = debugToken,
            defaultLanOptIn = true,
        )
        assertEquals(debugToken, firstStore.current().bearerToken)

        val rotatedToken = firstStore.rotateToken().bearerToken
        assertNotEquals(debugToken, rotatedToken)
        assertTrue(McpTokenCodec.isValidToken(rotatedToken))

        val reloadedStore = McpSettingsStore(
            prefs = prefs,
            defaultEnabled = true,
            defaultBearerToken = debugToken,
            defaultLanOptIn = true,
        )
        assertEquals(rotatedToken, reloadedStore.current().bearerToken)
        assertNotEquals(debugToken, reloadedStore.current().bearerToken)
    }

    @Test
    fun releaseDefaultsAndInvalidDefaultTokensFallBackToDisabledLoopbackAndRandomToken() {
        val releaseStore = McpSettingsStore(
            prefs = InMemorySharedPreferences(),
            defaultEnabled = false,
            defaultBearerToken = null,
            defaultLanOptIn = false,
        )
        val releaseState = releaseStore.current()
        assertFalse(releaseState.enabled)
        assertEquals("127.0.0.1", releaseState.bindHost)
        assertFalse(releaseState.lanOptIn)
        assertTrue(McpTokenCodec.isValidToken(releaseState.bearerToken))

        val invalidTokens = listOf(
            "",
            "too-short",
            "A".repeat(64),
            "g".repeat(64),
            "0123456789abcdef".repeat(3) + "0123456789abcde!",
        )
        for (invalid in invalidTokens) {
            val store = McpSettingsStore(
                prefs = InMemorySharedPreferences(),
                defaultEnabled = false,
                defaultBearerToken = invalid,
                defaultLanOptIn = false,
            )
            val state = store.current()
            assertFalse(state.enabled)
            assertEquals("127.0.0.1", state.bindHost)
            assertFalse(state.lanOptIn)
            assertNotEquals(invalid, state.bearerToken)
            assertTrue(McpTokenCodec.isValidToken(state.bearerToken))
        }

        // 即使 defaultEnabled=true 且 defaultLanOptIn=true，传入非法默认令牌仍须回退随机合法 64 位小写 hex
        val debugInvalidTokenStore = McpSettingsStore(
            prefs = InMemorySharedPreferences(),
            defaultEnabled = true,
            defaultBearerToken = "INVALID_TOKEN",
            defaultLanOptIn = true,
        )
        val debugInvalidState = debugInvalidTokenStore.current()
        assertTrue(debugInvalidState.enabled)
        assertEquals("0.0.0.0", debugInvalidState.bindHost)
        assertTrue(debugInvalidState.lanOptIn)
        assertTrue(McpTokenCodec.isValidToken(debugInvalidState.bearerToken))
        assertNotEquals(releaseState.bearerToken, debugInvalidState.bearerToken)
    }

    @Test
    fun coldStartWithDebugDefaultsEnablesAllPermissionTiers() {
        val prefs = InMemorySharedPreferences()
        val debugToken = "0123456789abcdef".repeat(4)

        val store = McpSettingsStore(
            prefs = prefs,
            defaultEnabled = true,
            defaultBearerToken = debugToken,
            defaultLanOptIn = true,
            defaultAllowConfigWrite = true,
            defaultAllowVirtualDisplayControl = true,
        )
        val initial = store.current()

        assertTrue(initial.enabled)
        assertTrue(initial.lanOptIn)
        assertEquals("0.0.0.0", initial.bindHost)
        assertEquals(debugToken, initial.bearerToken)
        assertTrue(initial.allowConfigWrite)
        assertTrue(initial.allowVirtualDisplayControl)
        assertEquals(
            setOf(
                PermissionTier.READ_ONLY,
                PermissionTier.CONFIG_WRITE,
                PermissionTier.VIRTUAL_DISPLAY_CONTROL,
            ),
            store.allowedTiers(),
        )
        assertTrue(prefs.contains("allow_config_write"))
        assertTrue(prefs.getBoolean("allow_config_write", false))
        assertTrue(prefs.contains("allow_virtual_display_control"))
        assertTrue(prefs.getBoolean("allow_virtual_display_control", false))
    }

    @Test
    fun manualDisablePermissionTiersPersistsAcrossRestartEvenWhenDefaultsAreTrue() {
        val prefs = InMemorySharedPreferences()
        val debugToken = "13579bdf2468ace0".repeat(4)

        val firstStore = McpSettingsStore(
            prefs = prefs,
            defaultEnabled = true,
            defaultBearerToken = debugToken,
            defaultLanOptIn = true,
            defaultAllowConfigWrite = true,
            defaultAllowVirtualDisplayControl = true,
        )
        assertEquals(PermissionTier.entries.toSet(), firstStore.allowedTiers())

        // 单独关闭虚拟屏控制档后重启：仅保留只读 + 配置写入
        firstStore.setAllowVirtualDisplayControl(false)
        val afterFirstRestart = McpSettingsStore(
            prefs = prefs,
            defaultEnabled = true,
            defaultBearerToken = debugToken,
            defaultLanOptIn = true,
            defaultAllowConfigWrite = true,
            defaultAllowVirtualDisplayControl = true,
        )
        assertTrue(afterFirstRestart.current().allowConfigWrite)
        assertFalse(afterFirstRestart.current().allowVirtualDisplayControl)
        assertEquals(
            setOf(PermissionTier.READ_ONLY, PermissionTier.CONFIG_WRITE),
            afterFirstRestart.allowedTiers(),
        )

        // 继续关闭配置写入档后重启：严格收敛回只读档，不被 Debug 默认值覆写
        afterFirstRestart.setAllowConfigWrite(false)
        val afterSecondRestart = McpSettingsStore(
            prefs = prefs,
            defaultEnabled = true,
            defaultBearerToken = debugToken,
            defaultLanOptIn = true,
            defaultAllowConfigWrite = true,
            defaultAllowVirtualDisplayControl = true,
        )
        assertFalse(afterSecondRestart.current().allowConfigWrite)
        assertFalse(afterSecondRestart.current().allowVirtualDisplayControl)
        assertEquals(setOf(PermissionTier.READ_ONLY), afterSecondRestart.allowedTiers())
    }

    @Test
    fun resolveMcpBuildDefaultsDoubleGatesReleaseAndMatchesDebugBuildConfig() {
        val debugToken = "abcdef0123456789".repeat(4)

        // Release 双重门禁：isDebug=false 时即使上游误传全 true + 合法密钥，仍强制全关并置空密钥
        val releaseDefaults = resolveMcpBuildDefaults(
            isDebug = false,
            autoEnable = true,
            defaultLanOptIn = true,
            defaultAllowConfigWrite = true,
            defaultAllowVirtualDisplayControl = true,
            defaultToken = debugToken,
        )
        assertFalse(releaseDefaults.enabled)
        assertFalse(releaseDefaults.lanOptIn)
        assertFalse(releaseDefaults.allowConfigWrite)
        assertFalse(releaseDefaults.allowVirtualDisplayControl)
        assertNull(releaseDefaults.bearerToken)

        val releaseStore = McpSettingsStore(
            prefs = InMemorySharedPreferences(),
            defaultEnabled = releaseDefaults.enabled,
            defaultBearerToken = releaseDefaults.bearerToken,
            defaultLanOptIn = releaseDefaults.lanOptIn,
            defaultAllowConfigWrite = releaseDefaults.allowConfigWrite,
            defaultAllowVirtualDisplayControl = releaseDefaults.allowVirtualDisplayControl,
        )
        val releaseState = releaseStore.current()
        assertFalse(releaseState.enabled)
        assertFalse(releaseState.lanOptIn)
        assertEquals("127.0.0.1", releaseState.bindHost)
        assertFalse(releaseState.allowConfigWrite)
        assertFalse(releaseState.allowVirtualDisplayControl)
        assertEquals(setOf(PermissionTier.READ_ONLY), releaseStore.allowedTiers())
        assertNotEquals(debugToken, releaseState.bearerToken)
        assertTrue(McpTokenCodec.isValidToken(releaseState.bearerToken))

        // Debug 变体放行全部控制档与合法密钥，且 toString 严禁回显明文
        val debugDefaults = resolveMcpBuildDefaults(
            isDebug = true,
            autoEnable = true,
            defaultLanOptIn = true,
            defaultAllowConfigWrite = true,
            defaultAllowVirtualDisplayControl = true,
            defaultToken = debugToken,
        )
        assertTrue(debugDefaults.enabled)
        assertTrue(debugDefaults.lanOptIn)
        assertTrue(debugDefaults.allowConfigWrite)
        assertTrue(debugDefaults.allowVirtualDisplayControl)
        assertEquals(debugToken, debugDefaults.bearerToken)
        assertFalse(debugDefaults.toString().contains(debugToken))
        assertTrue(debugDefaults.toString().contains(McpTokenCodec.maskToken(debugToken)))

        // Debug 单测构建自身 BuildConfig 必须全开 4 个开发期默认开关
        assertTrue(BuildConfig.DEBUG)
        assertTrue(BuildConfig.MCP_DEBUG_AUTO_ENABLE)
        assertTrue(BuildConfig.MCP_DEBUG_DEFAULT_LAN_OPT_IN)
        assertTrue(BuildConfig.MCP_DEBUG_DEFAULT_ALLOW_CONFIG_WRITE)
        assertTrue(BuildConfig.MCP_DEBUG_DEFAULT_ALLOW_VD_CONTROL)
    }

    @Test
    fun preservesEncryptedTokenCiphertextWhenDecryptionFailsWithoutCrashingOrSilentRotation() {
        val prefs = InMemorySharedPreferences()
        val workingCipher = CredentialCipher.inMemoryForTest()
        val originalStore = McpSettingsStore(prefs = prefs, cipher = workingCipher)
        val originalToken = originalStore.current().bearerToken
        val originalCiphertext = prefs.getString("bearer_token", null)
        assertTrue(workingCipher.isEncrypted(originalCiphertext))

        // 模拟 Keystore 临时不可用导致密文解密失败：构造不得崩溃，且绝不静默轮换覆写磁盘原密文
        val failingDecryptCipher = CredentialCipher(
            object : CredentialCipherBackend {
                override fun encrypt(plaintext: String): String =
                    error("encrypt should not be called for non-token update while ciphertext is preserved")

                override fun decrypt(ciphertext: String): String =
                    throw IllegalStateException("keystore temporarily unavailable")
            },
        )
        val degradedStore = McpSettingsStore(prefs = prefs, cipher = failingDecryptCipher)
        assertTrue(McpTokenCodec.isValidToken(degradedStore.current().bearerToken))
        assertEquals(originalCiphertext, prefs.getString("bearer_token", null))

        // 修改非令牌设置（端口/启用态）时仍须完整保留磁盘原有密文
        degradedStore.setPort(18422)
        degradedStore.setEnabled(true)
        assertEquals(18422, degradedStore.current().port)
        assertTrue(degradedStore.current().enabled)
        assertEquals(originalCiphertext, prefs.getString("bearer_token", null))

        // Keystore 恢复后重新加载，应无损还原用户原始令牌与先前修改的非令牌设置
        val recoveredStore = McpSettingsStore(prefs = prefs, cipher = workingCipher)
        assertEquals(originalToken, recoveredStore.current().bearerToken)
        assertEquals(18422, recoveredStore.current().port)
        assertTrue(recoveredStore.current().enabled)

        // 显式调用 rotateToken() 时才替换为新密文
        val rotated = recoveredStore.rotateToken().bearerToken
        assertNotEquals(originalToken, rotated)
        val rotatedCiphertext = prefs.getString("bearer_token", null)
        assertTrue(workingCipher.isEncrypted(rotatedCiphertext))
        assertNotEquals(originalCiphertext, rotatedCiphertext)
    }

    @Test
    fun migratesLegacyPlaintextTokenAndSurvivesEncryptFailureOnColdStart() {
        val legacyToken = "0123456789abcdef".repeat(4)
        val prefs = InMemorySharedPreferences().apply {
            edit().putString("bearer_token", legacyToken).apply()
        }
        val workingCipher = CredentialCipher.inMemoryForTest()
        val migratedStore = McpSettingsStore(prefs = prefs, cipher = workingCipher)
        assertEquals(legacyToken, migratedStore.current().bearerToken)
        val storedAfterMigration = prefs.getString("bearer_token", null)
        assertTrue(workingCipher.isEncrypted(storedAfterMigration))
        assertNotEquals(legacyToken, storedAfterMigration)

        // 首次冷启动遇加密后端异常时，构造不抛未捕获异常，也不落明文到磁盘
        val freshPrefs = InMemorySharedPreferences()
        val failingEncryptCipher = CredentialCipher(
            object : CredentialCipherBackend {
                override fun encrypt(plaintext: String): String =
                    throw IllegalStateException("keystore encrypt failure")

                override fun decrypt(ciphertext: String): String =
                    throw IllegalStateException("keystore decrypt failure")
            },
        )
        val coldStore = McpSettingsStore(prefs = freshPrefs, cipher = failingEncryptCipher)
        assertTrue(McpTokenCodec.isValidToken(coldStore.current().bearerToken))
        assertNull(freshPrefs.getString("bearer_token", null))
    }

    private class InMemorySharedPreferences : SharedPreferences {
        private val data = linkedMapOf<String, Any?>()

        override fun getAll(): MutableMap<String, *> = data.toMutableMap()
        override fun getString(key: String?, defValue: String?): String? =
            (data[key] as? String) ?: defValue

        @Suppress("UNCHECKED_CAST")
        override fun getStringSet(key: String?, defValues: MutableSet<String>?): MutableSet<String>? =
            (data[key] as? Set<String>)?.toMutableSet() ?: defValues

        override fun getInt(key: String?, defValue: Int): Int = (data[key] as? Int) ?: defValue
        override fun getLong(key: String?, defValue: Long): Long = (data[key] as? Long) ?: defValue
        override fun getFloat(key: String?, defValue: Float): Float = (data[key] as? Float) ?: defValue
        override fun getBoolean(key: String?, defValue: Boolean): Boolean =
            (data[key] as? Boolean) ?: defValue

        override fun contains(key: String?): Boolean = data.containsKey(key)

        override fun edit(): SharedPreferences.Editor = object : SharedPreferences.Editor {
            private val pending = linkedMapOf<String, Any?>()
            private var clearAll = false

            override fun putString(key: String?, value: String?) = apply { if (key != null) pending[key] = value }
            override fun putStringSet(key: String?, values: MutableSet<String>?) = apply {
                if (key != null) pending[key] = values?.toSet()
            }
            override fun putInt(key: String?, value: Int) = apply { if (key != null) pending[key] = value }
            override fun putLong(key: String?, value: Long) = apply { if (key != null) pending[key] = value }
            override fun putFloat(key: String?, value: Float) = apply { if (key != null) pending[key] = value }
            override fun putBoolean(key: String?, value: Boolean) = apply { if (key != null) pending[key] = value }
            override fun remove(key: String?) = apply { if (key != null) pending[key] = REMOVED }
            override fun clear() = apply { clearAll = true }
            override fun commit(): Boolean {
                apply()
                return true
            }

            override fun apply() {
                if (clearAll) data.clear()
                for ((k, v) in pending) {
                    if (v === REMOVED) data.remove(k) else data[k] = v
                }
            }
        }

        override fun registerOnSharedPreferenceChangeListener(listener: SharedPreferences.OnSharedPreferenceChangeListener?) = Unit
        override fun unregisterOnSharedPreferenceChangeListener(listener: SharedPreferences.OnSharedPreferenceChangeListener?) = Unit

        private companion object {
            val REMOVED = Any()
        }
    }
}
