package com.vibekey.f3.core.mapping

import android.content.Context
import android.content.SharedPreferences
import com.vibekey.f3.core.hid.HidKey
import com.vibekey.f3.core.hid.HidKeyCatalog
import com.vibekey.f3.core.model.KeyAction
import com.vibekey.f3.core.model.KeyBlock
import com.vibekey.f3.core.model.KeyConfig
import com.vibekey.f3.core.model.LogicalKeyCatalog
import com.vibekey.f3.core.model.LogicalKeySpec
import com.vibekey.f3.trigger.AppAction
import org.json.JSONArray
import org.json.JSONObject

data class KeyBinding(
    val specId: String,
    val label: String,
    val hidId: String,
    val action: AppAction,
    /**
     * Local (offline / 本地映射) key action shown when the device config is not loaded.
     * Null on legacy records: derive a keyboard block from [hidId], or NONE when there is none.
     */
    val localAction: KeyAction? = null,
    val localModifier: Int = 0,
    val localKeycode: Int = 0,
) {
    val hid: HidKey? get() = HidKeyCatalog.find(hidId)

    /** Wire block describing the locally stored key value (keyboard / mouse / media / touchpad / none). */
    fun localBlock(): KeyBlock {
        val act = localAction
        if (act == null) {
            val h = hid
            return if (h != null) KeyBlock(KeyAction.KEYBOARD, h.modifier, h.keycode) else KeyBlock(KeyAction.NONE)
        }
        return when (act) {
            KeyAction.KEYBOARD -> KeyBlock(KeyAction.KEYBOARD, localModifier, localKeycode)
            KeyAction.AIRMOUSE -> KeyBlock(KeyAction.AIRMOUSE)
            KeyAction.NONE -> KeyBlock(KeyAction.NONE)
            else -> KeyBlock(act, localModifier, localKeycode)
        }
    }
}

object BindingJson {
    fun encode(bindings: Map<String, KeyBinding>): String {
        val arr = JSONArray()
        for (b in bindings.values) {
            val o = JSONObject()
                .put("id", b.specId)
                .put("label", b.label)
                .put("hid", b.hidId)
                .put("action", b.action.code)
            b.localAction?.let { action ->
                o.put("key_action", action.wire)
                    .put("key_modifier", b.localModifier)
                    .put("key_keycode", b.localKeycode)
            }
            arr.put(o)
        }
        return arr.toString()
    }

    fun decode(text: String?): Map<String, KeyBinding> {
        if (text.isNullOrBlank()) return emptyMap()
        val out = LinkedHashMap<String, KeyBinding>()
        try {
            val arr = JSONArray(text)
            for (i in 0 until arr.length()) {
                val o = arr.optJSONObject(i) ?: continue
                val id = o.optString("id").takeIf { it.isNotBlank() } ?: continue
                val rawHid = o.optString("hid")
                val hidId = when {
                    rawHid.isEmpty() -> ""
                    HidKeyCatalog.find(rawHid) != null -> rawHid
                    else -> "alt_right"
                }
                val localAction = if (o.has("key_action")) {
                    KeyAction.fromWire(o.optInt("key_action", 0))
                } else {
                    null
                }
                out[id] = KeyBinding(
                    specId = id,
                    label = o.optString("label").takeIf { it.isNotBlank() } ?: id,
                    hidId = hidId,
                    action = AppAction.fromCode(o.optString("action")),
                    localAction = localAction,
                    localModifier = if (localAction != null) o.optInt("key_modifier", 0) else 0,
                    localKeycode = if (localAction != null) o.optInt("key_keycode", 0) else 0,
                )
            }
        } catch (_: Exception) {
            return emptyMap()
        }
        return out
    }
}

class BindingStore(context: Context) {
    private val prefs: SharedPreferences =
        context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE)

    fun load(): Map<String, KeyBinding> {
        val saved = BindingJson.decode(prefs.getString(KEY_BINDINGS, null))
        val merged = LinkedHashMap<String, KeyBinding>()
        for (spec in LogicalKeyCatalog.specs) {
            val record = saved[spec.id]
            merged[spec.id] = if (record != null) normalizeSaved(record, spec) else defaultBinding(spec)
        }
        // Keep any unknown records safe for forward compatibility.
        for ((id, b) in saved) if (id !in merged) merged[id] = b

        // v2: firmware C1 is the factory Alt key. Older installs stored C1 as "alt_left + none",
        // which made the physical Alt key silently do nothing in the app. Promote that single
        // legacy default to hold-to-talk; explicit custom actions are left untouched.
        if (prefs.getInt(KEY_VERSION, 1) < 2) {
            val c1 = merged["c1.key"]
            if (c1 != null && c1.action == AppAction.NONE && (c1.hidId == "alt_left" || c1.hidId.isEmpty())) {
                merged["c1.key"] = c1.copy(
                    hidId = "alt_left",
                    action = AppAction.VOICE_HOLD,
                    localAction = KeyAction.KEYBOARD,
                    localModifier = 0x04,
                    localKeycode = 0x00,
                )
            }
            prefs.edit()
                .putString(KEY_BINDINGS, BindingJson.encode(merged))
                .putInt(KEY_VERSION, 2)
                .apply()
        }
        return merged
    }

    fun save(bindings: Map<String, KeyBinding>) {
        prefs.edit().putString(KEY_BINDINGS, BindingJson.encode(bindings)).apply()
    }

    /** Fills the local key block for records saved before key_action existed. */
    private fun normalizeSaved(record: KeyBinding, spec: LogicalKeySpec): KeyBinding {
        if (record.localAction != null) return record
        val hid = record.hid
        val block = if (hid != null) {
            KeyBlock(KeyAction.KEYBOARD, hid.modifier, hid.keycode)
        } else {
            spec.block(KeyConfig.default())
        }
        return record.copy(
            localAction = block.action,
            localModifier = block.modifier,
            localKeycode = block.keycode,
        )
    }

    private fun defaultBinding(spec: LogicalKeySpec): KeyBinding {
        val hidId = defaultHidFor(spec.id)
        val hid = HidKeyCatalog.find(hidId)
        val block = if (hid != null) {
            KeyBlock(KeyAction.KEYBOARD, hid.modifier, hid.keycode)
        } else {
            spec.block(KeyConfig.default())
        }
        return KeyBinding(
            specId = spec.id,
            label = spec.title,
            hidId = hidId,
            action = defaultActionFor(spec.id),
            localAction = block.action,
            localModifier = block.modifier,
            localKeycode = block.keycode,
        )
    }

    // Defaults match the factory key values of firmware slots L1/L2/L3: C1 = Left Alt,
    // C2 = Enter, C3 = Backspace. C1 (Alt) is the primary hold-to-talk key, matching the
    // product expectation "press Alt on VibeKey to dictate"; C2 also defaults to hold-to-talk
    // and C3 to copy-last so the app works out of the box without rewriting the device first.
    private fun defaultHidFor(id: String): String = when (id) {
        "c1.key" -> "alt_left"
        "c2.key" -> "enter"
        "c3.key" -> "backspace"
        "l1.key" -> "f1"
        else -> ""
    }

    private fun defaultActionFor(id: String): AppAction = when (id) {
        "c1.key" -> AppAction.VOICE_HOLD
        "c2.key" -> AppAction.VOICE_HOLD
        "c3.key" -> AppAction.COPY_LAST
        else -> AppAction.NONE
    }

    companion object {
        private const val PREFS = "vibekey_prefs"
        private const val KEY_BINDINGS = "bindings_v1"
        private const val KEY_VERSION = "bindings_version"
    }
}