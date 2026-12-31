package com.vibekey.f3.core.ota

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class OtaOnlineTest {
    private val sampleJson = """
        [
          {
            "tag_name": "v1.0.13",
            "name": "v1.0.13",
            "created_at": "2026-09-18T10:00:00+08:00",
            "body": "## 修复\n- **修复断连** `BLE`\n",
            "assets": [
              {"name": "vibekey-f3-v1.0.13.bin", "browser_download_url": "https://gitee.com/a/1.bin"},
              {"name": "notes.txt", "browser_download_url": "https://gitee.com/a/notes.txt"}
            ]
          },
          {
            "tag_name": "v1.2.2",
            "name": "v1.2.2",
            "published_at": "2026-12-20T08:00:00Z",
            "body": "新增触摸板自定义轨迹",
            "assets": [
              {"name": "vibekey-f3-v1.2.2.bin", "browser_download_url": "https://gitee.com/a/2.bin", "size": 1081600}
            ]
          },
          {
            "tag_name": "v1.1.10",
            "name": "v1.1.10",
            "created_at": "2026-11-01",
            "assets": [
              {"name": "vibekey-f3-v1.1.10.bin", "browser_download_url": "https://gitee.com/a/3.bin"}
            ]
          }
        ]
    """.trimIndent()

    @Test
    fun parseReleases_filtersBinAndSortsByNumericVersion() {
        val list = OtaOnline.parseReleases(sampleJson, "gitee").sortedWith { a, b ->
            OtaOnline.compareRelease(a, b)
        }
        assertEquals(listOf("v1.2.2", "v1.1.10", "v1.0.13"), list.map { it.tag })
        assertTrue(list.all { it.file.endsWith(".bin") })
        assertEquals(1081600L, list[0].size)
        assertEquals("2026-09-18", OtaOnline.formatDate(list[2].date))
        assertEquals("## 修复\n- **修复断连** `BLE`", list[2].notes.trim())
    }

    @Test
    fun compareVersion_handlesMultiDigitSegments() {
        assertTrue(OtaOnline.compareVersion("1.1.10", "1.1.9") > 0)
        assertEquals(0, OtaOnline.compareVersion("v1.2.2", "1.2.2"))
        assertTrue(OtaOnline.compareVersion("1.0.9", "1.2.0") < 0)
    }

    @Test
    fun mirrors_tryJsDelivrThenRawThenDirect() {
        val rel = OtaRelease(
            tag = "v1.2.2",
            name = "v1.2.2",
            date = "",
            file = "vibekey-f3-v1.2.2.bin",
            url = "https://gitee.com/lii-x/vibe-key-f3/releases/download/v1.2.2/fw.bin",
            source = "gitee",
        )
        val mirrors = OtaOnline.mirrors(rel)
        assertEquals(
            listOf("jsDelivr", "jsDelivr(版本tag)", "GitHub raw", "Gitee 直链"),
            mirrors.map { it.name },
        )
        assertEquals(
            "https://cdn.jsdelivr.net/gh/lii-x/VibeKey-F3@main/releases/firmware/vibekey-f3-v1.2.2.bin",
            mirrors[0].url,
        )
        assertEquals(
            "https://raw.githubusercontent.com/lii-x/VibeKey-F3/main/releases/firmware/vibekey-f3-v1.2.2.bin",
            mirrors[2].url,
        )
        val githubRel = rel.copy(source = "github", url = "https://github.com/lii-x/VibeKey-F3/releases/download/v1.2.2/fw.bin")
        assertEquals(5, OtaOnline.mirrors(githubRel).size)
        assertTrue(OtaOnline.mirrors(githubRel).any { it.name == "GitHub 直链" })
    }

    @Test
    fun cacheRoundTrip_preservesFieldsAndRejectsBrokenData() {
        val list = OtaOnline.parseReleases(sampleJson, "gitee")
        val raw = OtaOnline.encodeCache(list, 1_700_000_000_000L)
        val decoded = OtaOnline.decodeCache(raw)
        assertTrue(decoded != null)
        assertEquals(1_700_000_000_000L, decoded!!.ts)
        assertEquals(3, decoded.list.size)
        val first = decoded.list.first()
        assertEquals("vibekey-f3-v1.0.13.bin", first.file)
        assertEquals("https://gitee.com/a/1.bin", first.url)
        assertEquals("gitee", first.source)
        assertEquals("## 修复\n- **修复断连** `BLE`\n", first.notes)
        assertEquals(null, OtaOnline.decodeCache("not-json"))
        assertEquals(null, OtaOnline.decodeCache("""{"ver":99,"ts":1,"list":[]}"""))
        assertEquals(null, OtaOnline.decodeCache("""{"ver":1,"ts":0,"list":[]}"""))
    }

    @Test
    fun formatAndCleanNotes() {
        assertEquals("900 B", OtaOnline.formatSize(900))
        assertEquals("100.0 KB", OtaOnline.formatSize(102400))
        assertEquals("1.03 MB", OtaOnline.formatSize(1081600))
        assertEquals("", OtaOnline.formatSize(0))
        assertEquals("标题\n• 第一项\n• 第二项", OtaOnline.cleanNotes("\r\n## 标题\r\n- 第一项\n* 第二项\n"))
        assertFalse(OtaOnline.cleanNotes("**粗体** `code`").contains("*"))
        assertFalse(OtaOnline.cleanNotes("**粗体** `code`").contains("`"))
    }
}