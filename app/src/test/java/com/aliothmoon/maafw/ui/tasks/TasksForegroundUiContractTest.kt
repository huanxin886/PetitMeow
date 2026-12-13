package com.aliothmoon.maafw.ui.tasks

import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.privileged.RemoteAccessState
import com.aliothmoon.maafw.privileged.WatchdogState
import com.aliothmoon.maafw.runner.RunnerPhase
import com.aliothmoon.maafw.runner.RunnerState
import com.aliothmoon.maafw.session.SessionUiState
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

class TasksForegroundUiContractTest {

    @Test
    fun `migrate to primary button is only enabled for idle privileged backend with active virtual display app`() {
        val readyState = SessionUiState(
            runMode = RunMode.BACKGROUND,
            remoteAccess = RemoteAccessState(configuredBackend = RemoteBackend.SHIZUKU),
            privilegedService = PrivilegedServiceState.Connected,
            runner = RunnerState(phase = RunnerPhase.Idle),
            watchdogState = WatchdogState.READY,
        )
        assertTrue(canShowMigrateToPrimaryButton(readyState))
        assertTrue(
            canShowMigrateToPrimaryButton(
                readyState.copy(remoteAccess = RemoteAccessState(configuredBackend = RemoteBackend.ROOT)),
            ),
        )
        // 仅切换为前台模式后，只要虚拟屏游戏仍存活且空闲，仍允许一键迁回主屏手操
        assertTrue(canShowMigrateToPrimaryButton(readyState.copy(runMode = RunMode.FOREGROUND)))

        // 后台任务运行中绝不允许触碰 Display #0
        assertFalse(canShowMigrateToPrimaryButton(readyState.copy(runner = RunnerState(phase = RunnerPhase.Running))))
        assertFalse(canShowMigrateToPrimaryButton(readyState.copy(runner = RunnerState(phase = RunnerPhase.Preparing))))
        // 无障碍后端或特权未连接或无活跃画面均不显示
        assertFalse(
            canShowMigrateToPrimaryButton(
                readyState.copy(remoteAccess = RemoteAccessState(configuredBackend = RemoteBackend.ACCESSIBILITY)),
            ),
        )
        assertFalse(canShowMigrateToPrimaryButton(readyState.copy(privilegedService = PrivilegedServiceState.Disconnected)))
        assertFalse(canShowMigrateToPrimaryButton(readyState.copy(watchdogState = WatchdogState.IDLE)))
        assertFalse(canShowMigrateToPrimaryButton(readyState.copy(watchdogState = WatchdogState.APP_DIED)))
    }

    @Test
    fun `task start buttons no longer grey out or hard-block foreground mode`() {
        val barSrc = readTaskUiSource("TasksRunnerBar.kt")
        val sheetSrc = readTaskUiSource("Sheets.kt")
        val workspaceSrc = readTaskUiSource("TaskWorkspace.kt")

        assertFalse(barSrc.contains("foregroundBlocked"))
        assertFalse(sheetSrc.contains("foregroundBlocked"))
        assertFalse(workspaceSrc.contains("foregroundBlocked"))
    }

    private fun readTaskUiSource(fileName: String): String {
        val candidates = listOf(
            File("src/main/java/com/aliothmoon/maafw/ui/tasks/$fileName"),
            File("app/src/main/java/com/aliothmoon/maafw/ui/tasks/$fileName"),
        )
        val file = candidates.firstOrNull { it.isFile }
            ?: error("Cannot locate $fileName from cwd=${File(".").absolutePath}")
        return file.readText()
    }
}
