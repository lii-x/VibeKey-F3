import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

/* 12-28: 单条自定义轨迹录制框（每个 profileSlot 独立一份轨迹，EC 各动作块可各显示一个）。 */
ColumnLayout {
    id: box
    property int profileSlot: 0
    property string title: "自定义轨迹（按住鼠标绘制）"
    spacing: 8

    property bool recording: false
    property var rawPts: []
    property var curPts: []
    property int curCount: 0
    property int curInterval: 10
    property string infoStr: "未录制"

    property bool playing: false
    property var playDot: null
    property int playCount: 0
    property int playRecMs: 0
    property real playTotal: 1200
    property real playStartMs: 0
    property real playRing: 8

    function refreshInfo() {
        if (recording) {
            infoStr = (rawPts && rawPts.length > 0) ? ("录制中 · " + rawPts.length + " 点") : "录制中..."
        } else if (playing) {
            infoStr = "回放中... " + playCount + " 点 / " + playRecMs + "ms"
        } else if (curCount > 0) {
            infoStr = curCount + " 点 · " + curInterval + "ms/点 · " + ((curCount - 1) * curInterval) + "ms"
        } else {
            infoStr = "未录制"
        }
    }
    function stopPlayback() {
        playTimer.stop()
        playing = false
        playDot = null
        if (canvas) canvas.requestPaint()
    }
    function reload() {
        stopPlayback()
        if (recording) {
            recording = false
            rawPts = []
        }
        var p = keyConfig.tpProfileForCard(profileSlot)
        if (!p) p = ({})
        curPts = (p.tp_custom_pts !== undefined && p.tp_custom_pts !== null) ? p.tp_custom_pts : []
        curCount = (p.tp_custom_count !== undefined && p.tp_custom_count !== null) ? p.tp_custom_count : 0
        curInterval = (p.tp_custom_interval_ms !== undefined && p.tp_custom_interval_ms !== null) ? p.tp_custom_interval_ms : 10
        curCount = Math.min(curCount, Math.floor(curPts.length / 2))
        refreshInfo()
        if (canvas) canvas.requestPaint()
    }
    function normPoint(mx, my) {
        var size = Math.min(canvas.width, canvas.height)
        var pad = 10
        var inner = Math.max(1, size - pad * 2)
        var nx = Math.max(0, Math.min(1, (mx - pad) / inner))
        var ny = Math.max(0, Math.min(1, (my - pad) / inner))
        return { x: Math.round(nx * 32767), y: Math.round(ny * 32767) }
    }
    function startRecord(mx, my) {
        stopPlayback()
        var p = normPoint(mx, my)
        recording = true
        rawPts = [{ t: Date.now(), x: p.x, y: p.y }]
        refreshInfo()
        canvas.requestPaint()
    }
    function extendRecord(mx, my) {
        if (!recording || rawPts.length < 1) return
        var p = normPoint(mx, my)
        var last = rawPts[rawPts.length - 1]
        if (Math.abs(p.x - last.x) + Math.abs(p.y - last.y) < 60) return
        var arr = rawPts
        arr.push({ t: Date.now(), x: p.x, y: p.y })
        rawPts = arr
        refreshInfo()
        canvas.requestPaint()
    }
    function finishRecord() {
        if (!recording) return
        var raw = rawPts || []
        recording = false
        if (raw.length < 1) {
            rawPts = []
            refreshInfo()
            canvas.requestPaint()
            return
        }
        var dur = Math.max(0, raw[raw.length - 1].t - raw[0].t)
        var iv = Math.ceil(dur / 39)
        if (iv < 4) iv = 4
        if (iv > 100) iv = 100
        var n = 0
        var flat = []
        var j = 0
        var total = raw.length
        for (var k = 0; k < 40; k++) {
            var t = Math.min(dur, k * iv)
            while (j + 1 < total && (raw[j + 1].t - raw[0].t) <= t) j++
            var p0 = raw[j]
            var p1 = raw[Math.min(j + 1, total - 1)]
            var dt = p1.t - p0.t
            var f = dt > 0 ? ((raw[0].t + t) - p0.t) / dt : 0
            f = Math.max(0, Math.min(1, f))
            var x = Math.round(p0.x + (p1.x - p0.x) * f)
            var y = Math.round(p0.y + (p1.y - p0.y) * f)
            flat.push(Math.max(0, Math.min(32767, x)))
            flat.push(Math.max(0, Math.min(32767, y)))
            n++
            if (t >= dur) break
        }
        rawPts = []
        keyConfig.setTpCustomTrajectory(profileSlot, flat, iv)
        reload()
    }
    function clearRecord() {
        stopPlayback()
        recording = false
        rawPts = []
        keyConfig.clearTpCustomTrajectory(profileSlot)
        reload()
    }
    function startPlayback() {
        if (recording) return
        stopPlayback()
        var pts = curPts || []
        var cnt = Math.min(curCount, Math.floor(pts.length / 2))
        if (cnt < 1) {
            infoStr = "还没有录制轨迹，先在框内按住鼠标画一条"
            return
        }
        var iv = Math.max(4, curInterval || 10)
        playCount = cnt
        playRecMs = Math.max(0, (cnt - 1) * iv)
        playTotal = Math.max(1200, Math.min(4000, playRecMs * 2.5))
        playStartMs = Date.now()
        playing = true
        refreshInfo()
        playbackTick()
        playTimer.start()
    }
    function playbackTick() {
        if (!playing) return
        var pts = curPts || []
        var cnt = playCount
        if (cnt < 1 || pts.length < 2) return
        var elapsed = Date.now() - playStartMs
        var k = Math.min(1, elapsed / playTotal)
        var pos = k * (cnt - 1)
        var i0 = Math.floor(pos)
        var i1 = Math.min(cnt - 1, i0 + 1)
        var f = pos - i0
        var x = pts[i0 * 2] + (pts[i1 * 2] - pts[i0 * 2]) * f
        var y = pts[i0 * 2 + 1] + (pts[i1 * 2 + 1] - pts[i0 * 2 + 1]) * f
        playDot = { x: x, y: y }
        playRing = 8 + ((elapsed / 1000 * 18) % 12)
        canvas.requestPaint()
        if (k >= 1) {
            playTimer.stop()
            playing = false
            playDot = null
            refreshInfo()
            canvas.requestPaint()
        }
    }

    Connections {
        target: keyConfig
        function onTpProfilesChanged() { box.reload() }
    }
    onProfileSlotChanged: Qt.callLater(box.reload)
    onVisibleChanged: if (visible) Qt.callLater(box.reload)
    Component.onCompleted: Qt.callLater(box.reload)

    Text {
        text: box.title
        font.pointSize: 12
        font.bold: true
        color: "#333"
        Layout.fillWidth: true
    }

    Item {
        Layout.fillWidth: true
        Layout.preferredHeight: 220
        Rectangle {
            id: padFrame
            width: 220; height: 220
            anchors.horizontalCenter: parent.horizontalCenter
            radius: 10
            color: "#f2f3f5"
            border.color: "#e3e6e8"
            border.width: 1

            Canvas {
                id: canvas
                anchors.fill: parent
                onPaint: {
                    var ctx = getContext("2d")
                    ctx.reset()
                    var W = width, H = height
                    if (W <= 2 || H <= 2) return
                    var pad = 10
                    var innerW = Math.max(1, W - pad * 2)
                    var innerH = Math.max(1, H - pad * 2)
                    function mx(x) { return pad + Math.max(0, Math.min(1, x / 32767)) * innerW }
                    function my(y) { return pad + Math.max(0, Math.min(1, y / 32767)) * innerH }

                    if (box.recording && box.rawPts && box.rawPts.length > 0) {
                        var raw = box.rawPts
                        ctx.beginPath()
                        for (var i = 0; i < raw.length; i++) {
                            var rx = mx(raw[i].x), ry = my(raw[i].y)
                            if (i === 0) ctx.moveTo(rx, ry); else ctx.lineTo(rx, ry)
                        }
                        ctx.strokeStyle = "#07c160"
                        ctx.lineWidth = 3
                        ctx.lineCap = "round"
                        ctx.lineJoin = "round"
                        ctx.stroke()
                        var sx = mx(raw[0].x), sy = my(raw[0].y)
                        ctx.beginPath(); ctx.arc(sx, sy, 4, 0, Math.PI * 2); ctx.fillStyle = "#07c160"; ctx.fill()
                        var ex = mx(raw[raw.length - 1].x), ey = my(raw[raw.length - 1].y)
                        ctx.beginPath(); ctx.arc(ex, ey, 5, 0, Math.PI * 2)
                        ctx.fillStyle = "#e6f5ec"; ctx.fill()
                        ctx.strokeStyle = "#07c160"; ctx.lineWidth = 2; ctx.stroke()
                    } else {
                        var pts = box.curPts || []
                        var cnt = Math.min(box.curCount, Math.floor(pts.length / 2))
                        if (cnt > 0) {
                            ctx.beginPath()
                            for (var j = 0; j < cnt; j++) {
                                var px = mx(pts[j * 2]), py = my(pts[j * 2 + 1])
                                if (j === 0) ctx.moveTo(px, py); else ctx.lineTo(px, py)
                            }
                            ctx.strokeStyle = "#07c160"
                            ctx.lineWidth = 2.5
                            ctx.lineCap = "round"
                            ctx.lineJoin = "round"
                            ctx.stroke()
                            var s0x = mx(pts[0]), s0y = my(pts[1])
                            ctx.beginPath(); ctx.arc(s0x, s0y, 4, 0, Math.PI * 2); ctx.fillStyle = "#07c160"; ctx.fill()
                            var e0x = mx(pts[(cnt - 1) * 2]), e0y = my(pts[(cnt - 1) * 2 + 1])
                            ctx.beginPath(); ctx.arc(e0x, e0y, 4, 0, Math.PI * 2)
                            ctx.fillStyle = "white"; ctx.fill()
                            ctx.strokeStyle = "#07c160"; ctx.lineWidth = 2; ctx.stroke()
                        }
                        if (box.playDot) {
                            var dx = mx(box.playDot.x), dy = my(box.playDot.y)
                            ctx.beginPath(); ctx.arc(dx, dy, box.playRing, 0, Math.PI * 2)
                            ctx.strokeStyle = "rgba(255,152,0,0.35)"; ctx.lineWidth = 2; ctx.stroke()
                            ctx.beginPath(); ctx.arc(dx, dy, 7, 0, Math.PI * 2)
                            ctx.fillStyle = "#ff9800"; ctx.fill()
                            ctx.strokeStyle = "white"; ctx.lineWidth = 2; ctx.stroke()
                        }
                    }
                }
            }

            MouseArea {
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.CrossCursor
                preventStealing: true
                onPressed: function(mouse) { box.startRecord(mouse.x, mouse.y) }
                onPositionChanged: function(mouse) { box.extendRecord(mouse.x, mouse.y) }
                onReleased: box.finishRecord()
                onCanceled: box.finishRecord()
            }
        }
    }

    RowLayout {
        Layout.fillWidth: true
        spacing: 8
        Text {
            text: box.infoStr
            font.pointSize: 9
            color: "#888"
            Layout.fillWidth: true
            elide: Text.ElideRight
        }
        Rectangle {
            id: clearBtn
            width: 46; height: 24; radius: 6
            color: clearMa.pressed ? "#eef6f1" : (clearMa.containsMouse ? "#f4f9f6" : "white")
            border.color: clearMa.containsMouse ? "#07c160" : "#d0d8d4"
            border.width: 1
            opacity: box.recording ? 0.45 : 1
            Text {
                anchors.centerIn: parent
                text: "清除"
                font.pointSize: 9
                color: clearMa.containsMouse ? "#07c160" : "#666"
            }
            MouseArea {
                id: clearMa
                anchors.fill: parent
                hoverEnabled: true
                enabled: !box.recording
                cursorShape: Qt.PointingHandCursor
                onClicked: box.clearRecord()
            }
        }
        Rectangle {
            id: playBtn
            width: 60; height: 24; radius: 6
            color: playMa.pressed ? "#eef6f1" : (playMa.containsMouse ? "#f4f9f6" : "white")
            border.color: playMa.containsMouse ? "#07c160" : "#d0d8d4"
            border.width: 1
            opacity: box.recording ? 0.45 : 1
            Text {
                anchors.centerIn: parent
                text: "预览回放"
                font.pointSize: 9
                color: playMa.containsMouse ? "#07c160" : "#666"
            }
            MouseArea {
                id: playMa
                anchors.fill: parent
                hoverEnabled: true
                enabled: !box.recording
                cursorShape: Qt.PointingHandCursor
                onClicked: box.startPlayback()
            }
        }
    }

    Timer {
        id: playTimer
        interval: 16
        repeat: true
        onTriggered: box.playbackTick()
    }
}