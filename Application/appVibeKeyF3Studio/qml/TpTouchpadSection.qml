import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

/* 12-28 对齐网页端 20-touchpad.js：
 *   1) “触摸板参数（卡片 独立）”：滑动行程 / 滑动时长 / 点击按压时长 三个滑条 + 恢复默认
 *   2) “自定义轨迹”：customSlots 里每个生效的触摸板自定义块各显示一个独立录制框
 *      (C/L 为当前卡片 card；EC 为 7..14 各动作块独立轨迹卡)
 * 参数仍走 keyConfig.tpProfiles[card]（0..6），自定义轨迹走各自 profileSlot。 */
ColumnLayout {
    id: sec
    property int card: 0
    property string cardLabel: ""
    property var customSlots: []
    property var profile: ({})
    spacing: 10

    readonly property var cardLabels: ["C1", "C2", "C3", "L1", "L2", "L3", "EC"]
    readonly property var paramDefs: [
        { key: "tp_travel_pct", label: "滑动行程", min: 10, max: 80, def: 45, unit: "%" },
        { key: "tp_duration_ms", label: "滑动时长", min: 60, max: 1000, def: 200, unit: "ms" },
        { key: "tp_tap_ms", label: "点击按压时长", min: 20, max: 400, def: 60, unit: "ms" }
    ]

    function cardTitle() {
        return (cardLabel && cardLabel.length > 0) ? cardLabel : (cardLabels[card] || "")
    }
    function clampVal(def, v) {
        var n = parseInt(v, 10)
        if (!isFinite(n)) n = def.def
        return Math.max(def.min, Math.min(def.max, n))
    }
    function reload() {
        var p = keyConfig.tpProfileForCard(card)
        if (!p) p = ({})
        profile = p
        for (var i = 0; i < paramRepeater.count; i++) {
            var item = paramRepeater.itemAt(i)
            if (item) {
                var def = paramDefs[i]
                var v = p[def.key]
                if (v === undefined || v === null) v = def.def
                item.setVal(v)
            }
        }
    }

    Connections {
        target: keyConfig
        function onTpProfilesChanged() { sec.reload() }
    }
    onCardChanged: Qt.callLater(sec.reload)
    onVisibleChanged: if (visible) Qt.callLater(sec.reload)
    Component.onCompleted: Qt.callLater(sec.reload)

    RowLayout {
        Layout.fillWidth: true
        spacing: 6
        Text {
            text: "触摸板参数（" + sec.cardTitle() + " 独立）"
            font.pointSize: 12
            font.bold: true
            color: "#333"
            Layout.fillWidth: true
            elide: Text.ElideRight
        }
        Rectangle {
            id: resetBtn
            width: 60; height: 24; radius: 6
            color: resetMa.pressed ? "#eef6f1" : (resetMa.containsMouse ? "#f4f9f6" : "white")
            border.color: resetMa.containsMouse ? "#07c160" : "#d0d8d4"
            border.width: 1
            Text {
                anchors.centerIn: parent
                text: "恢复默认"
                font.pointSize: 9
                color: resetMa.containsMouse ? "#07c160" : "#666"
            }
            MouseArea {
                id: resetMa
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                onClicked: keyConfig.resetTpDefaults(sec.card)
            }
        }
    }

    /* ---------- 三个参数滑条 ---------- */
    Repeater {
        id: paramRepeater
        model: sec.paramDefs
        delegate: RowLayout {
            id: paramRow
            property var def: modelData
            property alias sliderItem: sl
            Layout.fillWidth: true
            spacing: 8
            function setVal(v) {
                sl.value = sec.clampVal(def, v)
            }
            Text {
                text: paramRow.def.label
                font.pointSize: 10
                color: "#666"
                Layout.preferredWidth: 104
                elide: Text.ElideRight
            }
            Slider {
                id: sl
                Layout.fillWidth: true
                Layout.preferredHeight: 22
                from: paramRow.def.min
                to: paramRow.def.max
                stepSize: 1
                snapMode: Slider.SnapAlways
                onMoved: keyConfig.setTpParam(sec.card, paramRow.def.key, Math.round(value))
                background: Rectangle {
                    x: sl.leftPadding
                    y: sl.topPadding + sl.availableHeight / 2 - height / 2
                    implicitWidth: 120
                    implicitHeight: 4
                    width: sl.availableWidth
                    height: 4
                    radius: 2
                    color: "#e0e0e0"
                }
                handle: Rectangle {
                    x: sl.leftPadding + sl.visualPosition * (sl.availableWidth - width)
                    y: sl.topPadding + sl.availableHeight / 2 - height / 2
                    width: 14; height: 14; radius: 7
                    color: "#07c160"
                }
            }
            Text {
                text: Math.round(sl.value) + paramRow.def.unit
                font.pointSize: 10
                color: "#333"
                horizontalAlignment: Text.AlignRight
                Layout.preferredWidth: 44
            }
        }
    }

    /* ---------- 自定义轨迹：每个生效块一个独立录制框 ---------- */
    Repeater {
        model: sec.customSlots
        delegate: TpTrajectoryBox {
            Layout.fillWidth: true
            profileSlot: modelData.slot
            title: modelData.title
        }
    }
}