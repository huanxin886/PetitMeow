package com.aliothmoon.maafw.remote.internal

import com.aliothmoon.maafw.third.Ln
import com.aliothmoon.maafw.util.Rom
import io.mockk.clearStaticMockk
import io.mockk.every
import io.mockk.just
import io.mockk.mockkStatic
import io.mockk.runs
import io.mockk.unmockkStatic
import org.junit.After
import org.junit.AfterClass
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.BeforeClass
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

class TouchDisableModeGuardTest {

    @get:Rule
    val tempDir = TemporaryFolder()

    private lateinit var storeFile: File
    private lateinit var store: FileTouchDisableRestoreStore

    @Before
    fun setUp() {
        clearStaticMockk(Ln::class)
        every { Ln.i(any()) } just runs
        every { Ln.w(any()) } just runs
        every { Ln.e(any()) } just runs
        TouchDisableModeGuard.resetForTest()
        storeFile = File(tempDir.root, "recovery/touch_disable_restore.txt")
        store = FileTouchDisableRestoreStore { storeFile }
        TouchDisableModeGuard.restoreStore = store
    }

    @After
    fun tearDown() {
        TouchDisableModeGuard.resetForTest()
    }

    @Test
    fun `non MagicOS or EMUI ROMs are complete no-op`() {
        val fake = FakePort(stored = "1")
        TouchDisableModeGuard.port = fake

        val otherRoms = listOf(
            Rom("hyperos", "2.0"),
            Rom("miui", "V14"),
            Rom("coloros", "V14"),
            Rom("originos", "4"),
            Rom("oneui", "6.1"),
            Rom("other", ""),
        )
        for (rom in otherRoms) {
            val token = TouchDisableModeGuard.suppress(rom = rom)
            assertFalse(token.active)
            TouchDisableModeGuard.release(token)
        }

        assertTrue(fake.ops.isEmpty())
        assertFalse(storeFile.exists())
    }

    @Test
    fun `MagicOS HarmonyOS and EMUI persist restore store before mutating and restore`() {
        for (rom in listOf(Rom("magicos", "10.0"), Rom("harmonyos", "4.2.0"), Rom("emui", "10.1.0"))) {
            var persistedAtWrite: String? = null
            val fake = FakePort(
                stored = "1",
                onBeforeWrite = {
                    persistedAtWrite = store.readRestoreValue()
                },
            )
            TouchDisableModeGuard.port = fake
            val infos = mutableListOf<String>()
            val warns = mutableListOf<String>()

            val token = TouchDisableModeGuard.suppress(rom = rom, onInfo = infos::add, onWarn = warns::add)

            assertTrue("expected active token for $rom", token.active)
            assertEquals("1", persistedAtWrite)
            assertEquals("0", fake.stored)
            assertEquals("1", store.readRestoreValue())
            assertTrue(warns.isEmpty())
            assertTrue(infos.any { "suppressed (1->0 via binder)" in it })

            TouchDisableModeGuard.release(token, onInfo = infos::add, onWarn = warns::add)

            assertEquals("1", fake.stored)
            assertFalse(storeFile.exists())
            assertTrue(warns.isEmpty())
            assertTrue(infos.any { "restored (1 via binder)" in it })
        }
    }

    @Test
    fun `absent key is treated as default enabled and restores to one`() {
        val fake = FakePort(stored = null)
        TouchDisableModeGuard.port = fake
        val infos = mutableListOf<String>()

        val token = TouchDisableModeGuard.suppress(rom = MAGIC_OS, onInfo = infos::add)

        assertTrue(token.active)
        assertEquals("0", fake.stored)
        assertEquals("1", store.readRestoreValue())
        assertTrue(infos.any { "absent->1->0" in it })

        TouchDisableModeGuard.release(token, onInfo = infos::add)
        assertEquals("1", fake.stored)
        assertFalse(storeFile.exists())
    }

    @Test
    fun `already disabled skips write and store`() {
        val fake = FakePort(stored = "0")
        TouchDisableModeGuard.port = fake

        val token = TouchDisableModeGuard.suppress(rom = MAGIC_OS)

        assertFalse(token.active)
        assertEquals("0", fake.stored)
        assertTrue(fake.ops.none { it.startsWith("write:") })
        assertFalse(storeFile.exists())
    }

    @Test
    fun `unreadable on both backends skips with warning`() {
        val fake = FakePort(
            stored = "1",
            readUnavailable = setOf(TouchDisableBackend.BINDER, TouchDisableBackend.CMD),
        )
        TouchDisableModeGuard.port = fake
        val warns = mutableListOf<String>()

        val token = TouchDisableModeGuard.suppress(rom = MAGIC_OS, onWarn = warns::add)

        assertFalse(token.active)
        assertTrue(fake.ops.none { it.startsWith("write:") })
        assertFalse(storeFile.exists())
        assertTrue(warns.any { "unreadable" in it })
    }

    @Test
    fun `unexpected non-numeric value skips with warning`() {
        val fake = FakePort(stored = "unexpected")
        TouchDisableModeGuard.port = fake
        val warns = mutableListOf<String>()

        val token = TouchDisableModeGuard.suppress(rom = MAGIC_OS, onWarn = warns::add)

        assertFalse(token.active)
        assertTrue(fake.ops.none { it.startsWith("write:") })
        assertFalse(storeFile.exists())
        assertTrue(warns.any { "unexpected" in it })
    }

    @Test
    fun `inactive recovery store refuses to mutate system setting`() {
        TouchDisableModeGuard.restoreStore = object : TouchDisableRestoreStore {
            override fun isActive(): Boolean = false
            override fun readRestoreValue(): String? = null
            override fun writeRestoreValue(value: String?): Boolean = false
        }
        val fake = FakePort(stored = "1")
        TouchDisableModeGuard.port = fake
        val warns = mutableListOf<String>()

        val token = TouchDisableModeGuard.suppress(rom = MAGIC_OS, onWarn = warns::add)

        assertFalse(token.active)
        assertEquals("1", fake.stored)
        assertTrue(fake.ops.isEmpty())
        assertTrue(warns.any { "journal inactive" in it })
    }

    @Test
    fun `silent binder rejection falls back to cmd and prefers cmd on restore`() {
        val fake = FakePort(
            stored = "1",
            silentRejectWrite = setOf(TouchDisableBackend.BINDER),
        )
        TouchDisableModeGuard.port = fake
        val infos = mutableListOf<String>()

        val token = TouchDisableModeGuard.suppress(rom = MAGIC_OS, onInfo = infos::add)

        assertTrue(token.active)
        assertEquals("0", fake.stored)
        assertTrue(infos.any { "via cmd" in it })

        fake.ops.clear()
        TouchDisableModeGuard.release(token, onInfo = infos::add)

        assertEquals("1", fake.stored)
        assertEquals("write:cmd:1", fake.ops.first())
        assertFalse(storeFile.exists())
    }

    @Test
    fun `both backends failing clears store when value unchanged`() {
        val fake = FakePort(
            stored = "1",
            silentRejectWrite = setOf(TouchDisableBackend.BINDER),
            failWrite = setOf(TouchDisableBackend.CMD),
        )
        TouchDisableModeGuard.port = fake
        val warns = mutableListOf<String>()

        val token = TouchDisableModeGuard.suppress(rom = MAGIC_OS, onWarn = warns::add)

        assertFalse(token.active)
        assertEquals("1", fake.stored)
        assertFalse(storeFile.exists())
        assertTrue(warns.any { "suppress failed" in it })
    }

    @Test
    fun `restore failure retains store and emergency cleanup recovers`() {
        val fake = FakePort(stored = "1")
        TouchDisableModeGuard.port = fake
        val warns = mutableListOf<String>()

        val token = TouchDisableModeGuard.suppress(rom = MAGIC_OS, onWarn = warns::add)
        assertTrue(token.active)
        assertEquals("0", fake.stored)

        fake.failWrite = setOf(TouchDisableBackend.BINDER, TouchDisableBackend.CMD)
        TouchDisableModeGuard.release(token, onWarn = warns::add)

        assertEquals("0", fake.stored)
        assertEquals("1", store.readRestoreValue())
        assertTrue(warns.any { "restore failed" in it })

        fake.failWrite = emptySet()
        assertTrue(TouchDisableModeGuard.restoreIfNeeded())
        assertEquals("1", fake.stored)
        assertFalse(storeFile.exists())
    }

    @Test
    fun `unreadable readback while pending keeps restore store intact`() {
        val fake = FakePort(stored = "1")
        TouchDisableModeGuard.port = fake

        val first = TouchDisableModeGuard.suppress(rom = MAGIC_OS)
        fake.failWrite = setOf(TouchDisableBackend.BINDER, TouchDisableBackend.CMD)
        TouchDisableModeGuard.release(first)
        assertEquals("1", store.readRestoreValue())

        fake.readUnavailable = setOf(TouchDisableBackend.BINDER, TouchDisableBackend.CMD)
        val warns = mutableListOf<String>()
        val second = TouchDisableModeGuard.suppress(rom = MAGIC_OS, onWarn = warns::add)
        assertFalse(second.active)
        assertEquals("1", store.readRestoreValue())
        assertTrue(warns.any { "unreadable while pending" in it })

        fake.readUnavailable = emptySet()
        fake.failWrite = emptySet()
        assertTrue(TouchDisableModeGuard.restoreIfNeeded())
        assertEquals("1", fake.stored)
        assertNull(store.readRestoreValue())
    }

    @Test
    fun `restore failure reuses pending restore on subsequent suppress and recovers on release`() {
        val fake = FakePort(stored = "1")
        TouchDisableModeGuard.port = fake

        val first = TouchDisableModeGuard.suppress(rom = MAGIC_OS)
        assertTrue(first.active)
        fake.failWrite = setOf(TouchDisableBackend.BINDER, TouchDisableBackend.CMD)
        TouchDisableModeGuard.release(first)
        assertEquals("0", fake.stored)

        fake.failWrite = emptySet()
        val second = TouchDisableModeGuard.suppress(rom = MAGIC_OS)
        assertTrue(second.active)
        TouchDisableModeGuard.release(second)

        assertEquals("1", fake.stored)
        assertFalse(storeFile.exists())
    }

    @Test
    fun `reentrant suppress and double release restores exactly once`() {
        val fake = FakePort(stored = "1")
        TouchDisableModeGuard.port = fake

        val outer = TouchDisableModeGuard.suppress(rom = MAGIC_OS)
        val inner = TouchDisableModeGuard.suppress(rom = MAGIC_OS)
        assertTrue(outer.active)
        assertTrue(inner.active)
        assertEquals(1, fake.ops.count { it == "write:binder:0" })

        TouchDisableModeGuard.release(inner)
        TouchDisableModeGuard.release(inner)
        assertEquals("0", fake.stored)
        assertTrue(storeFile.exists())

        TouchDisableModeGuard.release(outer)
        TouchDisableModeGuard.release(outer)
        assertEquals("1", fake.stored)
        assertEquals(1, fake.ops.count { it == "write:binder:1" })
        assertFalse(storeFile.exists())
    }

    @Test
    fun `restoreStandalone works without in-memory state and is idempotent`() {
        val fake = FakePort(stored = "0")
        TouchDisableModeGuard.port = fake

        assertTrue(TouchDisableModeGuard.restoreStandalone("1"))
        assertEquals("1", fake.stored)

        fake.ops.clear()
        assertTrue(TouchDisableModeGuard.restoreStandalone("1"))
        assertTrue(fake.ops.none { it.startsWith("write:") })
        assertNull(store.readRestoreValue())
    }

    private class FakePort(
        var stored: String?,
        var readUnavailable: Set<TouchDisableBackend> = emptySet(),
        var failWrite: Set<TouchDisableBackend> = emptySet(),
        var silentRejectWrite: Set<TouchDisableBackend> = emptySet(),
        private val onBeforeWrite: (() -> Unit)? = null,
    ) : TouchDisableModePort {
        val ops = mutableListOf<String>()

        override fun read(backend: TouchDisableBackend): TouchDisableRead {
            ops += "read:${backend.label}"
            if (backend in readUnavailable) return TouchDisableRead.Unavailable
            val v = stored ?: return TouchDisableRead.Absent
            return TouchDisableRead.Value(v)
        }

        override fun write(backend: TouchDisableBackend, value: String): Boolean {
            ops += "write:${backend.label}:$value"
            onBeforeWrite?.invoke()
            if (backend in failWrite) return false
            if (backend in silentRejectWrite) return true
            stored = value
            return true
        }
    }

    companion object {
        private val MAGIC_OS = Rom("magicos", "10.0")

        @JvmStatic
        @BeforeClass
        fun mockStatics() = mockkStatic(Ln::class)

        @JvmStatic
        @AfterClass
        fun unmockStatics() = unmockkStatic(Ln::class)
    }
}
