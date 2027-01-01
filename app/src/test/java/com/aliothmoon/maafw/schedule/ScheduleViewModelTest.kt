package com.aliothmoon.maafw.schedule

import android.app.KeyguardManager
import android.content.Context
import androidx.lifecycle.viewModelScope
import com.aliothmoon.maafw.config.InMemoryUserConfigurationStore
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.privileged.FakePermissionGateway
import com.aliothmoon.maafw.privileged.SystemPermissionState
import com.aliothmoon.maafw.settings.FakeAppSettingsGateway
import io.mockk.every
import io.mockk.mockk
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.cancel
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.resetMain
import kotlinx.coroutines.test.runTest
import kotlinx.coroutines.test.setMain
import org.junit.After
import org.junit.Before
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class ScheduleViewModelTest {

    private val dispatcher = UnconfinedTestDispatcher()
    private val settings = FakeAppSettingsGateway()
    private val permissions = FakePermissionGateway()
    private val alarms = mockk<ScheduleAlarmManager>(relaxed = true) {
        every { canScheduleExact() } returns true
        every { hasExactAlarmToggle() } returns false
    }

    @Before
    fun setUp() {
        Dispatchers.setMain(dispatcher)
    }

    @After
    fun tearDown() {
        Dispatchers.resetMain()
    }

    private fun viewModel(): ScheduleViewModel {
        val store = mockk<ScheduleStrategyStore>(relaxed = true) {
            every { strategies } returns MutableStateFlow(emptyList())
        }
        val context = mockk<Context>(relaxed = true) {
            every { getSharedPreferences(any(), eq(Context.MODE_PRIVATE)) } returns mockk(relaxed = true)
            every { getSystemService(KeyguardManager::class.java) } returns mockk(relaxed = true)
        }
        return ScheduleViewModel(
            store = store,
            alarms = alarms,
            triggerLog = mockk(relaxed = true),
            configurationStore = InMemoryUserConfigurationStore(),
            permissionGateway = permissions,
            appSettings = settings,
            gestureStore = mockk {
                every { gesture } returns MutableStateFlow(null)
            },
            context = context,
        )
    }

    @Test
    fun `ui state follows the current run mode`() = runTest(dispatcher) {
        settings.runMode.value = RunMode.FOREGROUND
        val viewModel = viewModel()
        check(viewModel.uiState.first { it.rows.isEmpty() }.runMode == RunMode.FOREGROUND)
        viewModel.viewModelScope.cancel()
    }

    @Test
    fun `exact alarm granted by the privileged process clears the warning without a resume`() = runTest(dispatcher) {
        every { alarms.canScheduleExact() } returns false
        val viewModel = viewModel()
        check(!viewModel.uiState.first { it.rows.isEmpty() }.exactAlarmAllowed)

        every { alarms.canScheduleExact() } returns true
        permissions.systemPermissions.value = SystemPermissionState(exactAlarm = true)

        viewModel.uiState.first { it.exactAlarmAllowed }
        viewModel.viewModelScope.cancel()
    }
}
