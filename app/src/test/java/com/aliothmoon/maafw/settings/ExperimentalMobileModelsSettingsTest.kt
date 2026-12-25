package com.aliothmoon.maafw.settings

import androidx.datastore.core.DataStore
import androidx.datastore.preferences.core.PreferenceDataStoreFactory
import androidx.datastore.preferences.core.Preferences
import androidx.datastore.preferences.core.edit
import androidx.datastore.preferences.core.emptyPreferences
import androidx.datastore.preferences.core.mutablePreferencesOf
import com.aliothmoon.maafw.domain.AgentDefinition
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.remote.canReuseLoadedAgents
import com.aliothmoon.maafw.runner.AgentPayload
import com.aliothmoon.maafw.runner.InferenceEp
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.runner.RunPlan
import com.aliothmoon.maafw.runner.resolveEffectivePiEnv
import java.io.File
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class ExperimentalMobileModelsSettingsTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun `experimentalMobileModels strictly defaults to false and is excluded from portable export`() {
        val defaults = AppSettings()
        assertFalse(defaults.experimentalMobileModels)
        assertFalse(AppSettingsSchema.Defaults.experimentalMobileModels)

        val portableKeys = AppSettingsManager.portableSettingKeyNames()
        assertFalse(
            "experimentalMobileModels is hardware/experimental and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.experimentalMobileModels.name in portableKeys,
        )
    }

    @Test
    fun `experimentalMobileModels persists cleanly in Preferences DataStore via AppSettingsSchema`() = runTest {
        // 1. 验证真实磁盘 Protobuf 落盘与二次重启冷读回放（独立文件规避 Windows JVM File.renameTo 覆盖已知限制）
        val storeFile = File(tempFolder.newFolder("ds"), "app_settings.preferences_pb")
        val diskStore = PreferenceDataStoreFactory.create(
            scope = backgroundScope,
            produceFile = { storeFile },
        )
        with(AppSettingsSchema) {
            assertFalse(diskStore.flow.first().experimentalMobileModels)
            diskStore.edit { prefs ->
                prefs[experimentalMobileModels] = true
            }
            assertTrue(diskStore.flow.first().experimentalMobileModels)
            assertTrue("Preferences pb file must be persisted on disk", storeFile.isFile && storeFile.length() > 0L)
        }

        // 2. 验证 AppSettingsSchema 在同一 DataStore 实例上的 false -> true -> false 完整往返读写
        val inMemoryStore = object : DataStore<Preferences> {
            private val state = MutableStateFlow<Preferences>(emptyPreferences())
            override val data: Flow<Preferences> = state
            override suspend fun updateData(transform: suspend (t: Preferences) -> Preferences): Preferences {
                val updated = transform(state.value)
                state.value = updated
                return updated
            }
        }
        with(AppSettingsSchema) {
            assertFalse(inMemoryStore.flow.first().experimentalMobileModels)
            inMemoryStore.edit { prefs -> prefs[experimentalMobileModels] = true }
            assertTrue(inMemoryStore.flow.first().experimentalMobileModels)
            inMemoryStore.edit { prefs -> prefs[experimentalMobileModels] = false }
            assertFalse(inMemoryStore.flow.first().experimentalMobileModels)

            val rawTrue = mutablePreferencesOf(experimentalMobileModels to true).toAppSettings()
            assertTrue(rawTrue.experimentalMobileModels)
            val rawFalse = mutablePreferencesOf(experimentalMobileModels to false).toAppSettings()
            assertFalse(rawFalse.experimentalMobileModels)
        }
    }

    @Test
    fun `PETIT_EXPERIMENTAL_MOBILE_MODELS propagates across all backends and invalidates env equality`() {
        val piRoot = tempFolder.newFolder("pi")
        val mirroredRoot = tempFolder.newFolder("pi_mirror")
        val plan = RunPlan(
            projectName = "PetitMeow",
            projectVersion = "0.4.4",
            controller = ControllerDefinition(),
            resource = ResourceDefinition("default", listOf("./resource")),
            runConfigurationId = RunConfigurationId("cfg-mobile-exp"),
            tasks = emptyList(),
            agents = listOf(AgentDefinition("libpetit_agent.so", listOf("--mode", "default"))),
        )

        val defaultEnv = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
        )
        assertFalse(defaultEnv.containsKey(PetitAgentEnv.KEY_EXPERIMENTAL_MOBILE_MODELS))

        for (backend in listOf(RemoteBackend.SHIZUKU, RemoteBackend.ROOT, RemoteBackend.ACCESSIBILITY)) {
            val offEnv = PetitAgentEnv.build(
                backend = backend,
                runMode = RunMode.BACKGROUND,
                piRoot = piRoot,
                foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
                inferenceEp = InferenceEp.AUTO,
                experimentalMobileModels = false,
            )
            val onEnv = PetitAgentEnv.build(
                backend = backend,
                runMode = RunMode.BACKGROUND,
                piRoot = piRoot,
                foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
                inferenceEp = InferenceEp.AUTO,
                experimentalMobileModels = true,
            )
            assertEquals("0", offEnv[PetitAgentEnv.KEY_EXPERIMENTAL_MOBILE_MODELS])
            assertEquals("1", onEnv[PetitAgentEnv.KEY_EXPERIMENTAL_MOBILE_MODELS])
            assertNotEquals(offEnv, onEnv)
        }

        val effectiveOff = resolveEffectivePiEnv(
            plan = plan,
            backend = RemoteBackend.ROOT,
            runMode = RunMode.BACKGROUND,
            localPiRoot = piRoot,
            effectivePiRoot = mirroredRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
            inferenceEp = InferenceEp.AUTO,
            experimentalMobileModels = false,
        )
        val effectiveOn = resolveEffectivePiEnv(
            plan = plan,
            backend = RemoteBackend.ROOT,
            runMode = RunMode.BACKGROUND,
            localPiRoot = piRoot,
            effectivePiRoot = mirroredRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
            inferenceEp = InferenceEp.AUTO,
            experimentalMobileModels = true,
        )
        assertEquals("0", effectiveOff[PetitAgentEnv.KEY_EXPERIMENTAL_MOBILE_MODELS])
        assertEquals("1", effectiveOn[PetitAgentEnv.KEY_EXPERIMENTAL_MOBILE_MODELS])

        val agents = listOf(AgentPayload(childExec = "libpetit_agent.so", childArgs = listOf("--mode", "default")))
        val resultDir = File("/data/local/tmp/petit-run-results")
        assertFalse(
            "Toggling PETIT_EXPERIMENTAL_MOBILE_MODELS must invalidate MaaRunner agent reuse",
            canReuseLoadedAgents(
                loadedAgents = agents,
                requestedAgents = agents,
                loadedResultDir = resultDir,
                requestedResultDir = resultDir,
                loadedPiEnv = effectiveOff,
                requestedPiEnv = effectiveOn,
                activeCount = agents.size,
                allAlive = { true },
            ),
        )
    }

    @Test
    fun `fake gateway toggles experimentalMobileModels and resetAllDefaults restores false`() = runTest {
        val gateway = FakeAppSettingsGateway()
        assertFalse(gateway.experimentalMobileModels.value)

        gateway.setExperimentalMobileModels(true)
        assertTrue(gateway.experimentalMobileModels.value)

        gateway.resetAllDefaults()
        assertFalse(gateway.experimentalMobileModels.value)
    }
}
