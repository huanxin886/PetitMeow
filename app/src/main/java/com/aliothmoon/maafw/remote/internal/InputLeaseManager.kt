package com.aliothmoon.maafw.remote.internal

/**
 * 虚拟屏触控槽位租约归属：隔离自动任务（MaaRunner）、MCP/特权工具手势与实时预览手动触控，
 * 避免多方共用进程级 `InputControlUtils` 触控槽位时互相踩踏或静默抢占。
 */
enum class InputLeaseOwner {
    AUTOMATION,
    TOOL,
    PREVIEW,
}

/** 一次触控租约的不可变凭证；通过 [leaseId] 与 [contacts] 精确核对所有权与失效态。 */
data class InputLeaseToken(
    val leaseId: Long,
    val owner: InputLeaseOwner,
    val contacts: Set<Int>,
)

/**
 * 特权服务端内部触控租约管理器（零 AIDL 协议升版侵入）：
 * - 真正按 `contact` 槽位隔离：自动任务登记低位槽 `AUTOMATION` 租约，预览手操使用高位槽（`PreviewPointerSlots` 从 15 倒序），
 *   任务运行期允许高位预览手操协同（如 `PetitAutoReel` 手动抛竿），仅在同一 `contact` 已被非 `PREVIEW` 占用时拒绝；
 * - 工具手势（`tap` / `swipe` / `holdAndSave` / `pinch`）：自动任务运行期拒绝新申请并使存量 `TOOL` 租约失效；
 *   空闲态对涉及的全部 `contacts` 原子申请互斥租约，任意槽位已被占用即整体拒绝；
 * - 预览手操（`touchDown` / `touchMove` / `touchUp`）：仅允许操作归属 `PREVIEW` 的槽位，绝不误抬/误移 `TOOL` 或 `AUTOMATION` 槽位；
 * - 记录预览租约拒绝计数与最近拒绝原因，避免 `display.json` 出现遥测全 0 盲区；
 * - `cancelTouches` / `startRun` 前置清理会调用 [releaseAll] 吊销全部旧租约。
 */
class InputLeaseManager(
    private val isAutomationRunning: () -> Boolean,
) {
    private var nextLeaseId: Long = 1L
    private val contactLeases = LinkedHashMap<Int, InputLeaseToken>()
    private var previewRejectedCount: Long = 0L
    private var previewLastRejectionReason: String? = null

    @Synchronized
    fun tryAcquireAutomationContact(contact: Int): InputLeaseToken? {
        val existing = contactLeases[contact]
        if (existing != null && existing.owner != InputLeaseOwner.AUTOMATION) {
            return null
        }
        val token = InputLeaseToken(
            leaseId = nextLeaseId++,
            owner = InputLeaseOwner.AUTOMATION,
            contacts = setOf(contact),
        )
        contactLeases[contact] = token
        return token
    }

    @Synchronized
    fun releaseAutomationContact(contact: Int): Boolean {
        val existing = contactLeases[contact] ?: return false
        if (existing.owner != InputLeaseOwner.AUTOMATION) return false
        contactLeases.remove(contact)
        return true
    }

    @Synchronized
    fun tryAcquirePreviewContact(contact: Int): InputLeaseToken? {
        val existing = contactLeases[contact]
        if (existing != null && existing.owner != InputLeaseOwner.PREVIEW) {
            previewRejectedCount += 1L
            previewLastRejectionReason = "lease_occupied_by_${existing.owner.name.lowercase()}_contact_$contact"
            return null
        }
        val token = InputLeaseToken(
            leaseId = nextLeaseId++,
            owner = InputLeaseOwner.PREVIEW,
            contacts = setOf(contact),
        )
        contactLeases[contact] = token
        return token
    }

    @Synchronized
    fun canPreviewMove(contact: Int): Boolean =
        contactLeases[contact]?.owner == InputLeaseOwner.PREVIEW

    @Synchronized
    fun releasePreviewContact(contact: Int): Boolean {
        val existing = contactLeases[contact] ?: return false
        if (existing.owner != InputLeaseOwner.PREVIEW) return false
        contactLeases.remove(contact)
        return true
    }

    @Synchronized
    fun tryAcquireTool(contacts: Set<Int>): InputLeaseToken? {
        if (isAutomationRunning()) return null
        for (contact in contacts) {
            if (contact in contactLeases) {
                return null
            }
        }
        val token = InputLeaseToken(
            leaseId = nextLeaseId++,
            owner = InputLeaseOwner.TOOL,
            contacts = contacts.toSet(),
        )
        for (contact in token.contacts) {
            contactLeases[contact] = token
        }
        return token
    }

    /** 校验该租约是否依然有效且未被自动任务或 cancelTouches 吊销。 */
    @Synchronized
    fun isActive(token: InputLeaseToken): Boolean {
        if (token.owner == InputLeaseOwner.TOOL && isAutomationRunning()) return false
        if (token.contacts.isEmpty()) return true
        return token.contacts.all { contact -> contactLeases[contact]?.leaseId == token.leaseId }
    }

    @Synchronized
    fun release(token: InputLeaseToken?) {
        if (token == null) return
        for (contact in token.contacts) {
            if (contactLeases[contact]?.leaseId == token.leaseId) {
                contactLeases.remove(contact)
            }
        }
    }

    @Synchronized
    fun releaseByOwner(owner: InputLeaseOwner): Set<Int> {
        val removed = LinkedHashSet<Int>()
        val iterator = contactLeases.entries.iterator()
        while (iterator.hasNext()) {
            val (contact, token) = iterator.next()
            if (token.owner == owner) {
                removed += contact
                iterator.remove()
            }
        }
        return removed
    }

    @Synchronized
    fun releaseAll(): Set<Int> {
        if (contactLeases.isEmpty()) return emptySet()
        val removed = LinkedHashSet(contactLeases.keys)
        contactLeases.clear()
        return removed
    }

    @Synchronized
    fun hasActiveNonAutomationLeases(): Boolean =
        contactLeases.values.any { it.owner != InputLeaseOwner.AUTOMATION }

    @Synchronized
    fun activeContactCount(owner: InputLeaseOwner): Int =
        contactLeases.values.count { it.owner == owner }

    @Synchronized
    fun activeOwnerOf(contact: Int): InputLeaseOwner? =
        contactLeases[contact]?.owner

    @Synchronized
    fun previewTouchRejectedByLeaseCount(): Long = previewRejectedCount

    @Synchronized
    fun previewTouchLastRejectionReason(): String? = previewLastRejectionReason
}
