package com.aliothmoon.maafw.notification.provider

import android.content.Context
import android.content.pm.ApplicationInfo
import android.content.pm.PackageManager
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.notification.NotificationImage
import com.aliothmoon.maafw.notification.NotificationKind
import com.aliothmoon.maafw.notification.NotificationLogLine
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.runner.RunLogKind
import io.mockk.coEvery
import io.mockk.coVerify
import io.mockk.every
import io.mockk.mockk
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File
import java.time.LocalDateTime

class SmtpProviderTest {

    private val rawTemplate: String by lazy {
        val candidates = listOf(
            File("src/main/res/raw/smtp_email_template.html"),
            File("app/src/main/res/raw/smtp_email_template.html"),
        )
        candidates.first { it.isFile }.readText(Charsets.UTF_8)
    }

    private fun provider(appLabel: String = "PetitMeow"): SmtpProvider {
        val pm = mockk<PackageManager>()
        val appInfo = mockk<ApplicationInfo> {
            every { loadLabel(pm) } returns appLabel
        }
        val ctx = mockk<Context> {
            every { applicationContext } returns this
            every { applicationInfo } returns appInfo
            every { packageManager } returns pm
            every { resources } returns null
        }
        val renderText: (UiText) -> String = { text ->
            val res = text as UiText.Resource
            when (res.resId) {
                R.string.app_name -> "PetitMeow"
                R.string.notification_email_page_title -> "${res.args[0]} Notification"
                R.string.notification_email_subtitle -> "AUTOMATION NOTIFICATION"
                R.string.notification_email_hello -> "You have a new notification."
                R.string.notification_email_chip_notification -> "NOTIFICATION"
                R.string.notification_email_chip_task_complete -> "COMPLETED"
                R.string.notification_email_chip_task_error -> "ERROR"
                R.string.notification_email_footer_line_one -> "Configured in ${res.args[0]}."
                R.string.notification_email_footer_line_two -> "Do not reply."
                R.string.notification_email_external_notification -> "EXTERNAL NOTIFICATION"
                else -> error("unexpected resId=${res.resId}")
            }
        }
        return SmtpProvider(
            context = ctx,
            settingsManager = mockk<NotificationSettingsManager>(),
            renderText = renderText,
            templateProvider = { rawTemplate },
            clock = { LocalDateTime.of(2026, 12, 24, 9, 30) },
        )
    }

    @Test
    fun rendersLocalizedBrandFreeHtmlWithStatusChipAndLogs() {
        val smtp = provider("PetitMeow")
        val content = smtp.renderContent(
            body = "Summary <ok> & {title}",
            logs = listOf(
                NotificationLogLine("09:29:00", RunLogKind.Success, "All done"),
                NotificationLogLine("09:29:30", RunLogKind.Error, "Boom <err>"),
            ),
        )
        val html = smtp.buildHtmlBody("Task <1> {content}", content, NotificationKind.TASK_COMPLETE)

        assertTrue(html.contains("PetitMeow Notification"))
        assertTrue(html.contains("#1f883d"))
        assertTrue(html.contains("COMPLETED"))
        assertTrue(html.contains("2026-12-24 09:30"))
        assertTrue(html.contains("Task &lt;1&gt; {content}"))
        assertTrue(html.contains("Summary &lt;ok&gt; &amp; {title}"))
        assertTrue(html.contains("class='log-success'"))
        assertTrue(html.contains("class='log-error'"))
        assertFalse(html.contains("<ok>"))
        assertFalse(html.contains("<err>"))
        assertFalse(html.contains("{appLabel}"))
        assertFalse(html.contains("{chipText}"))
    }

    @Test
    fun errorKindsRenderRedStatusChip() {
        val smtp = provider()
        val errHtml = smtp.buildHtmlBody("Failed", "oops", NotificationKind.TASK_ERROR)
        val partialHtml = smtp.buildHtmlBody("Partial", "warn", NotificationKind.TASK_COMPLETE_WITH_ERRORS)

        assertTrue(errHtml.contains("#d1242f"))
        assertTrue(errHtml.contains("ERROR"))
        assertTrue(partialHtml.contains("#d1242f"))
    }

    @Test
    fun transientImageFailureRetriesWithoutImageOnce() = runBlocking {
        val settings = NotificationSettings(
            smtpServer = "smtp.example.com",
            smtpPort = "465",
            smtpUseSsl = "true",
            smtpFrom = "a@example.com",
            smtpTo = "b@example.com",
        )
        val mgr = mockk<NotificationSettingsManager> { coEvery { current() } returns settings }
        var attempts = 0
        val smtp = SmtpProvider(
            context = null,
            settingsManager = mgr,
            renderText = UiText::toString,
            transportSend = {
                attempts++
                if (attempts == 1) throw RuntimeException("attachment too large")
            },
        )

        val result = smtp.send("title", "body", NotificationImage(byteArrayOf(1, 2, 3)))

        assertEquals(NotificationSendResult.Success, result)
        assertEquals(2, attempts)
        coVerify(exactly = 1) { mgr.current() }
    }
}
