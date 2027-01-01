package com.vibekey.f3.core.model

enum class KeyGroupKind { C, L, EC, SHAKE }

/**
 * One editable target inside a physical key group (主键 / 手势 / EC 子动作).
 * [key] is stable inside the group and used by the editor sheet.
 */
data class EditTargetSpec(
    val key: String,
    val title: String,
    val specId: String,
    val section: String,
    val isMain: Boolean = false,
)

/**
 * Physical key group shown as one Studio/web-style summary card.
 * Mirrors the grouping used by the desktop app (KEY C1..C3 / KEY L1..L3 / EC 编码器 / 摇一摇).
 */
data class KeyGroupSpec(
    val id: String,
    val title: String,
    val kind: KeyGroupKind,
    val modeGroup: ModeGroup?,
    val targets: List<EditTargetSpec>,
) {
    val mainTarget: EditTargetSpec? get() = targets.firstOrNull { it.isMain }
    val mainSpec: LogicalKeySpec? get() = mainTarget?.let { LogicalKeyCatalog.find(it.specId) }

    fun target(key: String): EditTargetSpec? = targets.firstOrNull { it.key == key }

    fun specOf(target: EditTargetSpec): LogicalKeySpec =
        LogicalKeyCatalog.find(target.specId) ?: error("Unknown logical key: ${target.specId}")

    fun visibleTargets(mode: Int): List<EditTargetSpec> = when (kind) {
        KeyGroupKind.SHAKE -> targets
        KeyGroupKind.EC -> if (mode == 1) {
            targets.filter { it.key in EC_GESTURE_KEYS }
        } else {
            targets.filter { it.key in EC_NORMAL_KEYS }
        }
        KeyGroupKind.C, KeyGroupKind.L -> if (mode == 1) {
            targets.filter { it.section == SECTION_GESTURE }
        } else {
            targets.filter { it.isMain }
        }
    }

    companion object {
        const val SECTION_MAIN = "main"
        const val SECTION_GESTURE = "gesture"
        const val SECTION_ROTATE = "rotate"
        const val SECTION_PRESS = "press"
        const val SECTION_EXTRA = "extra"

        private val EC_NORMAL_KEYS = setOf("cw", "ccw", "press")
        private val EC_GESTURE_KEYS = setOf("cw", "ccw", "cwPress", "ccwPress", "tap", "dbl", "lng")
    }
}

object KeyGroupCatalog {
    val groups: List<KeyGroupSpec> = buildList {
        for (i in 0..2) {
            val n = i + 1
            add(
                KeyGroupSpec(
                    id = "c$n",
                    title = "KEY C$n",
                    kind = KeyGroupKind.C,
                    modeGroup = ModeGroup.entries[i],
                    targets = listOf(
                        EditTargetSpec("main", "主键", "c$n.key", KeyGroupSpec.SECTION_MAIN, isMain = true),
                        EditTargetSpec("tap", "单击", "c$n.tap", KeyGroupSpec.SECTION_GESTURE),
                        EditTargetSpec("dbl", "双击", "c$n.dbl", KeyGroupSpec.SECTION_GESTURE),
                        EditTargetSpec("lng", "长按", "c$n.lng", KeyGroupSpec.SECTION_GESTURE),
                    ),
                )
            )
        }
        for (i in 0..2) {
            val n = i + 1
            add(
                KeyGroupSpec(
                    id = "l$n",
                    title = "KEY L$n",
                    kind = KeyGroupKind.L,
                    modeGroup = ModeGroup.entries[3 + i],
                    targets = listOf(
                        EditTargetSpec("main", "主键", "l$n.key", KeyGroupSpec.SECTION_MAIN, isMain = true),
                        EditTargetSpec("tap", "单击", "l$n.tap", KeyGroupSpec.SECTION_GESTURE),
                        EditTargetSpec("dbl", "双击", "l$n.dbl", KeyGroupSpec.SECTION_GESTURE),
                        EditTargetSpec("lng", "长按", "l$n.lng", KeyGroupSpec.SECTION_GESTURE),
                    ),
                )
            )
        }
        add(
            KeyGroupSpec(
                id = "ec",
                title = "EC 编码器",
                kind = KeyGroupKind.EC,
                modeGroup = ModeGroup.EC_PRESS,
                targets = listOf(
                    EditTargetSpec("cw", "正转", "ec.cw", KeyGroupSpec.SECTION_ROTATE),
                    EditTargetSpec("ccw", "反转", "ec.ccw", KeyGroupSpec.SECTION_ROTATE),
                    EditTargetSpec("press", "按下", "ec.press", KeyGroupSpec.SECTION_PRESS),
                    EditTargetSpec("tap", "单击", "ec.press.tap", KeyGroupSpec.SECTION_GESTURE),
                    EditTargetSpec("dbl", "双击", "ec.press.dbl", KeyGroupSpec.SECTION_GESTURE),
                    EditTargetSpec("lng", "长按", "ec.press.lng", KeyGroupSpec.SECTION_GESTURE),
                    EditTargetSpec("cwPress", "按压正转", "ec.cw.press", KeyGroupSpec.SECTION_EXTRA),
                    EditTargetSpec("ccwPress", "按压反转", "ec.ccw.press", KeyGroupSpec.SECTION_EXTRA),
                ),
            )
        )
        add(
            KeyGroupSpec(
                id = "shake",
                title = "摇一摇",
                kind = KeyGroupKind.SHAKE,
                modeGroup = null,
                targets = listOf(
                    EditTargetSpec("main", "触发键", "shake.key", KeyGroupSpec.SECTION_MAIN, isMain = true),
                ),
            )
        )
    }

    fun find(id: String): KeyGroupSpec? = groups.firstOrNull { it.id == id }
}
