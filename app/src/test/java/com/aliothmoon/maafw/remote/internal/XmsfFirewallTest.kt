package com.aliothmoon.maafw.remote.internal

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File
import java.nio.file.Files

class XmsfFirewallTest {

    private class FakeOps(
        private val flagFile: File,
        var state: String? = XmsfFirewall.STATE_ALLOW,
        var uid: Int? = 10123,
        var binderSucceeds: Boolean = true,
        var cmdSucceeds: Boolean = true,
        var mutateStateOnApply: Boolean = true,
    ) : XmsfFirewall.Ops {
        private val store = XmsfFirewall.FileOwnershipStore(flagFile)
        val binderCalls = mutableListOf<Boolean>()
        val cmdCalls = mutableListOf<Boolean>()
        var journalCutFlag: Boolean = false
        val journalTransitions = mutableListOf<Boolean>()

        override fun currentState(): String? = state
        override fun resolveUid(): Int? = uid

        override fun binderApply(uid: Int, deny: Boolean): Boolean {
            binderCalls += deny
            if (!binderSucceeds) return false
            if (mutateStateOnApply) {
                state = if (deny) XmsfFirewall.STATE_DENY else XmsfFirewall.STATE_ALLOW
            }
            return true
        }

        override fun cmdApply(deny: Boolean): Boolean {
            cmdCalls += deny
            if (!cmdSucceeds) return false
            if (mutateStateOnApply) {
                state = if (deny) XmsfFirewall.STATE_DENY else XmsfFirewall.STATE_ALLOW
            }
            return true
        }

        override fun readOwnershipFlag(): Set<XmsfFirewall.Backend>? = store.read()
        override fun writeOwnershipFlag(backends: Set<XmsfFirewall.Backend>) = store.write(backends)
        override fun clearOwnershipFlag() = store.clear()
        override fun isJournalXmsfCut(): Boolean = journalCutFlag
        override fun setJournalXmsfCut(cut: Boolean) {
            journalCutFlag = cut
            journalTransitions += cut
        }
        override fun sdkInt(): Int = 35
        override fun logD(msg: String) = Unit
        override fun logI(msg: String) = Unit
        override fun logW(msg: String) = Unit
    }

    private fun tempFlagFile(): File {
        val dir = Files.createTempDirectory("xmsf-fw-test").toFile()
        dir.deleteOnExit()
        return File(dir, "xmsf.owned")
    }

    @Test
    fun userPreExistingDenyPolicyIsNeverOverwrittenOnBootCutOrRestore() {
        val flag = tempFlagFile()
        val ops = FakeOps(flag, state = XmsfFirewall.STATE_DENY)
        val controller = XmsfFirewall.Controller(ops)

        assertTrue(controller.ensureRestored())
        assertTrue(controller.setNetworkingEnabled(XmsfFirewall.XMSF_PACKAGE, enabled = false))
        assertTrue(controller.setNetworkingEnabled(XmsfFirewall.XMSF_PACKAGE, enabled = true))
        assertTrue(controller.restoreIfNeeded())

        assertTrue("不应向 binder 写入任何规则", ops.binderCalls.isEmpty())
        assertTrue("不应向 cmd 写入任何规则", ops.cmdCalls.isEmpty())
        assertEquals(XmsfFirewall.STATE_DENY, ops.state)
        assertFalse("未接管的断网策略不得写归属标志", flag.exists())
    }

    @Test
    fun unknownPreExistingStateFailsClosedWithoutMutatingFirewall() {
        val flag = tempFlagFile()
        val ops = FakeOps(flag, state = null)
        val controller = XmsfFirewall.Controller(ops)

        assertFalse(controller.setNetworkingEnabled(XmsfFirewall.XMSF_PACKAGE, enabled = false))
        assertTrue(ops.binderCalls.isEmpty())
        assertTrue(ops.cmdCalls.isEmpty())
        assertFalse(flag.exists())
    }

    @Test
    fun restoreTreatsNullCurrentStateAsFailureAndRetainsOwnershipForRetry() {
        val flag = tempFlagFile()
        val ops = FakeOps(flag, state = XmsfFirewall.STATE_ALLOW)
        val controller = XmsfFirewall.Controller(ops)

        assertTrue(controller.setNetworkingEnabled(XmsfFirewall.XMSF_PACKAGE, enabled = false))
        assertEquals(listOf(true), ops.binderCalls)
        assertTrue("接管断网后应持久化归属标志", flag.exists())

        // 恢复阶段模拟查询不可用：即使下发了放行命令，也绝不能误判已恢复或提前清空归属
        ops.mutateStateOnApply = false
        ops.state = null
        assertFalse(controller.setNetworkingEnabled(XmsfFirewall.XMSF_PACKAGE, enabled = true))
        assertTrue("未确认恢复前必须保留持久化归属标志", flag.exists())
        assertEquals(listOf(true, false), ops.binderCalls)

        // 查询恢复正常后再次重试，确认回到 allow 才清掉归属标志
        ops.mutateStateOnApply = true
        ops.state = XmsfFirewall.STATE_DENY
        assertTrue(controller.setNetworkingEnabled(XmsfFirewall.XMSF_PACKAGE, enabled = true))
        assertEquals(XmsfFirewall.STATE_ALLOW, ops.state)
        assertFalse("确认 allow 后应删除归属标志", flag.exists())
        assertNull(ops.readOwnershipFlag())
    }

    @Test
    fun bootEnsureRestoredCleansUpPersistedCutOwnedByCrashedPreviousInstance() {
        val flag = tempFlagFile()
        val firstOps = FakeOps(flag, state = XmsfFirewall.STATE_ALLOW, binderSucceeds = false, cmdSucceeds = true)
        val firstController = XmsfFirewall.Controller(firstOps)
        assertTrue(firstController.setNetworkingEnabled(XmsfFirewall.XMSF_PACKAGE, enabled = false))
        assertEquals(XmsfFirewall.STATE_DENY, firstOps.state)
        assertTrue(flag.exists())

        // 模拟特权进程崩溃后重新拉起：新实例无内存态，靠持久化归属标志识别并恢复
        val rebootOps = FakeOps(flag, state = XmsfFirewall.STATE_DENY)
        val rebootController = XmsfFirewall.Controller(rebootOps)
        assertTrue(rebootController.ensureRestored())
        assertEquals(XmsfFirewall.STATE_ALLOW, rebootOps.state)
        assertFalse(flag.exists())
        assertTrue("只应回滚标志记录的后端或完成恢复", rebootOps.cmdCalls.contains(false))
    }

    @Suppress("unused")
    private class LegacyBooleanFirewallProxy {
        val enabledCalls = mutableListOf<Boolean>()
        val ruleCalls = mutableListOf<Pair<Int, Boolean>>()

        fun setFirewallEnabled(enabled: Boolean) {
            enabledCalls += enabled
        }

        fun setFirewallUidRule(uid: Int, allow: Boolean) {
            ruleCalls += uid to allow
        }
    }

    @Suppress("unused")
    private class AmbiguousIntFirewallProxy {
        val enabledCalls = mutableListOf<Boolean>()
        val intRuleCalls = mutableListOf<Pair<Int, Int>>()

        fun setFirewallEnabled(enabled: Boolean) {
            enabledCalls += enabled
        }

        fun setFirewallUidRule(uid: Int, rule: Int) {
            intRuleCalls += uid to rule
        }
    }

    @Test
    fun legacyTwoArgFallbackEnablesFirewallOnlyOnDenyAndPassesAllowFlag() {
        val proxy = LegacyBooleanFirewallProxy()

        // 阻断：先开启全局防火墙，再以 allow = false 下发 2-arg 规则
        assertTrue(XmsfFirewall.applyFirewallRule(proxy, uid = 10123, deny = true))
        assertEquals(listOf(true), proxy.enabledCalls)
        assertEquals(listOf(10123 to false), proxy.ruleCalls)

        // 放行恢复：不得开启全局防火墙，且以 allow = true 下发 2-arg 规则
        assertTrue(XmsfFirewall.applyFirewallRule(proxy, uid = 10123, deny = false))
        assertEquals(listOf(true), proxy.enabledCalls)
        assertEquals(listOf(10123 to false, 10123 to true), proxy.ruleCalls)
    }

    @Test
    fun legacyTwoArgFallbackRejectsAmbiguousIntOverload() {
        val proxy = AmbiguousIntFirewallProxy()

        assertFalse(XmsfFirewall.applyFirewallRule(proxy, uid = 10123, deny = true))
        assertTrue("歧义 2-arg int 重载不得被调用", proxy.intRuleCalls.isEmpty())
    }

    @Test
    fun recoveryJournalSyncsOwnedCutAndPreservesPreExistingUserDeny() {
        // 用户原有断网策略：不写入 journal xmsfCut
        val preDeniedFlag = tempFlagFile()
        val preDeniedOps = FakeOps(preDeniedFlag, state = XmsfFirewall.STATE_DENY)
        val preDeniedController = XmsfFirewall.Controller(preDeniedOps)
        assertTrue(preDeniedController.setNetworkingEnabled(XmsfFirewall.XMSF_PACKAGE, enabled = false))
        assertFalse(preDeniedOps.journalCutFlag)
        assertTrue(preDeniedOps.journalTransitions.isEmpty())

        // 本应用接管断网：写入 xmsfCut=true；即使旧归属标志缺失，RecoveryJournal 触发的恢复也能完整恢复并清标
        val ownedFlag = tempFlagFile()
        val ownedOps = FakeOps(ownedFlag, state = XmsfFirewall.STATE_ALLOW)
        val ownedController = XmsfFirewall.Controller(ownedOps)
        assertTrue(ownedController.setNetworkingEnabled(XmsfFirewall.XMSF_PACKAGE, enabled = false))
        assertTrue(ownedOps.journalCutFlag)
        ownedFlag.delete()

        val recoveryOps = FakeOps(ownedFlag, state = XmsfFirewall.STATE_DENY)
        recoveryOps.journalCutFlag = true
        val recoveryController = XmsfFirewall.Controller(recoveryOps)
        assertTrue(recoveryController.restoreForRecoveryJournal())
        assertEquals(XmsfFirewall.STATE_ALLOW, recoveryOps.state)
        assertFalse(recoveryOps.journalCutFlag)
    }
}
