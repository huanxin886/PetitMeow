import java.io.StringReader
import java.util.Base64
import java.util.Properties

plugins {
    id("maafw.android.application")
    id("maafw.android.compose")
    id("maafw.pi.assets")
    id("maafw.agent.runtime")
    alias(libs.plugins.kotlin.serialization)
    alias(libs.plugins.ksp)
    alias(libs.plugins.androidx.baselineprofile)
}

// 必须声明在 android { buildTypes } 之前，确保 Gradle Kotlin 脚本自上而下初始化时已完成赋值
val mcpDebugTokenRegex = Regex("^[0-9a-f]{64}$")
val mcpDebugTokenPropertyKey = "petit.mcp.debug.token"

/** 日志脱敏掩码：仅保留前 4 位与后 4 位，严禁在构建日志回显完整密钥。 */
fun maskMcpToken(token: String): String =
    if (token.length < 12) "****" else "${token.take(4)}...${token.takeLast(4)}"

/** 校验外部注入或本地持久化的 256-bit 小写十六进制密钥；异常消息绝不回显原值。 */
fun validateMcpDebugToken(raw: String, source: String): String {
    val trimmed = raw.trim()
    if (!mcpDebugTokenRegex.matches(trimmed)) {
        throw GradleException(
            "Invalid MCP debug token from $source (length=${trimmed.length}); " +
                "expected 64-char lowercase hex matching ^[0-9a-f]{64}\$.",
        )
    }
    return trimmed
}

/**
 * 解析 Debug 构建期 MCP 默认 Bearer Token（纯只读、完全兼容 Gradle Configuration Cache），优先级：
 * 1. Gradle property `-PpetitMcpDebugToken`
 * 2. 环境变量 `PETIT_MCP_DEBUG_TOKEN`
 * 3. 根项目 `local.properties` 中的 `petit.mcp.debug.token`
 * 均未配置时返回空串，由应用运行期 [McpSettingsStore] 生成随机 256-bit Token，不在配置期改写磁盘文件。
 */
fun resolveMcpDebugDefaultToken(): Pair<String, String> {
    providers.gradleProperty("petitMcpDebugToken").orNull
        ?.takeIf { it.isNotBlank() }
        ?.let { return validateMcpDebugToken(it, "gradleProperty(-PpetitMcpDebugToken)") to "gradleProperty" }

    providers.environmentVariable("PETIT_MCP_DEBUG_TOKEN").orNull
        ?.takeIf { it.isNotBlank() }
        ?.let { return validateMcpDebugToken(it, "env(PETIT_MCP_DEBUG_TOKEN)") to "env" }

    val localPropsText = providers.fileContents(rootProject.layout.projectDirectory.file("local.properties"))
        .asText
        .orNull
    if (localPropsText != null) {
        val props = Properties()
        StringReader(localPropsText).use { props.load(it) }
        props.getProperty(mcpDebugTokenPropertyKey)
            ?.takeIf { it.isNotBlank() }
            ?.let { return validateMcpDebugToken(it, "local.properties($mcpDebugTokenPropertyKey)") to "local.properties" }
    }

    return "" to "unset"
}

/**
 * 构建期解析并严格校验热更新 Ed25519 公钥环（优先级 `-PpetitHotfixPublicKeys` > `PETIT_HOTFIX_ED25519_PUBLIC_KEYS`）。
 * 按 `[,;\r\n]+` 拆分（禁止把换行替换为空导致多行密钥粘连），任一项格式非法立即抛 [GradleException] 阻断构建，
 * 合法项规范化后以 `,` 拼接写入 `BuildConfig.HOTFIX_ED25519_PUBLIC_KEYS`。
 */
fun resolveHotfixEd25519PublicKeys(): String {
    val (raw, source) = providers.gradleProperty("petitHotfixPublicKeys").orNull
        ?.takeIf { it.isNotBlank() }
        ?.let { it to "gradleProperty(-PpetitHotfixPublicKeys)" }
        ?: providers.environmentVariable("PETIT_HOTFIX_ED25519_PUBLIC_KEYS").orNull
            ?.takeIf { it.isNotBlank() }
            ?.let { it to "env(PETIT_HOTFIX_ED25519_PUBLIC_KEYS)" }
        ?: return ""

    val keyIdRegex = Regex("""^[A-Za-z0-9._-]+$""")
    val hex64Regex = Regex("""^[0-9a-fA-F]{64}$""")
    val b64Regex = Regex("""^[A-Za-z0-9+/_-]+={0,2}$""")
    val normalized = ArrayList<String>()

    for (segment in raw.split(Regex("""[,;\r\n]+"""))) {
        val token = segment.trim()
        if (token.isEmpty()) continue
        val colonIdx = token.indexOf(':')
        if (colonIdx <= 0 || colonIdx >= token.lastIndex) {
            throw GradleException("Invalid Ed25519 public key entry in $source: expected 'keyId:<base64OrHex>'")
        }
        val keyId = token.substring(0, colonIdx).trim()
        val encoded = token.substring(colonIdx + 1).trim()
        if (!keyIdRegex.matches(keyId)) {
            throw GradleException("Invalid Ed25519 keyId '$keyId' in $source (must match ^[A-Za-z0-9._-]+$)")
        }
        val validKey = if (hex64Regex.matches(encoded)) {
            true
        } else if (b64Regex.matches(encoded)) {
            val std = encoded.replace('-', '+').replace('_', '/')
            val padded = when (std.length % 4) {
                0 -> std
                2 -> "$std=="
                3 -> "$std="
                else -> null
            }
            padded != null && runCatching { Base64.getDecoder().decode(padded).size == 32 }.getOrDefault(false)
        } else {
            false
        }
        if (!validKey) {
            throw GradleException("Invalid 32-byte Ed25519 public key for keyId '$keyId' in $source")
        }
        normalized += "$keyId:$encoded"
    }
    if (normalized.isEmpty()) {
        throw GradleException("Non-blank Ed25519 public key ring in $source contains no valid key entries")
    }
    return normalized.joinToString(",")
}

android {
    namespace = "com.aliothmoon.maafw"

    defaultConfig {
        externalNativeBuild {
            cmake {
                arguments += "-DANDROID_STL=c++_shared"
            }
        }
        // 安全基线：非 debug 变体（含 release / nonMinifiedRelease / benchmarkRelease）一律禁用默认开启、锁定回环、关闭写与虚拟屏控制档并置空密钥
        buildConfigField("boolean", "MCP_DEBUG_AUTO_ENABLE", "false")
        buildConfigField("boolean", "MCP_DEBUG_DEFAULT_LAN_OPT_IN", "false")
        buildConfigField("boolean", "MCP_DEBUG_DEFAULT_ALLOW_CONFIG_WRITE", "false")
        buildConfigField("boolean", "MCP_DEBUG_DEFAULT_ALLOW_VD_CONTROL", "false")
        buildConfigField("String", "MCP_DEBUG_DEFAULT_TOKEN", "\"\"")
        // [M-05] 可配置遥测接收端域名白名单（默认放行自建 petitmeow.cn 及官方 Sentry / GlitchTip，不硬死锁单一 DSN）
        val telemetryTrustedDomains = providers.gradleProperty("petitTelemetryTrustedDomains")
            .orElse("petitmeow.cn,sentry.io,glitchtip.com")
            .get()
            .replace("\"", "")
        buildConfigField("String", "TELEMETRY_TRUSTED_DOMAINS", "\"$telemetryTrustedDomains\"")
        // 热更新清单 Ed25519 公钥环（格式 keyId:base64OrHex,...；留空时自动降级为 SHA-256 校验，非空非法直接阻断构建）
        val hotfixPublicKeysNormalized = resolveHotfixEd25519PublicKeys()
        buildConfigField("String", "HOTFIX_ED25519_PUBLIC_KEYS", "\"$hotfixPublicKeysNormalized\"")
    }

    buildTypes {
        getByName("debug") {
            val (mcpToken, mcpTokenSource) = resolveMcpDebugDefaultToken()
            if (mcpToken.isNotEmpty()) {
                logger.info(
                    "MCP debug default token resolved from {} ({})",
                    mcpTokenSource,
                    maskMcpToken(mcpToken),
                )
            }
            buildConfigField("boolean", "MCP_DEBUG_AUTO_ENABLE", "true")
            buildConfigField("boolean", "MCP_DEBUG_DEFAULT_LAN_OPT_IN", "true")
            buildConfigField("boolean", "MCP_DEBUG_DEFAULT_ALLOW_CONFIG_WRITE", "true")
            buildConfigField("boolean", "MCP_DEBUG_DEFAULT_ALLOW_VD_CONTROL", "true")
            buildConfigField("String", "MCP_DEBUG_DEFAULT_TOKEN", "\"$mcpToken\"")
        }
        getByName("release") {
            // 显式锁定 Release 变体：严禁默认开启 MCP、默认开放局域网、默认放开配置写入/虚拟屏控制档或注入开发期默认密钥
            buildConfigField("boolean", "MCP_DEBUG_AUTO_ENABLE", "false")
            buildConfigField("boolean", "MCP_DEBUG_DEFAULT_LAN_OPT_IN", "false")
            buildConfigField("boolean", "MCP_DEBUG_DEFAULT_ALLOW_CONFIG_WRITE", "false")
            buildConfigField("boolean", "MCP_DEBUG_DEFAULT_ALLOW_VD_CONTROL", "false")
            buildConfigField("String", "MCP_DEBUG_DEFAULT_TOKEN", "\"\"")
        }
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/native/CMakeLists.txt")
            version = "3.22.1"
        }
    }

    buildFeatures {
        buildConfig = true
        aidl = true
    }

    androidResources {
        noCompress += "zip"
    }
}

baselineProfile {
    // 落进 src/main 而不是 src/release：测量用的 benchmark 是另一个 build type，
    // 吃不到 src/release 的源集，不合并的话量出来会是「profile 毫无效果」
    mergeIntoMain = true
}

dependencies {
    implementation(project(":core"))

    compileOnly(project(":hidden-api"))
    // 特权进程代码的单测要 mock 隐藏接口
    testImplementation(project(":hidden-api"))

    implementation(project(":annotation-api"))
    ksp(project(":ksp-processor"))
    // Baseline Profile 的生产者；采集用例在那个模块里
    baselineProfile(project(":macrobenchmark"))

    // MIUI 上系统权限页的跳转差异大，自己拼 Intent 覆盖不全
    implementation(libs.xx.permissions)

    implementation(libs.shizuku.api)
    implementation(libs.shizuku.provider)
    implementation(libs.libsu)
    // aar 里带 libjnidispatch.so，用 jar 会在设备上找不到 native 分发库
    implementation(libs.jna) { artifact { type = "aar" } }

    implementation(libs.androidx.core.ktx)
    implementation(libs.androidx.core.splashscreen)
    implementation(libs.androidx.lifecycle.runtime.ktx)
    implementation(libs.androidx.lifecycle.runtime.compose)
    implementation(libs.androidx.lifecycle.viewmodel.compose)
    implementation(libs.androidx.lifecycle.process)
    implementation(libs.androidx.activity.compose)
    implementation(libs.androidx.appcompat)
    implementation(libs.androidx.ui.tooling.preview)
    implementation(libs.androidx.material3)
    implementation(libs.androidx.material.icons.core)
    implementation(libs.androidx.material.icons.extended)
    implementation(libs.androidx.navigation.compose)
    implementation(libs.androidx.datastore)
    implementation(libs.androidx.datastore.preferences)
    // 自定义背景选图时按 EXIF 方向摆正
    implementation(libs.androidx.exifinterface)
    // 运行通知走小米超级岛时拼焦点通知模板
    implementation(libs.xzakota.focus.api)
    // 解包与项目加载各圈一段，Perfetto / macrobenchmark 里才归得了因
    implementation(libs.androidx.tracing.ktx)
    // Baseline Profile 在 API 33 以下靠它在启动时装入
    implementation(libs.androidx.profileinstaller)

    implementation(libs.koin.android)
    implementation(libs.koin.androidx.compose)

    implementation(libs.timber)
    implementation(libs.reorderable)
    implementation(libs.kotlinx.serialization.json)

    implementation(libs.markwon.core)
    implementation(libs.markwon.ext.tables)
    implementation(libs.markwon.html)
    implementation(libs.markwon.image)
    implementation(libs.markwon.linkify)
    implementation(libs.markwon.strikethrough)
    implementation(libs.okhttp)
    implementation(libs.semver)
    implementation(libs.sentry.android.core)
    // Android 没有自带的 mail 实现，三个一起才跑得起 Transport.send
    implementation(libs.angus.mail)
    implementation(libs.angus.activation)
    implementation(libs.jakarta.activation.api)
    // 前台模式控制层：拖拽/吸边/多屏/返回键拦截都在库里，自己写这几样是纯坑区
    implementation(libs.floatingx)
    // enableComposeSupport 需要 compose 扩展；group 必须是 io.github.petterpx.floatingx，
    // 写成 io.github.petterpx 会和传递依赖构成两个坐标抢同一个 namespace，AGP 拒绝合并 manifest
    implementation(libs.floatingx.compose)

    testImplementation(libs.junit)
    testImplementation(libs.mockk)
    testImplementation(libs.kotlinx.coroutines.test)
    androidTestImplementation(libs.androidx.junit)
    androidTestImplementation(libs.androidx.espresso.core)
    androidTestImplementation(libs.androidx.ui.test.junit4)
    debugImplementation(libs.androidx.ui.tooling)
    debugImplementation(libs.androidx.ui.test.manifest)
    // Perfetto 逐个 Composable 注入追踪钩子会明显拖慢日常 debug 切页帧率，仅按需 -PenableComposeTracing=true 开启
    // 不加 tracing-perfetto-binary：它的 libtracing_perfetto.so 与系统库同名，agent 的 LD_LIBRARY_PATH
    // 指着 APK 库目录，新版 Android 上系统库会误载到它，agent 起不来
    if (providers.gradleProperty("enableComposeTracing").orNull == "true") {
        debugImplementation(libs.androidx.compose.runtime.tracing)
    }
}
