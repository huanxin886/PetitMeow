package com.aliothmoon.maafw.util

import android.content.Context
import android.content.pm.ApplicationInfo
import io.mockk.every
import io.mockk.mockk
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class AbiCompatibilityTest {

    @get:Rule
    val tmp = TemporaryFolder()

    private fun makeFakeApk(entries: List<String>): String {
        val apk = tmp.newFile("test-${System.nanoTime()}.apk")
        ZipOutputStream(apk.outputStream()).use { zos ->
            for (e in entries) {
                zos.putNextEntry(ZipEntry(e))
                zos.write(byteArrayOf(0x7F, 'E'.code.toByte(), 'L'.code.toByte(), 'F'.code.toByte()))
                zos.closeEntry()
            }
        }
        return apk.absolutePath
    }

    private fun mockContext(pkg: String, apkPath: String): Context {
        val appInfo = ApplicationInfo().apply {
            sourceDir = apkPath
            nativeLibraryDir = "/data/app/$pkg/lib/arm64"
        }
        return mockk<Context> {
            every { packageName } returns pkg
            every { applicationInfo } returns appInfo
        }
    }

    @Test
    fun `warns when x86_64 emulator runs io package without x86_64 native libs`() {
        val apk = makeFakeApk(listOf("lib/arm64-v8a/liblauncher.so", "lib/arm64-v8a/libbridge.so"))
        val ctx = mockContext("io.github.huanxin886.petitmeow", apk)
        val res = AbiCompatibility.detectMissingX8664ForIoApp(
            context = ctx,
            supportedAbis = arrayOf("x86_64", "x86", "arm64-v8a"),
            declaredPackageAbi = "arm64-v8a",
        )
        assertNotNull(res)
        assertEquals("x86_64", res?.devicePrimaryAbi)
        assertEquals("arm64-v8a", res?.packageAbi)
    }

    @Test
    fun `does not warn when universal or x86_64 apk includes x86_64 native libs`() {
        val apk = makeFakeApk(
            listOf(
                "lib/arm64-v8a/liblauncher.so",
                "lib/x86_64/liblauncher.so",
                "lib/x86_64/libbridge.so",
            ),
        )
        val ctx = mockContext("io.github.huanxin886.petitmeow", apk)
        val res = AbiCompatibility.detectMissingX8664ForIoApp(
            context = ctx,
            supportedAbis = arrayOf("x86_64", "arm64-v8a"),
            declaredPackageAbi = "",
        )
        assertNull(res)
    }

    @Test
    fun `does not warn on native arm64 phone`() {
        val apk = makeFakeApk(listOf("lib/arm64-v8a/liblauncher.so", "lib/arm64-v8a/libbridge.so"))
        val ctx = mockContext("io.github.huanxin886.petitmeow", apk)
        val res = AbiCompatibility.detectMissingX8664ForIoApp(
            context = ctx,
            supportedAbis = arrayOf("arm64-v8a", "armeabi-v7a"),
            declaredPackageAbi = "arm64-v8a",
        )
        assertNull(res)
    }
}
