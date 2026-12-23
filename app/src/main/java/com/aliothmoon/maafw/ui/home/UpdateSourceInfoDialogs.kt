package com.aliothmoon.maafw.ui.home

import android.content.Context
import android.content.Intent
import android.os.Build
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Info
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.SpanStyle
import androidx.compose.ui.text.buildAnnotatedString
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.core.net.toUri
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.update.UpdateChannel
import timber.log.Timber

/**
 * GitHub 更新源说明弹窗（MAA 居中信息卡样式）：仅展示简介与直达对应通道的官网按钮，不暴露调试 URL。
 */
@Composable
internal fun GitHubInfoDialog(
    channel: UpdateChannel,
    repository: String? = null,
    onDismiss: () -> Unit,
) {
    val context = LocalContext.current
    val targetUrl = remember(channel, repository) {
        buildGitHubReleasesUrl(
            channel = channel,
            repository = repository.orEmpty(),
        )
    }
    SourceInfoAlertDialog(
        title = stringResource(R.string.home_about_github_title),
        onVisitOfficialSite = { openExternalUrl(context, targetUrl) },
        onDismiss = onDismiss,
    ) {
        Text(
            text = stringResource(R.string.home_about_github_body),
            style = MaterialTheme.typography.bodyMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            textAlign = TextAlign.Center,
            modifier = Modifier.fillMaxWidth(),
        )
    }
}

/**
 * Mirror酱 更新源说明弹窗（MAA 三段居中样式）：首段品牌名随语言资源自动定位并以主色高亮，
 * 底部按当前通道与安装包架构直达对应 Mirror酱 项目页。
 */
@Composable
internal fun MirrorChyanInfoDialog(
    channel: UpdateChannel,
    packageAbi: String = BuildConfig.MAFW_PACKAGE_ABI,
    supportedAbis: Array<String> = Build.SUPPORTED_ABIS,
    rid: String? = null,
    onDismiss: () -> Unit,
) {
    val context = LocalContext.current
    val targetUrl = remember(channel, packageAbi, supportedAbis, rid) {
        buildMirrorChyanProjectUrl(
            channel = channel,
            packageAbi = packageAbi,
            supportedAbis = supportedAbis,
            rid = rid.orEmpty(),
        )
    }
    val p1Text = stringResource(R.string.home_about_mirror_p1)
    val mirrorBrand = stringResource(R.string.settings_update_source_mirror)
    val primaryColor = MaterialTheme.colorScheme.primary
    val p1Highlighted = remember(p1Text, mirrorBrand, primaryColor) {
        buildAnnotatedString {
            append(p1Text)
            val start = p1Text.indexOf(mirrorBrand)
            if (start >= 0) {
                addStyle(
                    style = SpanStyle(
                        color = primaryColor,
                        fontWeight = FontWeight.Medium,
                    ),
                    start = start,
                    end = start + mirrorBrand.length,
                )
            }
        }
    }

    SourceInfoAlertDialog(
        title = stringResource(R.string.home_about_mirror_title),
        onVisitOfficialSite = { openExternalUrl(context, targetUrl) },
        onDismiss = onDismiss,
    ) {
        Text(
            text = p1Highlighted,
            style = MaterialTheme.typography.bodyMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            textAlign = TextAlign.Center,
            modifier = Modifier.fillMaxWidth(),
        )
        Text(
            text = stringResource(R.string.home_about_mirror_p2),
            style = MaterialTheme.typography.bodyMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            textAlign = TextAlign.Center,
            modifier = Modifier.fillMaxWidth(),
        )
        Text(
            text = stringResource(R.string.home_about_mirror_p3),
            style = MaterialTheme.typography.bodyMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            textAlign = TextAlign.Center,
            modifier = Modifier.fillMaxWidth(),
        )
    }
}

@Composable
private fun SourceInfoAlertDialog(
    title: String,
    onVisitOfficialSite: () -> Unit,
    onDismiss: () -> Unit,
    body: @Composable ColumnScope.() -> Unit,
) {
    OpaqueTheme {
        AlertDialog(
            onDismissRequest = onDismiss,
            icon = {
                Icon(
                    imageVector = Icons.Outlined.Info,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.primary,
                    modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                )
            },
            title = {
                Text(
                    text = title,
                    style = MaterialTheme.typography.titleLarge,
                    textAlign = TextAlign.Center,
                    modifier = Modifier.fillMaxWidth(),
                )
            },
            text = {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .verticalScroll(rememberScrollState()),
                    horizontalAlignment = Alignment.CenterHorizontally,
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
                    content = body,
                )
            },
            confirmButton = {
                Column(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalAlignment = Alignment.CenterHorizontally,
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    MaaButton(
                        onClick = onVisitOfficialSite,
                        modifier = Modifier.fillMaxWidth(),
                        colors = ButtonDefaults.buttonColors(
                            containerColor = MaterialTheme.colorScheme.primaryContainer,
                            contentColor = MaterialTheme.colorScheme.primary,
                        ),
                    ) {
                        Text(
                            text = stringResource(R.string.home_visit_official_site),
                            fontWeight = FontWeight.Medium,
                        )
                        Spacer(Modifier.width(MaaDesignTokens.Spacing.xs))
                        Icon(
                            imageVector = MaaIcons.ExternalLink,
                            contentDescription = null,
                            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                        )
                    }
                    TextButton(onClick = onDismiss) {
                        Text(
                            text = stringResource(R.string.common_close),
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                }
            },
        )
    }
}

private fun openExternalUrl(context: Context, url: String) {
    val intent = Intent(Intent.ACTION_VIEW, url.toUri())
        .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
    runCatching { context.startActivity(intent) }
        .onFailure { Timber.w(it, "No activity handles external url: %s", url) }
}
