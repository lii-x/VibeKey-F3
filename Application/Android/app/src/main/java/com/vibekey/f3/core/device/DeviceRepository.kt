package com.vibekey.f3.core.device

import com.vibekey.f3.core.ble.BleTransport
import com.vibekey.f3.core.model.KeyConfig
import com.vibekey.f3.core.model.TpProfile
import com.vibekey.f3.core.protocol.ConfProtocol
import com.vibekey.f3.core.protocol.DeviceInfo
import com.vibekey.f3.core.protocol.KeyConfigCodec
import com.vibekey.f3.core.protocol.KeyConfigValidator
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import java.io.IOException

class ConfigValidationException(val errors: List<String>) :
    Exception("配置校验失败：" + errors.joinToString("；"))

class ConfigVerificationException(val diffs: List<String>) :
    Exception("写入后回读不一致：" + diffs.joinToString("；"))

class DeviceRepository(private val transport: BleTransport) {
    private val _info = MutableStateFlow<DeviceInfo?>(null)
    val info: StateFlow<DeviceInfo?> = _info

    private val _config = MutableStateFlow<KeyConfig?>(null)
    val config: StateFlow<KeyConfig?> = _config

    private val _dirty = MutableStateFlow(false)
    val dirty: StateFlow<Boolean> = _dirty

    private val _loadedSlot = MutableStateFlow<Int?>(null)
    val loadedSlot: StateFlow<Int?> = _loadedSlot

    suspend fun refreshInfo(): Result<DeviceInfo> = transport.readInfo().onSuccess { _info.value = it }

    suspend fun loadConfig(slot: Int): Result<KeyConfig> = runCatching {
        require(slot in 0..3) { "槽位必须是 1–3 或 USB" }
        val parsed = readConfigWithTpProfiles(slot)
        _config.value = parsed
        _loadedSlot.value = slot
        _dirty.value = false
        parsed
    }

    /** Reads a slot (including per-card touchpad profiles) without changing the live state. */
    suspend fun snapshotConfig(slot: Int): Result<KeyConfig> = runCatching {
        require(slot in 0..3) { "槽位必须是 1–3 或 USB" }
        readConfigWithTpProfiles(slot)
    }

    private suspend fun readConfigWithTpProfiles(slot: Int): KeyConfig {
        val raw = transport.readConfig(slot).getOrThrow()
        val cfg = KeyConfigCodec.parseRead(raw)
        if (!readTpProfiles(slot, cfg)) cfg.syncLegacyTpToProfiles()
        return cfg
    }

    /** Reads 15 CMD_TP_GET profiles (0..6 base + 7..14 EC per-block trajectories).
     *  Old firmware only answers 0..6 -> keep the base 7 and pad EC slots with EC's shared trajectory. */
    private suspend fun readTpProfiles(slot: Int, cfg: KeyConfig): Boolean {
        val got = ArrayList<TpProfile>(ConfProtocol.TP_CARD_COUNT)
        for (card in 0 until ConfProtocol.TP_CARD_COUNT) {
            val resp = transport.readTpProfile(slot, card).getOrNull()
            if (resp == null || resp.size < ConfProtocol.TP_PROFILE_LEN) {
                if (card < 7) return false
                break
            }
            try {
                got.add(KeyConfigCodec.parseTpProfile(resp))
            } catch (_: Exception) {
                if (card < 7) return false
                break
            }
        }
        if (got.size < 7) return false
        while (got.size < ConfProtocol.TP_CARD_COUNT) got.add(got[6].copyProfile())
        cfg.tpProfiles.clear()
        cfg.tpProfiles.addAll(got)
        return true
    }

    /** Writes 15 CMD_TP_SET profiles; returns false for old firmware that predates 0x0A / extra cards. */
    private suspend fun writeTpProfiles(slot: Int, cfg: KeyConfig): Boolean {
        val nCards = cfg.tpProfiles.size.coerceIn(7, ConfProtocol.TP_CARD_COUNT)
        for (card in 0 until nCards) {
            val p = cfg.tpProfiles.getOrNull(card) ?: TpProfile()
            val payload = KeyConfigCodec.buildTpSetPayload(card, p)
            val res = transport.writeTpProfile(slot, payload)
            val status = res.getOrNull() ?: return false
            if (status != 0) {
                if (card >= 7) break   // 旧固件不支持扩展卡号: 保留主 7 张已写入
                throw IOException("触摸板参数被拒绝（${com.vibekey.f3.core.model.TP_CARD_LABELS[card]} status=0x%02X）".format(status))
            }
        }
        return true
    }

    /** Edits apply to an in-memory copy; nothing is written until [saveConfig] succeeds. */
    fun editConfig(slot: Int, transform: (KeyConfig) -> Unit): KeyConfig {
        val base = if (_loadedSlot.value == slot) _config.value else null
        val working = (base ?: KeyConfig.default()).deepCopy()
        transform(working)
        _config.value = working
        _loadedSlot.value = slot
        _dirty.value = true
        return working
    }

    fun discardEdits() {
        _dirty.value = false
    }

    /** Drops the in-memory config (used when switching slots) so the board shows local mapping until loaded. */
    fun unloadConfig() {
        _config.value = null
        _loadedSlot.value = null
        _dirty.value = false
    }

    /**
     * Replaces the in-memory draft for [slot] without touching the device. Used by slot copy:
     * the merged config stays as an unsaved draft until the user taps 写入.
     */
    fun replaceDraft(slot: Int, config: KeyConfig): KeyConfig {
        require(slot in 0..3) { "槽位必须是 1–3 或 USB" }
        val working = config.deepCopy()
        _config.value = working
        _loadedSlot.value = slot
        _dirty.value = true
        return working
    }

    fun clear() {
        _info.value = null
        _config.value = null
        _loadedSlot.value = null
        _dirty.value = false
    }

    /**
     * Full-snapshot write with mandatory read-back verification.
     *
     * The device protocol has no transaction id. If WRITE times out or the link drops, the caller
     * must treat the outcome as unknown and re-read the slot; [dirty] is cleared only after a
     * successful read-back that matches every field we intended to write.
     */
    suspend fun saveConfig(slot: Int, working: KeyConfig): Result<KeyConfig> = runCatching {
        require(slot in 0..3) { "槽位必须是 1–3 或 USB" }
        val errors = KeyConfigValidator.validate(working)
        if (errors.isNotEmpty()) throw ConfigValidationException(errors)
        writeTpProfiles(slot, working)
        val payload = KeyConfigCodec.buildWritePayload(working)
        val status = transport.writeConfig(slot, payload).getOrThrow()
        if (status != 0) throw IOException("设备拒绝配置（status=0x%02X）".format(status))
        val readback = readConfigWithTpProfiles(slot)
        val diffs = KeyConfigCodec.semanticDiff(working, readback)
        if (diffs.isNotEmpty()) throw ConfigVerificationException(diffs)
        _config.value = readback
        _loadedSlot.value = slot
        _dirty.value = false
        readback
    }
}