package com.vibekey.f3.core.mapping

import android.content.Context

/**
 * Local per-slot 常规/手势 mode preference, used while no device config is loaded so the edit
 * sheet can show and change 模式 exactly like the web tool even in 本地映射 mode. Once a config
 * is read the device value wins; resetting a slot forgets the local mirror.
 */
object LocalModeStore {
    private const val PREFS = "vibekey_prefs"
    private const val KEY_PREFIX = "mode_v1_"

    fun load(context: Context, slot: Int, groupId: String): Int? {
        val prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        if (!prefs.contains(key(slot, groupId))) return null
        return if (prefs.getInt(key(slot, groupId), 0) == 1) 1 else 0
    }

    fun save(context: Context, slot: Int, groupId: String, mode: Int) {
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .edit()
            .putInt(key(slot, groupId), if (mode == 1) 1 else 0)
            .apply()
    }

    /** Forgets the remembered modes for [slot] (used after the device slot is reset). */
    fun clearSlot(context: Context, slot: Int) {
        val editor = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
        for (groupId in listOf("c1", "c2", "c3", "l1", "l2", "l3", "ec")) {
            editor.remove(key(slot, groupId))
        }
        editor.apply()
    }

    private fun key(slot: Int, groupId: String): String = "$KEY_PREFIX${slot}_$groupId"
}
