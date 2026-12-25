package com.aliothmoon.maafw.mcp

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.di.AppCoroutineScope
import org.koin.android.ext.koin.androidContext
import org.koin.core.qualifier.named
import org.koin.dsl.module

/**
 * 编译期 MCP 冷启默认配置快照（由 [resolveMcpBuildDefaults] 施加 `BuildConfig.DEBUG` 双重门禁生成）。
 */
internal data class McpBuildDefaults(
    val enabled: Boolean,
    val lanOptIn: Boolean,
    val allowConfigWrite: Boolean,
    val allowVirtualDisplayControl: Boolean,
    val bearerToken: String?,
) {
    override fun toString(): String =
        "McpBuildDefaults(enabled=$enabled, lanOptIn=$lanOptIn, " +
            "allowConfigWrite=$allowConfigWrite, allowVirtualDisplayControl=$allowVirtualDisplayControl, " +
            "bearerToken=${bearerToken?.let(McpTokenCodec::maskToken)})"
}

/**
 * 双重门禁解析 MCP 冷启默认值：仅 `isDebug == true` 时允许透传 Debug 构建期默认开关、
 * 局域网监听、全部控制权限档与合法 256-bit 开发密钥；Release 恒定硬锁为全关闭 + `null`。
 */
internal fun resolveMcpBuildDefaults(
    isDebug: Boolean,
    autoEnable: Boolean,
    defaultLanOptIn: Boolean,
    defaultAllowConfigWrite: Boolean,
    defaultAllowVirtualDisplayControl: Boolean,
    defaultToken: String?,
): McpBuildDefaults {
    if (!isDebug) {
        return McpBuildDefaults(
            enabled = false,
            lanOptIn = false,
            allowConfigWrite = false,
            allowVirtualDisplayControl = false,
            bearerToken = null,
        )
    }
    return McpBuildDefaults(
        enabled = autoEnable,
        lanOptIn = defaultLanOptIn,
        allowConfigWrite = defaultAllowConfigWrite,
        allowVirtualDisplayControl = defaultAllowVirtualDisplayControl,
        bearerToken = defaultToken?.takeIf { McpTokenCodec.isValidToken(it) },
    )
}

/**
 * 外部 MCP 控制桥独立 Koin 模块（与内置 BYOK AI 助手严格零耦合）。
 *
 * 供 `@builder-wiring` 在 `MaaFwApp.kt` 注册，并在 `postCreate` 调用 `koin.get<McpServerManager>().setup()`。
 */
val mcpModule = module {
    single {
        // 双重门禁：仅 Debug 变体允许默认开启、默认开放 0.0.0.0 局域网监听、默认开启全部权限档与注入本地开发期密钥；
        // Release 编译期恒为关闭 + 127.0.0.1 回环 + 只读权限档 + null（运行期随机 256-bit Token）
        val defaults = resolveMcpBuildDefaults(
            isDebug = BuildConfig.DEBUG,
            autoEnable = BuildConfig.MCP_DEBUG_AUTO_ENABLE,
            defaultLanOptIn = BuildConfig.MCP_DEBUG_DEFAULT_LAN_OPT_IN,
            defaultAllowConfigWrite = BuildConfig.MCP_DEBUG_DEFAULT_ALLOW_CONFIG_WRITE,
            defaultAllowVirtualDisplayControl = BuildConfig.MCP_DEBUG_DEFAULT_ALLOW_VD_CONTROL,
            defaultToken = BuildConfig.MCP_DEBUG_DEFAULT_TOKEN,
        )
        McpSettingsStore(
            context = androidContext(),
            defaultEnabled = defaults.enabled,
            defaultBearerToken = defaults.bearerToken,
            defaultLanOptIn = defaults.lanOptIn,
            defaultAllowConfigWrite = defaults.allowConfigWrite,
            defaultAllowVirtualDisplayControl = defaults.allowVirtualDisplayControl,
        )
    }
    single<McpForegroundBridge> { AndroidMcpForegroundBridge(androidContext()) }
    single {
        // 惰性提供 CapabilityRegistry / CapabilityContext：避免未开启 MCP 时冷启或进入设置页触发 62 工具链构造
        McpServerManager(
            settingsStore = get(),
            registryProvider = { get() },
            capabilityContextProvider = { get() },
            appScope = get(named<AppCoroutineScope>()),
            appVersion = BuildConfig.VERSION_NAME,
            foregroundBridge = get(),
        )
    }
}
