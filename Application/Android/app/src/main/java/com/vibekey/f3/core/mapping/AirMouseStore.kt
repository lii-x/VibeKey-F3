package com.vibekey.f3.core.mapping

import android.content.Context

/**
 * Local per-slot air-mouse trigger/speed preference, used while no device config is loaded so the
 * edit sheet mirrors the web editor even in 本地映射 mode. Once a config is read the device value
 * wins; resetting a slot / copying another slot keeps the local mirror in sync.
 */
object AirMouseStore {
    private const val PREFS = "vibekey_prefs"
    private const val KEY_PREFIX = "airmouse_v1_"

    data class Setting(val mode: Int, val speed: Int)

    fun load(context: Context, slot: Int): Setting? {
        val raw = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .getString(key(slot), null) ?: return null
        val parts = raw.split('|')
        if (parts.size != 2) return null
        val mode = parts[0].toIntOrNull() ?: return null
        val speed = parts[1].toIntOrNull() ?: return null
        return Setting(mode.coerceIn(0, 2), speed.coerceIn(0, 2))
    }

    fun save(context: Context, slot: Int, mode: Int, speed: Int) {
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .edit()
            .putString(key(slot), "${mode.coerceIn(0, 2)}|${speed.coerceIn(0, 2)}")
            .apply()
    }

    fun clearSlot(context: Context, slot: Int) {
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .edit()
            .remove(key(slot))
            .apply()
    }

    private fun key(slot: Int): String = "$KEY_PREFIX$slot"
}