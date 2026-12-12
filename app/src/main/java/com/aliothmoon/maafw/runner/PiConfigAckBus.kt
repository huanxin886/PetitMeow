package com.aliothmoon.maafw.runner

import io.github.huanxin886.petitmeow.core.pi.PiConfigAck
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import io.github.huanxin886.petitmeow.core.pi.PiRunConfigStamp
import java.util.concurrent.ConcurrentHashMap

/**
 * In-process bridge routing machine `@@PETIT:CONFIG_ACK@@` stdout lines from [RunLogComposer]
 * to the active run's [SqliteRunTelemetryHook] without coupling [RunLogComposer] to coroutines or SQLite.
 */
object PiConfigAckBus {

    private data class SessionRegistration(
        val stampsByTask: Map<String, PiRunConfigStamp>,
        val onAck: (PiRunConfigStamp, PiConfigAck) -> Unit,
    )

    private val sessions = ConcurrentHashMap<String, SessionRegistration>()

    fun registerSession(
        sessionId: String,
        stamps: List<PiRunConfigStamp>,
        onAck: (PiRunConfigStamp, PiConfigAck) -> Unit,
    ) {
        if (stamps.isEmpty()) return
        sessions[sessionId] = SessionRegistration(
            stampsByTask = stamps.associateBy { it.taskName },
            onAck = onAck,
        )
    }

    fun unregisterSession(sessionId: String) {
        sessions.remove(sessionId)
    }

    /**
     * Intercepts a single agent stdout line; returns true if the line is a `@@PETIT:CONFIG_ACK@@`
     * machine protocol message (so user-facing UI logs never display raw ack JSON).
     */
    fun onAckLine(line: String): Boolean {
        if (!PiPipelineDeepMerger.isConfigAckLine(line)) return false
        val ack = PiPipelineDeepMerger.parseConfigAckLine(line) ?: return true
        val reg = sessions[ack.sessionId] ?: return true
        val stamp = reg.stampsByTask[ack.taskName] ?: return true
        reg.onAck(stamp, ack)
        return true
    }
}
