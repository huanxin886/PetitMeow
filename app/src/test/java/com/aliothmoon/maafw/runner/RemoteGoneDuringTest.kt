package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * `MaaFrameworkRunnerPort.remoteGone` 的判定
 *
 * 回归 v0.3.2 的 P0：`Error` 态被漏判，运行中一次失败重绑就能让 phase 永久停在 Running，
 * UI 全灰、前台服务不退、收尾永不执行。
 */
class RemoteGoneDuringTest {

    @Test
    fun `error state counts as gone while running or stopping`() {
        assertTrue(remoteGoneDuring(PrivilegedServiceState.Error, RunnerPhase.Running))
        assertTrue(remoteGoneDuring(PrivilegedServiceState.Error, RunnerPhase.Stopping))
    }

    @Test
    fun `error or connecting during preparing is not treated as gone`() {
        // start 自己在连，换后端会先 unbind 再重绑，这时收回执行态会投出孤儿轮
        assertFalse(remoteGoneDuring(PrivilegedServiceState.Error, RunnerPhase.Preparing))
        assertFalse(remoteGoneDuring(PrivilegedServiceState.Connecting, RunnerPhase.Preparing))
    }

    @Test
    fun `died always counts as gone`() {
        assertTrue(remoteGoneDuring(PrivilegedServiceState.Died, RunnerPhase.Idle))
        assertTrue(remoteGoneDuring(PrivilegedServiceState.Died, RunnerPhase.Preparing))
    }

    @Test
    fun `connected is never gone`() {
        assertFalse(remoteGoneDuring(PrivilegedServiceState.Connected, RunnerPhase.Running))
        assertFalse(remoteGoneDuring(PrivilegedServiceState.Connected, RunnerPhase.Idle))
    }
}
