package com.vibekey.f3.core.voice

import android.content.Context

/** Doubao (Volcengine) speech recognition credentials. New console: API Key; old console: AppID + AccessToken. */
data class DoubaoCredentials(
    val apiKey: String = "",
    val appId: String = "",
    val accessToken: String = "",
) {
    val hasApiKey: Boolean get() = apiKey.isNotBlank()
    val hasLegacy: Boolean get() = appId.isNotBlank() && accessToken.isNotBlank()
    val valid: Boolean get() = hasApiKey || hasLegacy
    val modeLabel: String get() = if (hasApiKey) "API Key" else "AppID + Access Token"

    fun normalized(): DoubaoCredentials = copy(
        apiKey = apiKey.trim(),
        appId = appId.trim(),
        accessToken = accessToken.trim(),
    )
}

/** App-private storage for voice engine settings. Keys never leave the app sandbox. */
object VoiceSettings {
    private const val PREFS = "vibekey_voice"
    private const val KEY_API = "doubao_api_key"
    private const val KEY_APP_ID = "doubao_app_id"
    private const val KEY_ACCESS = "doubao_access_token"

    fun load(context: Context): DoubaoCredentials {
        val prefs = context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        return DoubaoCredentials(
            apiKey = prefs.getString(KEY_API, "").orEmpty().trim(),
            appId = prefs.getString(KEY_APP_ID, "").orEmpty().trim(),
            accessToken = prefs.getString(KEY_ACCESS, "").orEmpty().trim(),
        )
    }

    fun save(context: Context, credentials: DoubaoCredentials) {
        val c = credentials.normalized()
        context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .edit()
            .putString(KEY_API, c.apiKey)
            .putString(KEY_APP_ID, c.appId)
            .putString(KEY_ACCESS, c.accessToken)
            .apply()
    }

    fun clear(context: Context) {
        context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .edit()
            .clear()
            .apply()
    }
}
