package com.aliothmoon.maafw.project

import okhttp3.HttpUrl.Companion.toHttpUrlOrNull
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * PI `description` 里的 URL 只允许公网 HTTPS
 *
 * 回归 v0.3.2 的 Low：description 可写成任意 URL，UI 懒加载时直接抓取，
 * 于是第三方资源包能当 SSRF 跳板去打路由/NAS 内网面板，响应还会渲染在正文里。
 */
class DescriptionUrlGuardTest {

    private fun allowed(url: String): Boolean =
        url.toHttpUrlOrNull()?.isPublicHttps() ?: false

    @Test
    fun `public https passes`() {
        assertTrue(allowed("https://example.com/a/b"))
        assertTrue(allowed("https://raw.githubusercontent.com/x/y.md"))
        assertTrue(allowed("https://1.1.1.1/"))
    }

    @Test
    fun `plain http is rejected`() {
        assertFalse(allowed("http://example.com/a"))
    }

    @Test
    fun `loopback and mdns are rejected`() {
        assertFalse(allowed("https://localhost/x"))
        assertFalse(allowed("https://nas.local/x"))
        assertFalse(allowed("https://router.internal/x"))
        assertFalse(allowed("https://127.0.0.1/x"))
        assertFalse(allowed("https://[::1]/x"))
    }

    @Test
    fun `private and reserved ipv4 ranges are rejected`() {
        assertFalse(allowed("https://10.0.0.1/"))
        assertFalse(allowed("https://172.16.0.1/"))
        assertFalse(allowed("https://172.31.255.255/"))
        assertFalse(allowed("https://192.168.1.1/"))
        assertFalse(allowed("https://169.254.169.254/latest/meta-data"))
        assertFalse(allowed("https://100.64.0.1/"))
        assertFalse(allowed("https://0.0.0.0/"))
    }

    @Test
    fun `public addresses adjacent to private ranges still pass`() {
        assertTrue(allowed("https://172.15.0.1/"))
        assertTrue(allowed("https://172.32.0.1/"))
        assertTrue(allowed("https://11.0.0.1/"))
        assertTrue(allowed("https://100.63.0.1/"))
        assertTrue(allowed("https://100.128.0.1/"))
    }
}
