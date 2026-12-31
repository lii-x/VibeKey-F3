package com.vibekey.f3.core.ota

import android.content.Context

/**
 * Disk cache for the online firmware list — mirrors the web client's three-layer policy:
 *   1. within TTL (30 min) serve cache without any network request;
 *   2. successful fetch overwrites cache;
 *   3. on failure fall back to stale cache (up to 7 days).
 * This protects Gitee's tight anonymous API quota (HTTP 403 rate limit is common).
 */
class OtaReleaseCache(context: Context) {
    private val prefs = context.applicationContext
        .getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)

    /** Returns cached list if it is no older than [maxAgeSec]; otherwise null. */
    fun read(maxAgeSec: Long, now: Long = System.currentTimeMillis()): OtaOnline.CachedList? {
        val raw = prefs.getString(KEY_LIST, null) ?: return null
        val cached = OtaOnline.decodeCache(raw) ?: return null
        val ageMs = now - cached.ts
        if (ageMs < 0L || ageMs > maxAgeSec * 1000L) return null
        return cached
    }

    fun write(list: List<OtaRelease>, now: Long = System.currentTimeMillis()) {
        try {
            prefs.edit()
                .putString(KEY_LIST, OtaOnline.encodeCache(list, now))
                .apply()
        } catch (_: Throwable) {
            // Quota/failure: not caching must never break the UI.
        }
    }

    companion object {
        private const val PREFS_NAME = "ota_release_cache"
        private const val KEY_LIST = "list_v1"
        const val TTL_SEC = 30L * 60L
        const val STALE_MAX_SEC = 7L * 24L * 60L * 60L
        const val FORCE_COOLDOWN_MS = 30_000L
    }
}