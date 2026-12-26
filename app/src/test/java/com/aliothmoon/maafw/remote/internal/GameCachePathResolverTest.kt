package com.aliothmoon.maafw.remote.internal

import com.aliothmoon.maafw.config.GameServerPackageResolver
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.runner.RuntimeTaskPayload
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import kotlinx.serialization.json.putJsonObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * 回归验证 [GameCachePathResolver] 在 Shizuku (uid=2000) 与 Root (uid=0) 双通道下，
 * 对多用户（含主用户 0 与分身 999）、外置存储卷、包名优先级与异常降级的确定性行为。
 */
class GameCachePathResolverTest {

    private class FakeProbeGateway(
        private val uid: Int = 2000,
        private val callerUid: Int = 0,
        private val shellOutputs: Map<String, RemoteUtils.ShellExecResult> = emptyMap(),
        private val envVars: Map<String, String> = emptyMap(),
        private val probes: Map<String, GameCachePathResolver.CacheDirProbe> = emptyMap(),
        private val installedFallback: Set<Pair<String, Int>> = emptySet(),
    ) : GameCachePathResolver.ProbeGateway {
        override fun processUid(): Int = uid
        override fun callerUserId(): Int = callerUid
        override fun shellExecOutput(command: String, timeoutMs: Long): RemoteUtils.ShellExecResult =
            shellOutputs[command] ?: RemoteUtils.ShellExecResult(-1, "")

        override fun env(name: String): String? = envVars[name]
        override fun probeCacheDir(path: String): GameCachePathResolver.CacheDirProbe =
            probes[path] ?: GameCachePathResolver.CacheDirProbe(false, false, 0L)

        override fun isPackageInstalledFallback(packageName: String, userId: Int): Boolean =
            (packageName to userId) in installedFallback
    }

    @Test
    fun `parseUsersOutput 解析主用户与分身且 running 用户优先`() {
        val out = """
            Users:
                UserInfo{10:WorkProfile:30}
                UserInfo{0:Owner:c13} running
                UserInfo{999:MultiApp:4001010} running
                UserInfo{0:Owner:c13} running
        """.trimIndent()
        assertEquals(listOf(0, 999, 10), GameCachePathResolver.parseUsersOutput(out))
        assertEquals(emptyList<Int>(), GameCachePathResolver.parseUsersOutput(""))
        assertEquals(emptyList<Int>(), GameCachePathResolver.parseUsersOutput("malformed output"))
    }

    @Test
    fun `parseVolumesOutput 精确提取 mounted 的 emulated 与 public 卷并拦截异常 UUID`() {
        val out = """
            private mounted null
            emulated;0 mounted null
            emulated;999 mounted null
            public:179,65 mounted 1A2B-3C4D
            public:8,1 unmounted 5E6F-7A8B
            public:9,1 mounted ../evil
            public:9,2 mounted null
        """.trimIndent()
        val vols = GameCachePathResolver.parseVolumesOutput(out)
        assertEquals(3, vols.size)
        assertEquals("/storage/emulated/0", vols[0].storageRoot)
        assertEquals(0, vols[0].userId)
        assertFalse(vols[0].isPublic)

        assertEquals("/storage/emulated/999", vols[1].storageRoot)
        assertEquals(999, vols[1].userId)
        assertFalse(vols[1].isPublic)

        assertEquals("/storage/1A2B-3C4D", vols[2].storageRoot)
        assertNull(vols[2].userId)
        assertTrue(vols[2].isPublic)
    }

    @Test
    fun `parseInstalledUsersFromDumpsys 兼容单行与多行并过滤未安装用户`() {
        val out = """
            Packages:
              Package [com.miHoYo.Planet.bilibili] (abc123):
                User 0: ceDataInode=100 installed=false hidden=false
                User 10: ceDataInode=200
                  installed=true hidden=false
                User 999: ceDataInode=300 installed=true hidden=false suspended=false
        """.trimIndent()
        assertEquals(listOf(10, 999), GameCachePathResolver.parseInstalledUsersFromDumpsys(out))
        assertEquals(emptyList<Int>(), GameCachePathResolver.parseInstalledUsersFromDumpsys("no user lines"))
    }

    @Test
    fun `buildCandidateCacheDirs 按 Shizuku 与 Root 身份自适应构造并去重`() {
        val volumes = listOf(
            GameCachePathResolver.MountedVolume("/storage/emulated/999", userId = 999),
            GameCachePathResolver.MountedVolume("/storage/1A2B-3C4D", userId = null, isPublic = true),
        )
        val pkg = GameServerPackageResolver.BILIBILI_GAME_PACKAGE

        val shizukuDirs = GameCachePathResolver.buildCandidateCacheDirs(
            packageName = pkg,
            userIds = listOf(999),
            mountedVolumes = volumes,
            processUid = 2000,
            androidStorageEnv = "/storage",
            externalStorageEnv = "/sdcard",
        ).map { it.path }

        assertEquals(
            listOf(
                "/storage/emulated/999/Android/data/$pkg/files",
                "/storage/1A2B-3C4D/Android/data/$pkg/files",
            ),
            shizukuDirs,
        )
        assertFalse("Shizuku uid=2000 must not probe /data/media", shizukuDirs.any { it.startsWith("/data/media") })
        assertFalse("userId=999 must not mix primary /sdcard", shizukuDirs.any { it.startsWith("/sdcard") })

        val rootDirs = GameCachePathResolver.buildCandidateCacheDirs(
            packageName = pkg,
            userIds = listOf(999, 0),
            mountedVolumes = volumes,
            processUid = 0,
            androidStorageEnv = "/storage",
            externalStorageEnv = "/sdcard",
        ).map { it.path }

        assertTrue(rootDirs.contains("/data/media/999/Android/data/$pkg/files"))
        assertTrue(rootDirs.contains("/data/user/999/$pkg/files"))
        assertTrue(rootDirs.contains("/sdcard/Android/data/$pkg/files"))
        assertTrue(rootDirs.contains("/storage/self/primary/Android/data/$pkg/files"))
        assertTrue(rootDirs.contains("/data/media/0/Android/data/$pkg/files"))
        assertEquals(rootDirs.distinct().size, rootDirs.size)
    }

    @Test
    fun `resolveWithGateway 在 Shizuku 多开分身与外置卷下优先双目录齐全且按 mtime 降序`() {
        val pkg = GameServerPackageResolver.BILIBILI_GAME_PACKAGE
        val emu999 = "/storage/emulated/999/Android/data/$pkg/files"
        val pubVol = "/storage/SDCARD-99/Android/data/$pkg/files"
        val gateway = FakeProbeGateway(
            uid = 2000,
            callerUid = 999,
            shellOutputs = mapOf(
                "pm list users" to RemoteUtils.ShellExecResult(
                    0,
                    "Users:\n  UserInfo{0:Owner:c13} running\n  UserInfo{999:MultiApp:4001010} running\n",
                ),
                "am get-current-user" to RemoteUtils.ShellExecResult(0, "0\n"),
                "sm list-volumes all" to RemoteUtils.ShellExecResult(
                    0,
                    "emulated;0 mounted null\nemulated;999 mounted null\npublic:179,65 mounted SDCARD-99\n",
                ),
                "dumpsys package $pkg" to RemoteUtils.ShellExecResult(
                    0,
                    "  User 0: installed=false\n  User 999: installed=true\n",
                ),
            ),
            probes = mapOf(
                // emu999 仅有 Navmesh（mtime 更新）；pubVol 同时含 Navmesh+BlockTerrainInfo，应排在首位
                emu999 to GameCachePathResolver.CacheDirProbe(true, false, latestMtimeMs = 9_000L),
                pubVol to GameCachePathResolver.CacheDirProbe(true, true, latestMtimeMs = 5_000L),
            ),
        )

        val resolved = GameCachePathResolver.resolveWithGateway(
            watchdogPackage = null,
            configuredPackage = null,
            gateway = gateway,
        )
        assertEquals(pkg, resolved.packageName)
        assertEquals(999, resolved.userId)
        assertEquals(listOf(pubVol, emu999), resolved.cacheRoots)
    }

    @Test
    fun `resolveWithGateway 在 Root 通道与无权空输出下均按预期工作且零异常`() {
        val pkg = GameServerPackageResolver.GLOBAL_GAME_PACKAGE
        val rootMedia = "/data/media/10/Android/data/$pkg/files"
        val rootGateway = FakeProbeGateway(
            uid = 0,
            callerUid = 0,
            shellOutputs = mapOf(
                "pm list users" to RemoteUtils.ShellExecResult(
                    0,
                    "Users:\n  UserInfo{0:Owner:c13} running\n  UserInfo{10:Sub:30} running\n",
                ),
                "am get-current-user" to RemoteUtils.ShellExecResult(0, "10\n"),
                "sm list-volumes all" to RemoteUtils.ShellExecResult(0, "emulated;10 mounted null\n"),
                "dumpsys package $pkg" to RemoteUtils.ShellExecResult(0, "  User 10: installed=true\n"),
            ),
            probes = mapOf(
                rootMedia to GameCachePathResolver.CacheDirProbe(true, true, latestMtimeMs = 12_345L),
            ),
        )
        val rootResolved = GameCachePathResolver.resolveWithGateway(
            watchdogPackage = "$pkg/com.unity3d.player.UnityPlayerActivity",
            configuredPackage = null,
            gateway = rootGateway,
        )
        assertEquals(pkg, rootResolved.packageName)
        assertEquals(10, rootResolved.userId)
        assertEquals(listOf(rootMedia), rootResolved.cacheRoots)

        // 全失败空网关：安全降级，绝不抛异常
        val emptyResolved = GameCachePathResolver.resolveWithGateway(
            watchdogPackage = null,
            configuredPackage = null,
            gateway = FakeProbeGateway(uid = 2000, callerUid = 0),
        )
        assertTrue(emptyResolved.cacheRoots.isEmpty())
        assertEquals(0, emptyResolved.userId)
    }

    @Test
    fun `extractConfiguredPackage 从 piEnv 与任务 override 提取合法包名并拦截非法注入`() {
        val task = RuntimeTaskPayload(
            taskName = "PetitStartApp",
            entry = "Start",
            pipelineOverrides = listOf(
                buildJsonObject {
                    putJsonObject("Start") {
                        put("package", "com.HoYoverse.Planet/com.unity3d.player.UnityPlayerActivity")
                    }
                },
            ),
        )
        assertEquals(
            "com.HoYoverse.Planet",
            GameCachePathResolver.extractConfiguredPackage(emptyMap(), listOf(task)),
        )
        assertEquals(
            "com.miHoYo.Planet.bilibili",
            GameCachePathResolver.extractConfiguredPackage(
                mapOf(PetitAgentEnv.KEY_GAME_PACKAGE to "com.miHoYo.Planet.bilibili"),
                listOf(task),
            ),
        )
        assertFalse(GameCachePathResolver.isValidPackageName("com.miHoYo.Planet;id"))
        assertFalse(GameCachePathResolver.isValidPackageName("../evil.pkg"))
    }
}
