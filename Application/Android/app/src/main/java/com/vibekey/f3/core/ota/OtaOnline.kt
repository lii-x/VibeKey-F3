package com.vibekey.f3.core.ota

import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.withContext
import okhttp3.Call
import okhttp3.OkHttpClient
import okhttp3.Request
import org.json.JSONArray
import java.io.ByteArrayOutputStream
import java.io.IOException
import java.util.Locale
import java.util.concurrent.TimeUnit

/** One downloadable release asset (.bin) from Gitee / GitHub Releases. */
data class OtaRelease(
    val tag: String,
    val name: String,
    val date: String,
    val file: String,
    val url: String,
    val size: Long = 0L,
    val notes: String = "",
    val source: String = "gitee",
) {
    val key: String get() = "$tag|$file"
}

/**
 * Online release discovery + mirror fallback ported from web js/16-ota-net.js.
 * Gitee API is primary, GitHub Releases is fallback; firmware downloads try the same
 * jsDelivr / raw / direct mirror order as the web client.
 */
object OtaOnline {
    const val OTA_REPO = "lii-x/vibe-key-f3"
    const val OTA_GH_REPO = "lii-x/VibeKey-F3"
    const val USER_AGENT = "VibeKeyF3Android/1.0 (OTA)"

    data class ListSource(val name: String, val url: String, val key: String)
    data class Mirror(val name: String, val url: String)

    val LIST_SOURCES = listOf(
        ListSource(
            "Gitee",
            "https://gitee.com/api/v5/repos/$OTA_REPO/releases?per_page=20",
            "gitee",
        ),
        ListSource(
            "GitHub",
            "https://api.github.com/repos/$OTA_GH_REPO/releases?per_page=20",
            "github",
        ),
    )

    fun parseReleases(json: String, source: String): List<OtaRelease> {
        val out = mutableListOf<OtaRelease>()
        val arr = try {
            JSONArray(json)
        } catch (_: Throwable) {
            return emptyList()
        }
        for (i in 0 until arr.length()) {
            val rel = arr.optJSONObject(i) ?: continue
            val tag = optString(rel, "tag_name")
            val name = optString(rel, "name").ifEmpty { tag }
            val date = optString(rel, "published_at").ifEmpty { optString(rel, "created_at") }
            val notes = optString(rel, "body").take(2000)
            val assets = rel.optJSONArray("assets") ?: continue
            for (j in 0 until assets.length()) {
                val a = assets.optJSONObject(j) ?: continue
                val fname = optString(a, "name")
                if (!fname.endsWith(".bin", ignoreCase = true)) continue
                out += OtaRelease(
                    tag = tag,
                    name = name,
                    date = date,
                    file = fname,
                    url = optString(a, "browser_download_url"),
                    size = a.optLong("size", 0L).coerceAtLeast(0L),
                    notes = notes,
                    source = source,
                )
            }
        }
        return out
    }

    private fun optString(o: org.json.JSONObject, key: String): String =
        if (o.isNull(key)) "" else o.optString(key, "")

    /** Download channels in the same priority order as the web client. */
    fun mirrors(rel: OtaRelease): List<Mirror> {
        val out = mutableListOf<Mirror>()
        out += Mirror(
            "jsDelivr",
            "https://cdn.jsdelivr.net/gh/$OTA_GH_REPO@main/releases/firmware/${rel.file}",
        )
        out += Mirror(
            "jsDelivr(版本tag)",
            "https://cdn.jsdelivr.net/gh/$OTA_GH_REPO@${rel.tag}/releases/firmware/${rel.file}",
        )
        out += Mirror(
            "GitHub raw",
            "https://raw.githubusercontent.com/$OTA_GH_REPO/main/releases/firmware/${rel.file}",
        )
        if (rel.source == "github" && rel.url.isNotEmpty()) {
            out += Mirror("GitHub 直链", rel.url)
        }
        if (rel.url.isNotEmpty()) out += Mirror("Gitee 直链", rel.url)
        return out
    }

    fun parseVersion(tag: String): IntArray? {
        val m = Regex("(\\d+)\\.(\\d+)(?:\\.(\\d+))?").find(tag) ?: return null
        return intArrayOf(
            m.groupValues[1].toIntOrNull() ?: return null,
            m.groupValues[2].toIntOrNull() ?: return null,
            (m.groupValues.getOrNull(3)?.takeIf { it.isNotEmpty() }?.toIntOrNull()) ?: 0,
        )
    }

    data class CachedList(val ts: Long, val list: List<OtaRelease>)

    const val CACHE_SCHEMA = 1

    /** Serialize cached releases (same fields as web OTA cache, schema versioned). */
    fun encodeCache(list: List<OtaRelease>, ts: Long): String {
        val root = org.json.JSONObject()
        root.put("ver", CACHE_SCHEMA)
        root.put("ts", ts)
        val arr = JSONArray()
        for (r in list) {
            arr.put(
                org.json.JSONObject()
                    .put("tag", r.tag)
                    .put("name", r.name)
                    .put("date", r.date)
                    .put("file", r.file)
                    .put("url", r.url)
                    .put("size", r.size)
                    .put("notes", r.notes)
                    .put("source", r.source)
            )
        }
        root.put("list", arr)
        return root.toString()
    }

    fun decodeCache(raw: String): CachedList? {
        try {
            val root = org.json.JSONObject(raw)
            if (root.optInt("ver", 0) != CACHE_SCHEMA) return null
            val ts = root.optLong("ts", 0L)
            if (ts <= 0L) return null
            val arr = root.optJSONArray("list") ?: return null
            val out = mutableListOf<OtaRelease>()
            for (i in 0 until arr.length()) {
                val o = arr.optJSONObject(i) ?: continue
                val file = optString(o, "file")
                if (!file.endsWith(".bin", ignoreCase = true)) continue
                out += OtaRelease(
                    tag = optString(o, "tag"),
                    name = optString(o, "name"),
                    date = optString(o, "date"),
                    file = file,
                    url = optString(o, "url"),
                    size = o.optLong("size", 0L).coerceAtLeast(0L),
                    notes = optString(o, "notes"),
                    source = optString(o, "source").ifEmpty { "gitee" },
                )
            }
            if (out.isEmpty()) return null
            return CachedList(ts, out)
        } catch (_: Throwable) {
            return null
        }
    }

    fun sortedByVersion(list: List<OtaRelease>): List<OtaRelease> =
        list.sortedWith { a, b -> compareRelease(a, b) }

    /** Descending by version (newest first); unparsable tags go last. */
    fun compareRelease(a: OtaRelease, b: OtaRelease): Int {
        val va = parseVersion(a.tag)
        val vb = parseVersion(b.tag)
        if (va != null && vb != null) {
            for (i in 0..2) if (va[i] != vb[i]) return vb[i] - va[i]
            return b.tag.compareTo(a.tag)
        }
        if (va != null) return -1
        if (vb != null) return 1
        return b.tag.compareTo(a.tag)
    }

    /** Numeric version comparison (a > b returns positive), same as web otaCmpVer. */
    fun compareVersion(a: String, b: String): Int {
        val va = parseVersion(a) ?: return a.compareTo(b)
        val vb = parseVersion(b) ?: return a.compareTo(b)
        for (i in 0..2) if (va[i] != vb[i]) return va[i] - vb[i]
        return 0
    }

    fun formatSize(bytes: Long): String {
        if (bytes <= 0) return ""
        if (bytes < 1024) return "$bytes B"
        if (bytes < 1024 * 1024) return String.format(Locale.US, "%.1f KB", bytes / 1024.0)
        return String.format(Locale.US, "%.2f MB", bytes / 1024.0 / 1024.0)
    }

    fun formatDate(s: String): String {
        val m = Regex("(\\d{4})-(\\d{2})-(\\d{2})").find(s) ?: return s
        return "${m.groupValues[1]}-${m.groupValues[2]}-${m.groupValues[3]}"
    }

    fun cleanNotes(raw: String): String {
        var s = raw.replace("\r\n", "\n").replace('\r', '\n').trim()
        s = s.replace(Regex("(?m)^\\s*#{1,6}\\s*"), "")
        s = s.replace(Regex("(?m)^\\s*[-*+]\\s+"), "• ")
        s = s.replace("**", "").replace("__", "").replace("`", "")
        s = s.replace(Regex("\n{3,}"), "\n\n")
        return s
    }
}

/** Blocking HTTP client for the online version list and firmware downloads. */
class OtaOnlineClient {
    private val client = OkHttpClient.Builder()
        .connectTimeout(12, TimeUnit.SECONDS)
        .readTimeout(20, TimeUnit.SECONDS)
        .writeTimeout(20, TimeUnit.SECONDS)
        .callTimeout(35, TimeUnit.SECONDS)
        .build()

    @Volatile
    private var activeDownload: Call? = null

    @Volatile
    private var downloadCancelled = false

    fun cancelDownload() {
        downloadCancelled = true
        activeDownload?.cancel()
    }

    suspend fun fetchReleases(): List<OtaRelease> = withContext(Dispatchers.IO) {
        val fails = mutableListOf<String>()
        for (src in OtaOnline.LIST_SOURCES) {
            try {
                var parsed: List<OtaRelease>? = null
                val req = Request.Builder()
                    .url(src.url)
                    .header("User-Agent", OtaOnline.USER_AGENT)
                    .header("Accept", "application/json")
                    .build()
                client.newCall(req).execute().use { resp ->
                    if (!resp.isSuccessful) throw IOException("HTTP ${resp.code}")
                    val body = resp.body?.string().orEmpty()
                    val list = OtaOnline.parseReleases(body, src.key)
                    if (list.isEmpty()) throw IOException("该源暂无 .bin 固件")
                    parsed = list.sortedWith { a, b -> OtaOnline.compareRelease(a, b) }
                }
                val list = parsed ?: continue
                return@withContext probeSizes(list)
            } catch (e: Exception) {
                val why = when {
                    e.message == "HTTP 403" -> "HTTP 403 限流/配额受限"
                    else -> e.message?.takeIf { it.isNotBlank() } ?: e.javaClass.simpleName
                }
                fails += "${src.name}($why)"
            }
        }
        throw IOException("所有数据源均不可用：" + fails.joinToString("；"))
    }

    private suspend fun probeSizes(list: List<OtaRelease>): List<OtaRelease> = coroutineScope {
        list.map { rel ->
            async(Dispatchers.IO) {
                if (rel.size > 0L) rel else rel.copy(size = probeSize(rel))
            }
        }.awaitAll()
    }

    private fun probeSize(rel: OtaRelease): Long {
        val ordered = OtaOnline.mirrors(rel).sortedBy { if (it.name == "GitHub raw") 0 else 1 }
        for (m in ordered) {
            try {
                val req = Request.Builder()
                    .url(m.url)
                    .head()
                    .header("User-Agent", OtaOnline.USER_AGENT)
                    .build()
                client.newCall(req).execute().use { r ->
                    if (!r.isSuccessful) return@use
                    val enc = r.header("Content-Encoding")?.lowercase().orEmpty()
                    if (enc.isNotEmpty() && enc != "identity") return@use
                    val len = r.header("Content-Length")?.toLongOrNull() ?: 0L
                    if (len > 0L) return len
                }
            } catch (_: Throwable) {
                // try next mirror
            }
        }
        return 0L
    }

    suspend fun download(rel: OtaRelease, onProgress: (done: Long, total: Long) -> Unit): ByteArray =
        withContext(Dispatchers.IO) {
            val tried = mutableListOf<String>()
            val mirrors = OtaOnline.mirrors(rel)
            for (m in mirrors) {
                downloadCancelled = false
                try {
                    val req = Request.Builder()
                        .url(m.url)
                        .header("User-Agent", OtaOnline.USER_AGENT)
                        .build()
                    val call = client.newCall(req)
                    activeDownload = call
                    call.execute().use { resp ->
                        if (!resp.isSuccessful) throw IOException("HTTP ${resp.code}")
                        val body = resp.body ?: throw IOException("无响应数据")
                        val total = body.contentLength().let { if (it > 0) it else rel.size }
                        val out = ByteArrayOutputStream(
                            if (total in 1..Int.MAX_VALUE.toLong()) total.toInt() else 1 shl 20
                        )
                        val buf = ByteArray(16 * 1024)
                        var done = 0L
                        var lastPct = -1
                        val input = body.byteStream()
                        while (true) {
                            if (downloadCancelled) throw IOException("下载已取消")
                            val n = input.read(buf)
                            if (n < 0) break
                            out.write(buf, 0, n)
                            done += n
                            if (total > 0L) {
                                val pct = (done * 100L / total).toInt().coerceIn(0, 99)
                                if (pct != lastPct) {
                                    lastPct = pct
                                    onProgress(done, total)
                                }
                            }
                        }
                        if (done <= 0L) throw IOException("未读取到数据")
                        onProgress(done, done)
                        return@withContext out.toByteArray()
                    }
                } catch (e: Exception) {
                    if (downloadCancelled) throw IOException("下载已取消")
                    val why = e.message?.takeIf { it.isNotBlank() } ?: e.javaClass.simpleName
                    tried += "${m.name}($why)"
                } finally {
                    activeDownload = null
                }
            }
            throw IOException("所有下载通道均失败：" + tried.joinToString("；"))
        }
}