package com.vibekey.f3.core.voice

import org.json.JSONObject

/** Parsing and cleanup helpers for Vosk JSON hypotheses (for example {"text":"今天 天气"}). */
object OfflineTranscript {
    fun extract(json: String, key: String): String {
        if (json.isBlank()) return ""
        return try {
            JSONObject(json).optString(key, "").trim()
        } catch (_: Throwable) {
            ""
        }
    }

    /**
     * Vosk's small Chinese model separates words with spaces. Drop spaces between CJK characters
     * and CJK punctuation while keeping spaces between Latin words.
     */
    fun clean(raw: String): String {
        if (raw.isBlank()) return ""
        var s = raw.trim()
        s = CJK_GAP.replace(s, "")
        s = CJK_BEFORE_PUNCT.replace(s, "")
        s = CJK_AFTER_PUNCT.replace(s, "")
        return s.replace(Regex("\\s+"), " ").trim()
    }

    private val CJK_GAP = Regex("(?<=[\\u4e00-\\u9fff])\\s+(?=[\\u4e00-\\u9fff])")
    private val CJK_BEFORE_PUNCT = Regex("(?<=[\\u4e00-\\u9fff])\\s+(?=[，。！？、；：])")
    private val CJK_AFTER_PUNCT = Regex("(?<=[，。！？、；：])\\s+(?=[\\u4e00-\\u9fff])")
}