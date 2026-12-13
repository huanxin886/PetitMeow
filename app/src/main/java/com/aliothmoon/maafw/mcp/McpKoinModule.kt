package com.aliothmoon.maafw.mcp

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.di.AppCoroutineScope
import org.koin.android.ext.koin.androidContext
import org.koin.core.qualifier.named
import org.koin.dsl.module

/**
 * 外部 MCP 控制桥独立 Koin 模块（与内置 BYOK AI 助手严格零耦合）。
 *
 * 供 `@builder-wiring` 在 `MaaFwApp.kt` 注册，并在 `postCreate` 调用 `koin.get<McpServerManager>().setup()`。
 */
val mcpModule = module {
    single {
        // 双重门禁：仅 Debug 变体允许默认开启、默认开放 0.0.0.0 局域网监听与注入本地开发期密钥；
        // Release 编译期恒为关闭 + 127.0.0.1 回环 + null（运行期随机 256-bit Token）
        val debugDefaultEnabled = BuildConfig.DEBUG && BuildConfig.MCP_DEBUG_AUTO_ENABLE
        val debugDefaultLanOptIn = BuildConfig.DEBUG && BuildConfig.MCP_DEBUG_DEFAULT_LAN_OPT_IN
        val debugDefaultToken = if (
            BuildConfig.DEBUG && McpTokenCodec.isValidToken(BuildConfig.MCP_DEBUG_DEFAULT_TOKEN)
        ) {
            BuildConfig.MCP_DEBUG_DEFAULT_TOKEN
        } else {
            null
        }
        McpSettingsStore(
            context = androidContext(),
            defaultEnabled = debugDefaultEnabled,
            defaultBearerToken = debugDefaultToken,
            defaultLanOptIn = debugDefaultLanOptIn,
        )
    }
    single<McpForegroundBridge> { AndroidMcpForegroundBridge(androidContext()) }
    single {
        McpServerManager(
            settingsStore = get(),
            registry = get(),
            capabilityContext = get(),
            appScope = get(named<AppCoroutineScope>()),
            appVersion = BuildConfig.VERSION_NAME,
            foregroundBridge = get(),
        )
    }
}
