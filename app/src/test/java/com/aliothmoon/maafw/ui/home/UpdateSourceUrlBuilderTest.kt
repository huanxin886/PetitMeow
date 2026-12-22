package com.aliothmoon.maafw.ui.home

import com.aliothmoon.maafw.update.UpdateChannel
import org.junit.Assert.assertEquals
import org.junit.Test

/**
 * 守住 Mirror酱 与 GitHub 官网外链的通道与 ABI 参数拼装规则：
 * - Mirror酱 按 `packageAbi` 优先、空白再回退 `supportedAbis.firstOrNull()` 映射 `arch`；
 * - `universal` / `all` / 空白均省略 `arch` 参数，避免误导通用包用户。
 */
class UpdateSourceUrlBuilderTest {

    @Test
    fun `MirrorChyan stable channel with arm64-v8a maps to arch arm64`() {
        val url = buildMirrorChyanProjectUrl(
            channel = UpdateChannel.STABLE,
            packageAbi = "arm64-v8a",
            supportedAbis = arrayOf("x86_64"),
        )

        assertEquals(
            "https://mirrorchyan.com/zh/projects?rid=PetitMeow&channel=stable&os=android&arch=arm64",
            url,
        )
    }

    @Test
    fun `MirrorChyan beta channel with x86_64 maps to arch amd64`() {
        val url = buildMirrorChyanProjectUrl(
            channel = UpdateChannel.BETA,
            packageAbi = "x86_64",
            supportedAbis = arrayOf("arm64-v8a"),
        )

        assertEquals(
            "https://mirrorchyan.com/zh/projects?rid=PetitMeow&channel=beta&os=android&arch=amd64",
            url,
        )
    }

    @Test
    fun `MirrorChyan armeabi-v7a maps to arch arm`() {
        val url = buildMirrorChyanProjectUrl(
            channel = UpdateChannel.STABLE,
            packageAbi = "armeabi-v7a",
            supportedAbis = emptyArray(),
        )

        assertEquals(
            "https://mirrorchyan.com/zh/projects?rid=PetitMeow&channel=stable&os=android&arch=arm",
            url,
        )
    }

    @Test
    fun `MirrorChyan universal and all omit arch without falling back to supportedAbis`() {
        val universalUrl = buildMirrorChyanProjectUrl(
            channel = UpdateChannel.STABLE,
            packageAbi = "universal",
            supportedAbis = arrayOf("arm64-v8a"),
        )
        val allUrl = buildMirrorChyanProjectUrl(
            channel = UpdateChannel.BETA,
            packageAbi = "all",
            supportedAbis = arrayOf("x86_64"),
        )

        assertEquals(
            "https://mirrorchyan.com/zh/projects?rid=PetitMeow&channel=stable&os=android",
            universalUrl,
        )
        assertEquals(
            "https://mirrorchyan.com/zh/projects?rid=PetitMeow&channel=beta&os=android",
            allUrl,
        )
    }

    @Test
    fun `MirrorChyan blank packageAbi falls back to first non-blank supportedAbi`() {
        val arm64Fallback = buildMirrorChyanProjectUrl(
            channel = UpdateChannel.STABLE,
            packageAbi = "",
            supportedAbis = arrayOf("arm64-v8a", "armeabi-v7a"),
        )
        val x86Fallback = buildMirrorChyanProjectUrl(
            channel = UpdateChannel.BETA,
            packageAbi = "   ",
            supportedAbis = arrayOf("", "x86_64"),
        )
        val noAbiFallback = buildMirrorChyanProjectUrl(
            channel = UpdateChannel.STABLE,
            packageAbi = "",
            supportedAbis = emptyArray(),
        )

        assertEquals(
            "https://mirrorchyan.com/zh/projects?rid=PetitMeow&channel=stable&os=android&arch=arm64",
            arm64Fallback,
        )
        assertEquals(
            "https://mirrorchyan.com/zh/projects?rid=PetitMeow&channel=beta&os=android&arch=amd64",
            x86Fallback,
        )
        assertEquals(
            "https://mirrorchyan.com/zh/projects?rid=PetitMeow&channel=stable&os=android",
            noAbiFallback,
        )
    }

    @Test
    fun `GitHub releases url switches between latest and all releases by channel`() {
        assertEquals(
            "https://github.com/huanxin886/PetitMeow/releases/latest",
            buildGitHubReleasesUrl(UpdateChannel.STABLE),
        )
        assertEquals(
            "https://github.com/huanxin886/PetitMeow/releases",
            buildGitHubReleasesUrl(UpdateChannel.BETA),
        )
    }

    @Test
    fun `GitHub releases url supports custom repository and blanks fallback to default`() {
        assertEquals(
            "https://github.com/custom-org/custom-repo/releases/latest",
            buildGitHubReleasesUrl(UpdateChannel.STABLE, "/custom-org/custom-repo/"),
        )
        assertEquals(
            "https://github.com/huanxin886/PetitMeow/releases",
            buildGitHubReleasesUrl(UpdateChannel.BETA, "   "),
        )
    }
}
