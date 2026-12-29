package com.aliothmoon.maafw.di

import com.aliothmoon.maafw.settings.AppSettingsGateway
import com.aliothmoon.maafw.update.GitHubReleasesApi
import com.aliothmoon.maafw.update.GitHubUpdateClient
import com.aliothmoon.maafw.update.HotfixUpdateService
import com.aliothmoon.maafw.update.MirrorChyanLatestApi
import com.aliothmoon.maafw.update.MirrorChyanUpdateClient
import com.aliothmoon.maafw.update.ModelHotfixUpdateService
import com.aliothmoon.maafw.update.OkHttpUpdateDownloader
import com.aliothmoon.maafw.update.UpdateService
import org.koin.dsl.module

val updateModule = module {
    single { MirrorChyanLatestApi(get()) }
    single {
        // 保持 Koin 惰性解析边界：不在构造期急切拉起依赖 androidContext 的 AppSettingsManager，
        // 仅在真正发起 GitHub API 请求时按需读取当前可选 Token。
        GitHubReleasesApi(
            helper = get(),
            tokenProvider = { get<AppSettingsGateway>().githubToken.value },
        )
    }
    single { MirrorChyanUpdateClient(get()) }
    single { GitHubUpdateClient(get(), get<MirrorChyanUpdateClient>()::latestRelease) }
    single {
        UpdateService(
            clients = listOf(
                get<MirrorChyanUpdateClient>(),
                get<GitHubUpdateClient>(),
            ),
        )
    }
    single { OkHttpUpdateDownloader(get()) }
    single {
        HotfixUpdateService(
            helper = get(),
            githubApi = get(),
            downloader = get(),
        )
    }
    single {
        ModelHotfixUpdateService(
            helper = get(),
            githubApi = get(),
            downloader = get(),
        )
    }
}
