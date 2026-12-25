package com.aliothmoon.maafw.remote.internal

import android.annotation.SuppressLint
import android.os.Build
import android.os.IBinder
import com.aliothmoon.maafw.constant.ShellDirs
import com.aliothmoon.maafw.remote.recovery.RecoveryJournalStore
import com.aliothmoon.maafw.third.Command
import com.aliothmoon.maafw.third.FakeContext
import com.aliothmoon.maafw.third.Ln
import java.io.File
import java.lang.reflect.Method

/**
 * 提权进程内断/复 xmsf 网络（移植自 MaaMeow）：HyperOS 焦点岛云端鉴权为 fail-open，
 * 断网让鉴权拿 -400(No network) 即视为通过；联网被查到 -200 会移除岛
 *
 * 两级后端，shell 都能用：系统服务 binder（OEM deny 链）→ cmd connectivity。特权进程一律降到 shell，
 * 规则落在系统侧 netd，进程死亡不会自动失效：
 * 1) 写入前先读系统原态：若原本已断网（用户/系统策略）则不接管、不落标、恢复时绝不覆写；原态不可读时安全失败；
 * 2) 仅当本应用确实从 allow 切到 deny 时才记录进程内状态并持久化归属标志，[ensureRestored] / [restoreIfNeeded] 仅清理本应用归属规则；
 * 3) 恢复校验严格要求观测到明确 allow，查询返回 null 视为未确认恢复，保留归属状态供后续重试。
 */
object XmsfFirewall {
    private const val TAG = "XmsfFirewall"
    const val XMSF_PACKAGE = "com.xiaomi.xmsf"
    internal const val STATE_ALLOW = "allow"
    internal const val STATE_DENY = "deny"

    private const val RULE_DEFAULT = 0
    private const val RULE_DENY = 2

    // 对应 netd FIREWALL_CHAIN_OEM_DENY_3/2/1
    private val OEM_DENY_CHAINS = intArrayOf(9, 8, 7)

    private val SERVICE_BACKENDS = arrayOf(
        ServiceBackend("connectivity", $$"android.net.IConnectivityManager$Stub"),
        ServiceBackend("network_management", $$"android.os.INetworkManagementService$Stub"),
    )

    internal enum class Backend { BINDER, CMD }

    internal interface Ops {
        fun currentState(): String?
        fun resolveUid(): Int?
        fun binderApply(uid: Int, deny: Boolean): Boolean
        fun cmdApply(deny: Boolean): Boolean
        fun readOwnershipFlag(): Set<Backend>?
        fun writeOwnershipFlag(backends: Set<Backend>)
        fun clearOwnershipFlag()
        fun isJournalXmsfCut(): Boolean = false
        fun setJournalXmsfCut(cut: Boolean) = Unit
        fun sdkInt(): Int = Build.VERSION.SDK_INT
        fun logD(msg: String) = Ln.d(msg)
        fun logI(msg: String) = Ln.i(msg)
        fun logW(msg: String) = Ln.w(msg)
    }

    internal class Controller(private val ops: Ops) {
        private val applied = mutableSetOf<Backend>()
        private var ownedCut = false
        private var bootChecked = false

        @Synchronized
        fun setNetworkingEnabled(packageName: String, enabled: Boolean): Boolean {
            if (packageName != XMSF_PACKAGE) {
                ops.logW("$TAG: refuse to toggle networking for $packageName")
                return false
            }
            return if (enabled) restoreInternal(fullIfOwned = false) else cut()
        }

        /** 新实例启动兜底：仅在存在上一实例遗留的持久化归属标志时清理，不碰用户原有断网策略 */
        @Synchronized
        fun ensureRestored(): Boolean {
            if (bootChecked) return true
            val persisted = ops.readOwnershipFlag()
            if (!ownedCut && applied.isEmpty() && persisted == null) {
                bootChecked = true
                return true
            }
            val restored = restoreInternal(fullIfOwned = true)
            if (restored) {
                bootChecked = true
            }
            return restored
        }

        @Synchronized
        fun restoreIfNeeded(): Boolean = restoreInternal(fullIfOwned = false)

        @Synchronized
        fun restoreForRecoveryJournal(): Boolean = restoreInternal(fullIfOwned = true, forceOwned = true)

        private fun cut(): Boolean {
            if (!bootChecked) {
                ensureRestored()
            }
            if (ownedCut && applied.isNotEmpty()) {
                val cur = ops.currentState()
                if (cur == STATE_DENY) return true
                if (cur == null) {
                    ops.logW("$TAG: cut check aborted, current state unavailable")
                    return false
                }
            }

            // 若启动兜底未成功清理遗留标志，核实当前状态后再接管或清理，避免误把本应用遗留断网当成用户原策略
            val orphaned = ops.readOwnershipFlag()
            if (orphaned != null) {
                when (ops.currentState()) {
                    STATE_DENY -> {
                        ownedCut = true
                        applied += orphaned.ifEmpty { Backend.entries }
                        ops.setJournalXmsfCut(true)
                        ops.logI("$TAG: adopted pending xmsf cut via=$applied")
                        return true
                    }

                    STATE_ALLOW -> {
                        ops.clearOwnershipFlag()
                        ops.setJournalXmsfCut(false)
                        applied.clear()
                        ownedCut = false
                        bootChecked = true
                    }

                    else -> {
                        ops.logW("$TAG: cut aborted, orphaned ownership state unavailable")
                        return false
                    }
                }
            }

            // 写入前核对系统原有联网策略：原本已断网则归属用户/系统，绝不接管也不在恢复时覆写
            when (val priorState = ops.currentState()) {
                STATE_DENY -> {
                    ops.logI("$TAG: xmsf already denied by system/user before cut; preserving existing policy")
                    return true
                }

                STATE_ALLOW -> Unit
                else -> {
                    ops.logW("$TAG: cut aborted, pre-existing state unavailable ($priorState)")
                    return false
                }
            }

            val uid = ops.resolveUid() ?: return false
            // 先落持久化归属标志与恢复日志再下发规则，确保写入途中进程异常退出后下次启动或回收器可识别归属并清理
            ownedCut = true
            ops.writeOwnershipFlag(emptySet())
            ops.setJournalXmsfCut(true)

            var ok = false
            if (ops.binderApply(uid, deny = true)) {
                applied += Backend.BINDER
                if (ops.currentState() == STATE_DENY) {
                    ok = true
                }
            }
            if (!ok && ops.cmdApply(deny = true)) {
                applied += Backend.CMD
                ok = ops.currentState() == STATE_DENY
            }
            if (ok) {
                ops.writeOwnershipFlag(applied)
                bootChecked = true
            } else {
                // 没断成也要把已下发的痕迹清掉；若无法确认已回到 allow，则保留归属标志供后续恢复
                ops.logW("$TAG: cut xmsf failed sdk=${ops.sdkInt()}")
                if (applied.isEmpty() && ops.currentState() == STATE_ALLOW) {
                    ownedCut = false
                    ops.clearOwnershipFlag()
                    ops.setJournalXmsfCut(false)
                } else {
                    restoreInternal(fullIfOwned = applied.isEmpty())
                }
            }
            ops.logI("$TAG: cut xmsf uid=$uid ok=$ok via=$applied")
            return ok
        }

        private fun restoreInternal(fullIfOwned: Boolean, forceOwned: Boolean = false): Boolean {
            val persisted = ops.readOwnershipFlag()
            val hasOwnership = forceOwned || ownedCut || applied.isNotEmpty() || persisted != null || ops.isJournalXmsfCut()
            if (!hasOwnership) {
                ops.logD("$TAG: nothing owned to restore")
                return true
            }

            val targets = mutableSetOf<Backend>().apply {
                addAll(applied)
                if (persisted != null) addAll(persisted)
                if (fullIfOwned || isEmpty()) addAll(Backend.entries)
            }

            val uid = if (Backend.BINDER in targets) ops.resolveUid() else null
            if (Backend.BINDER in targets && uid == null && Backend.CMD !in targets) {
                ops.logW("$TAG: restore skipped, uid unresolved; retaining ownership")
                return false
            }
            if (Backend.BINDER in targets && uid != null) {
                ops.binderApply(uid, deny = false)
            }
            if (Backend.CMD in targets) {
                ops.cmdApply(deny = false)
            }

            // 必须观测到明确的 allow 才视为已恢复；null 表示查询不可用，不能误判成功并抹掉归属
            val postState = ops.currentState()
            val restored = postState == STATE_ALLOW
            if (restored) {
                applied.clear()
                ownedCut = false
                ops.clearOwnershipFlag()
                ops.setJournalXmsfCut(false)
                bootChecked = true
            } else {
                ownedCut = true
                applied += targets
                ops.writeOwnershipFlag(applied)
                ops.logW(
                    "$TAG: restore unverified state=${postState ?: "null"} full=$fullIfOwned, retaining ownership via=$applied"
                )
            }
            ops.logI("$TAG: restore xmsf uid=$uid full=$fullIfOwned state=$postState restored=$restored")
            return restored
        }
    }

    internal class FileOwnershipStore(private val flagFile: File) {
        fun read(): Set<Backend>? = runCatching {
            if (!flagFile.exists()) return null
            val raw = flagFile.readText().trim()
            if (raw.isEmpty() || raw == MARKER_PENDING) {
                return Backend.entries.toSet()
            }
            val parsed = raw.split(',')
                .mapNotNull { token -> Backend.entries.firstOrNull { it.name == token.trim() } }
                .toSet()
            parsed.ifEmpty { Backend.entries.toSet() }
        }.onFailure {
            Ln.w("$TAG: read ownership flag failed: ${it.message}")
        }.getOrNull()

        fun write(backends: Set<Backend>) {
            runCatching {
                flagFile.parentFile?.mkdirs()
                val payload = backends.joinToString(",") { it.name }.ifEmpty { MARKER_PENDING }
                flagFile.writeText(payload)
            }.onFailure {
                Ln.w("$TAG: write ownership flag failed: ${it.message}")
            }
        }

        fun clear() {
            runCatching {
                if (flagFile.exists()) {
                    flagFile.delete()
                }
            }.onFailure {
                Ln.w("$TAG: clear ownership flag failed: ${it.message}")
            }
        }
    }

    private val ownershipStore = FileOwnershipStore(ShellDirs.XMSF_FIREWALL_FLAG)

    private val controller = Controller(
        object : Ops {
            override fun currentState(): String? = queryCurrentState()
            override fun resolveUid(): Int? = resolveXmsfUid()
            override fun binderApply(uid: Int, deny: Boolean): Boolean = applyBinder(uid, deny)
            override fun cmdApply(deny: Boolean): Boolean = applyCmd(deny)
            override fun readOwnershipFlag(): Set<Backend>? = ownershipStore.read()
            override fun writeOwnershipFlag(backends: Set<Backend>) = ownershipStore.write(backends)
            override fun clearOwnershipFlag() = ownershipStore.clear()
            override fun isJournalXmsfCut(): Boolean = RecoveryJournalStore.snapshot()?.xmsfCut == true
            override fun setJournalXmsfCut(cut: Boolean) {
                if (!RecoveryJournalStore.setXmsfCut(cut)) {
                    Ln.w("$TAG: failed to persist xmsfCut=$cut to recovery journal")
                }
            }
        }
    )

    fun setNetworkingEnabled(packageName: String, enabled: Boolean): Boolean =
        controller.setNetworkingEnabled(packageName, enabled)

    fun ensureRestored() {
        controller.ensureRestored()
    }

    fun restoreIfNeeded(): Boolean = controller.restoreIfNeeded()

    /** 供 RecoveryExecutor 在已确认 journal.xmsfCut == true 时执行归属恢复 */
    internal fun restoreForRecoveryJournal(): Boolean = controller.restoreForRecoveryJournal()

    /** allow / deny / null(查询不可用) */
    private fun queryCurrentState(): String? = runCatching {
        Command.execReadLine(
            "cmd", "connectivity", "get-package-networking-enabled", XMSF_PACKAGE,
        )?.trim()?.lowercase()
    }.getOrNull()?.let { state ->
        when {
            state.endsWith(STATE_ALLOW) -> STATE_ALLOW
            state.endsWith(STATE_DENY) -> STATE_DENY
            else -> null
        }
    }

    private class ServiceBackend(val serviceName: String, val stubClass: String)

    private fun applyBinder(uid: Int, deny: Boolean): Boolean {
        for (backend in SERVICE_BACKENDS) {
            val proxy = serviceProxy(backend) ?: continue
            if (applyFirewallRule(proxy, uid, deny)) return true
        }
        return false
    }

    // 跑在特权进程里，ServiceManager 与 Stub 只能反射拿
    @SuppressLint("PrivateApi")
    private fun serviceProxy(backend: ServiceBackend): Any? {
        return try {
            val binder = Class.forName("android.os.ServiceManager")
                .getMethod("getService", String::class.java)
                .invoke(null, backend.serviceName) as? IBinder
                ?: return null
            Class.forName(backend.stubClass)
                .getMethod("asInterface", IBinder::class.java)
                .invoke(null, binder)
        } catch (e: Throwable) {
            Ln.w("$TAG: proxy ${backend.serviceName} failed: ${e.message}")
            null
        }
    }

    internal fun applyFirewallRule(proxy: Any, uid: Int, deny: Boolean): Boolean {
        val rule = if (deny) RULE_DENY else RULE_DEFAULT
        for (chain in OEM_DENY_CHAINS) {
            if (deny) invoke(proxy, listOf("setFirewallChainEnabled"), chain, true)
            if (invoke(
                    proxy,
                    listOf("setUidFirewallRule", "setFirewallUidRule"),
                    chain,
                    uid,
                    rule
                )
            ) return true
            if (invoke(
                    proxy,
                    listOf("setUidFirewallRules", "setFirewallUidRules"),
                    chain, intArrayOf(uid), intArrayOf(rule),
                )
            ) {
                return true
            }
            // 不用 replaceFirewallChain：整链替换会抹掉其它应用的规则且无法还原
        }
        // 旧式 netd 全局链兜底：仅阻断时开启全局防火墙；2-arg 签名语义为 (uid, allow)，必须传 !deny 且移除歧义 int 回退
        val firewallReady = !deny || invoke(proxy, listOf("setFirewallEnabled"), true)
        if (firewallReady &&
            invoke(
                proxy,
                listOf("setUidFirewallRule", "setFirewallUidRule"),
                uid,
                !deny,
            )
        ) {
            return true
        }
        return false
    }

    private fun invoke(proxy: Any, names: List<String>, vararg args: Any): Boolean {
        val methods = proxy.javaClass.methods
            .filter { it.name in names && it.parameterCount == args.size }
        for (method in methods) {
            val adapted = runCatching { adaptArgs(method, args) }.getOrNull() ?: continue
            val ok = runCatching {
                method.isAccessible = true
                method.invoke(proxy, *adapted)
            }.isSuccess
            if (ok) return true
        }
        return false
    }

    private fun adaptArgs(method: Method, args: Array<out Any>): Array<Any> =
        Array(args.size) { i ->
            val param = method.parameterTypes[i]
            when (param) {
                Int::class.javaPrimitiveType -> (args[i] as Number).toInt()
                Boolean::class.javaPrimitiveType ->
                    if (args[i] is Boolean) args[i] else (args[i] as Number).toInt() != 0

                else -> args[i]
            }
        }

    private fun applyCmd(deny: Boolean): Boolean = try {
        if (deny) {
            Command.exec("cmd", "connectivity", "set-chain3-enabled", "true")
        }
        Command.exec(
            "cmd", "connectivity", "set-package-networking-enabled",
            if (deny) "false" else "true", XMSF_PACKAGE,
        )
        true
    } catch (e: Throwable) {
        Ln.w("$TAG: cmd connectivity failed: ${e.message}")
        false
    }

    private fun resolveXmsfUid(): Int? = runCatching {
        FakeContext.get().packageManager.getApplicationInfo(XMSF_PACKAGE, 0).uid
    }.onFailure {
        Ln.w("$TAG: resolve $XMSF_PACKAGE uid failed: ${it.message}")
    }.getOrNull()

    private const val MARKER_PENDING = "PENDING"
}
