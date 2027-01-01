package com.vibekey.f3.core.mapping

import android.content.Context

/**
 * Local per-slot RGB preference for the three C keys. C-key backlight can be edited before the
 * device config is read; once a config is loaded the remembered value is shown and staged as a
 * device draft change until written.
 */
object RgbStore {
    private const val PREFS = "vibekey_prefs"
    private const val KEY_PREFIX = "rgb_v1_"

    fun load(context: Context, slot: Int, groupId: String): RgbSetting? {
        val raw = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .getString(key(slot, groupId), null) ?: return null
        val parts = raw.split('|')
        if (parts.size != 3) return null
        val enabled = parts[0].toBooleanStrictOrNull() ?: return null
        val color = parts[1].toIntOrNull() ?: return null
        val brightness = parts[2].toIntOrNull() ?: return null
        return RgbSetting(
            enabled = enabled,
            color = color and 0xFFFFFF,
            brightness = brightness.coerceIn(0, KeyGroupEditSession.RGB_MAX_BRIGHTNESS),
        )
    }

    fun save(context: Context, slot: Int, groupId: String, setting: RgbSetting) {
        val value = "${setting.enabled}|${setting.color and 0xFFFFFF}|" +
            setting.brightness.coerceIn(0, KeyGroupEditSession.RGB_MAX_BRIGHTNESS)
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .edit()
            .putString(key(slot, groupId), value)
            .apply()
    }

    /** Forgets the remembered C1–C3 colours for [slot] (used after the device slot is reset). */
    fun clearSlot(context: Context, slot: Int) {
        val editor = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
        for (i in 1..3) editor.remove(key(slot, "c$i"))
        editor.apply()
    }

    private fun key(slot: Int, groupId: String): String = "$KEY_PREFIX${slot}_$groupId"
}
