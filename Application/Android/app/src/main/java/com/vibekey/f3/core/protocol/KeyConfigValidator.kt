package com.vibekey.f3.core.protocol

import com.vibekey.f3.core.model.KeyAction
import com.vibekey.f3.core.model.KeyBlock
import com.vibekey.f3.core.model.KeyConfig

object KeyConfigValidator {
    fun validate(cfg: KeyConfig): List<String> {
        val errors = ArrayList<String>()
        fun block(label: String, b: KeyBlock, allowAirMouse: Boolean, shake: Boolean = false) {
            when (b.action) {
                KeyAction.NONE -> Unit
                KeyAction.KEYBOARD -> {
                    if (b.keycode !in 0..0x65) errors.add("$label：键盘键码超出 0x00–0x65")
                    if (shake && b.modifier == 0 && b.keycode == 0) {
                        errors.add("$label：摇一摇键盘键至少设置修饰键或键码")
                    }
                }
                KeyAction.MOUSE -> {
                    if (shake) errors.add("$label：摇一摇只支持键盘或多媒体动作")
                    else if (b.keycode !in 1..6) errors.add("$label：鼠标键码必须是 1–6")
                }
                KeyAction.MULTIMEDIA -> {
                    if (b.keycode !in 0..0xFF) errors.add("$label：多媒体键码无效")
                }
                KeyAction.AIRMOUSE -> {
                    if (!allowAirMouse) errors.add("$label：该按键不允许空中鼠标动作")
                }
                KeyAction.TOUCHPAD -> {
                    if (shake) errors.add("$label：摇一摇只支持键盘或多媒体动作")
                    else if (b.keycode !in 1..6) errors.add("$label：触摸板手势码必须是 1–6")
                }
            }
        }

        for (i in 0..2) {
            // 12-21: web/Studio allows airmouse on every C/L key and gesture; only shake forbids it.
            block("C${i + 1} 主键", cfg.keys[i], allowAirMouse = true)
            block("C${i + 1} 手势单击", cfg.cTap[i], allowAirMouse = true)
            block("C${i + 1} 手势双击", cfg.cDbl[i], allowAirMouse = true)
            block("C${i + 1} 手势长按", cfg.cLng[i], allowAirMouse = true)
            block("L${i + 1} 主键", cfg.lKey[i], allowAirMouse = true)
            block("L${i + 1} 手势单击", cfg.lTap[i], allowAirMouse = true)
            block("L${i + 1} 手势双击", cfg.lDbl[i], allowAirMouse = true)
            block("L${i + 1} 手势长按", cfg.lLng[i], allowAirMouse = true)
            if (cfg.cMode[i] !in 0..1) errors.add("C${i + 1} 模式只能是 0 或 1")
            if (cfg.lMode[i] !in 0..1) errors.add("L${i + 1} 模式只能是 0 或 1")
        }

        block("EC 正转", cfg.ecCw, allowAirMouse = true)
        block("EC 反转", cfg.ecCcw, allowAirMouse = true)
        block("EC 按下", cfg.ecPress, allowAirMouse = true)
        block("EC 按下单击", cfg.ecPressTap, allowAirMouse = true)
        block("EC 按下双击", cfg.ecPressDbl, allowAirMouse = true)
        block("EC 按下长按", cfg.ecPressLng, allowAirMouse = true)
        block("EC 按压滚动上", cfg.ecCwPress, allowAirMouse = true)
        block("EC 按压滚动下", cfg.ecCcwPress, allowAirMouse = true)
        block("摇一摇", cfg.shakeKey, allowAirMouse = false, shake = true)

        if (cfg.ecPressMode !in 0..1) errors.add("EC 按下模式只能是 0 或 1")
        if (cfg.airMouseMode !in 0..2) errors.add("空中鼠标触发方式只能是 0–2")
        if (cfg.airMouseSpeed !in 0..2) errors.add("空中鼠标灵敏度只能是 0–2")
        if (cfg.airMouseDir !in 0..3) errors.add("空中鼠标方向只能是 0–3")
        if (cfg.shakeSens !in 0..2) errors.add("摇一摇灵敏度只能是 0–2")
        if (cfg.sleepMin != 0 && cfg.sleepMin !in 45..240) errors.add("休眠时间只能是 0 或 45–240 分钟")
        if (cfg.hidTransport !in 0..1) errors.add("HID 通道只能是 0（BLE）或 1（经典蓝牙）")
        if (cfg.btEnFlags !in 0..3) errors.add("蓝牙开关位只能是 0–3")
        if (cfg.hidMode !in 0..1) errors.add("HID 模式只能是 0（键鼠）或 1（触摸板）")
        if (cfg.tpEnabled !in 0..1) errors.add("触摸板模拟开关只能是 0 或 1")
        if (cfg.tpTravelPct !in 10..80) errors.add("触摸板行程比例必须在 10–80")
        if (cfg.tpStartPct !in 50..90) errors.add("触摸板起始比例必须在 50–90")
        if (cfg.tpStepMs !in 4..50) errors.add("触摸板步进间隔必须在 4–50ms")
        if (cfg.tpDurationMs !in 60..1000) errors.add("触摸板滑动时长必须在 60–1000ms")
        if (cfg.tpTapMs !in 20..400) errors.add("触摸板点击时长必须在 20–400ms")
        if (cfg.tpCooldownMs !in 0..2000) errors.add("触摸板冷却时间必须在 0–2000ms")
        if (cfg.tpHoldMs !in 0..200) errors.add("触摸板长按时长必须在 0–200ms")
        if (cfg.tpProfiles.size != ConfProtocol.TP_CARD_COUNT) {
            errors.add("触摸板卡片参数数量必须是 7")
        } else {
            cfg.tpProfiles.forEachIndexed { idx, p ->
                val label = com.vibekey.f3.core.model.TP_CARD_LABELS[idx]
                if (p.travelPct !in 10..80) errors.add("$label 触摸板行程比例必须在 10–80")
                if (p.startPct !in 50..90) errors.add("$label 触摸板起始比例必须在 50–90")
                if (p.stepMs !in 4..50) errors.add("$label 触摸板步进间隔必须在 4–50ms")
                if (p.durationMs !in 60..1000) errors.add("$label 触摸板滑动时长必须在 60–1000ms")
                if (p.tapMs !in 20..400) errors.add("$label 触摸板点击时长必须在 20–400ms")
                if (p.cooldownMs !in 0..2000) errors.add("$label 触摸板冷却时间必须在 0–2000ms")
                if (p.holdMs !in 0..200) errors.add("$label 触摸板长按时长必须在 0–200ms")
                if (p.customCount !in 0..40 || p.customPts.size < p.customCount * 2) {
                    errors.add("$label 自定义轨迹点数量无效")
                }
                if (p.customIntervalMs !in 4..100) errors.add("$label 自定义轨迹间隔必须在 4–100ms")
            }
        }
        return errors
    }
}