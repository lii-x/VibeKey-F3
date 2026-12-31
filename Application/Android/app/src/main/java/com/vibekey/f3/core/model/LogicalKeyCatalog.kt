package com.vibekey.f3.core.model

data class LogicalKeySpec(
    val id: String,
    val title: String,
    val groupTitle: String,
    val modeGroup: ModeGroup?,
    val slotKind: SlotKind,
    val allowAirMouse: Boolean,
    val allowMouse: Boolean = true,
    val allowMultimedia: Boolean = true,
    val allowTouchpad: Boolean = true,
    val block: (KeyConfig) -> KeyBlock,
)

enum class SlotKind(val label: String) {
    NORMAL("常规模式生效"),
    GESTURE("手势模式生效"),
    ALWAYS("始终生效"),
}

object LogicalKeyCatalog {
    val specs: List<LogicalKeySpec> = buildList {
        for (i in 0..2) {
            val n = i + 1
            val group = "顶键 C$n"
            val mode = ModeGroup.entries[i]
            add(
                LogicalKeySpec(
                    id = "c$n.key", title = "C$n 主键", groupTitle = group, modeGroup = mode,
                    slotKind = SlotKind.NORMAL, allowAirMouse = true, block = { it.keys[i] },
                )
            )
            add(
                LogicalKeySpec(
                    id = "c$n.tap", title = "C$n 手势 · 单击", groupTitle = group, modeGroup = mode,
                    slotKind = SlotKind.GESTURE, allowAirMouse = true, block = { it.cTap[i] },
                )
            )
            add(
                LogicalKeySpec(
                    id = "c$n.dbl", title = "C$n 手势 · 双击", groupTitle = group, modeGroup = mode,
                    slotKind = SlotKind.GESTURE, allowAirMouse = true, block = { it.cDbl[i] },
                )
            )
            add(
                LogicalKeySpec(
                    id = "c$n.lng", title = "C$n 手势 · 长按", groupTitle = group, modeGroup = mode,
                    slotKind = SlotKind.GESTURE, allowAirMouse = true, block = { it.cLng[i] },
                )
            )
        }

        for (i in 0..2) {
            val n = i + 1
            val group = "侧键 L$n"
            val mode = ModeGroup.entries[3 + i]
            add(
                LogicalKeySpec(
                    id = "l$n.key", title = "L$n 主键", groupTitle = group, modeGroup = mode,
                    slotKind = SlotKind.NORMAL, allowAirMouse = true, block = { it.lKey[i] },
                )
            )
            add(
                LogicalKeySpec(
                    id = "l$n.tap", title = "L$n 手势 · 单击", groupTitle = group, modeGroup = mode,
                    slotKind = SlotKind.GESTURE, allowAirMouse = true, block = { it.lTap[i] },
                )
            )
            add(
                LogicalKeySpec(
                    id = "l$n.dbl", title = "L$n 手势 · 双击", groupTitle = group, modeGroup = mode,
                    slotKind = SlotKind.GESTURE, allowAirMouse = true, block = { it.lDbl[i] },
                )
            )
            add(
                LogicalKeySpec(
                    id = "l$n.lng", title = "L$n 手势 · 长按", groupTitle = group, modeGroup = mode,
                    slotKind = SlotKind.GESTURE, allowAirMouse = true, block = { it.lLng[i] },
                )
            )
        }

        val ec = "编码器 EC"
        add(
            LogicalKeySpec(
                id = "ec.cw", title = "EC 正转一步", groupTitle = ec, modeGroup = null,
                slotKind = SlotKind.ALWAYS, allowAirMouse = true, block = { it.ecCw },
            )
        )
        add(
            LogicalKeySpec(
                id = "ec.ccw", title = "EC 反转一步", groupTitle = ec, modeGroup = null,
                slotKind = SlotKind.ALWAYS, allowAirMouse = true, block = { it.ecCcw },
            )
        )
        add(
            LogicalKeySpec(
                id = "ec.press", title = "EC 按下", groupTitle = ec, modeGroup = ModeGroup.EC_PRESS,
                slotKind = SlotKind.NORMAL, allowAirMouse = true, block = { it.ecPress },
            )
        )
        add(
            LogicalKeySpec(
                id = "ec.press.tap", title = "EC 按下 · 手势单击", groupTitle = ec, modeGroup = ModeGroup.EC_PRESS,
                slotKind = SlotKind.GESTURE, allowAirMouse = true, block = { it.ecPressTap },
            )
        )
        add(
            LogicalKeySpec(
                id = "ec.press.dbl", title = "EC 按下 · 手势双击", groupTitle = ec, modeGroup = ModeGroup.EC_PRESS,
                slotKind = SlotKind.GESTURE, allowAirMouse = true, block = { it.ecPressDbl },
            )
        )
        add(
            LogicalKeySpec(
                id = "ec.press.lng", title = "EC 按下 · 手势长按", groupTitle = ec, modeGroup = ModeGroup.EC_PRESS,
                slotKind = SlotKind.GESTURE, allowAirMouse = true, block = { it.ecPressLng },
            )
        )
        add(
            LogicalKeySpec(
                id = "ec.cw.press", title = "EC 按住正转（按压滚动）", groupTitle = ec, modeGroup = ModeGroup.EC_PRESS,
                slotKind = SlotKind.GESTURE, allowAirMouse = true, block = { it.ecCwPress },
            )
        )
        add(
            LogicalKeySpec(
                id = "ec.ccw.press", title = "EC 按住反转（按压滚动）", groupTitle = ec, modeGroup = ModeGroup.EC_PRESS,
                slotKind = SlotKind.GESTURE, allowAirMouse = true, block = { it.ecCcwPress },
            )
        )

        add(
            LogicalKeySpec(
                id = "shake.key", title = "摇一摇触发键", groupTitle = "体感", modeGroup = null,
                slotKind = SlotKind.ALWAYS, allowAirMouse = false, allowMouse = false, allowTouchpad = false,
                block = { it.shakeKey },
            )
        )
    }

    private val byId = specs.associateBy { it.id }

    fun find(id: String): LogicalKeySpec? = byId[id]
}