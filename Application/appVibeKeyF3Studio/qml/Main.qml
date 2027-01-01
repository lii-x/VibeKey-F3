import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Dialogs
import QtQuick.Window

ApplicationWindow {
    id: root
    /* 12-21: USB 为固件独立第 4 槽（slot 3，独立 Flash 页 0x1232D000）；
     * 槽位下拉选「USB」= keyConfig.setSlot(3)，按 slot=3 独立读写；
     * usbSlotView 仅用于界面显示判断（USB 槽模式下模式框显示「USB 键鼠 + 麦克风」）。 */
    readonly property bool usbSlotView: keyConfig.slot === 3
    property int lastUsbAudioMode: 0
    visible: false
    /* ★ 10-05: 由 660×600 放大 —— 对齐网页端的设计尺度(web_config 的
     * --design-w: 752px, --app-max-w: 1180px)。原尺寸下三列卡片明显偏挤,
     * 用户反馈"主页面显得小"。
     * ★ 10-05 二调: 780×700 宽高比 ≈1.11 偏"方", 用户反馈"比例不协调、要宽一点"
     *   ⇒ 加宽到 960 (宽高比 ≈1.37), 横向更舒展, 三列卡片有呼吸感。
     * 只改这两行即可(布局是 Layout 体系, 会自动伸缩)。 */
    width: 960
    height: 700
    title: "VibeKey-F3 Studio 工作台"
    color: "transparent"
    // 透明背景已由 color: "transparent" 实现；
    // 切勿在此加 Qt.WA_TranslucentBackground —— 其值 0x08000000 等于
    // Qt::BypassWindowManagerHint，会导致 Windows 不创建任务栏条目（图标缺失）。
    flags: Qt.FramelessWindowHint | Qt.Window

    property string cfgStatusMsg: ""    // 状态栏消息
    property bool cfgStatusError: false // 状态栏消息是否为错误(红色显示, 08-27: OTA 失败醒目提示)
    property bool isMaximized: false    // 记录窗口是否处于最大化状态
    property real savedX: 100
    property real savedY: 100
    property real savedW: root.width
    property real savedH: root.height

    function toggleMaximize() {
        if (isMaximized) {
            root.x = savedX; root.y = savedY
            root.width = savedW; root.height = savedH
            isMaximized = false
        } else {
            savedX = root.x; savedY = root.y
            savedW = root.width; savedH = root.height
            root.x = 0; root.y = 0
            root.width = screen.width; root.height = screen.height
            isMaximized = true
        }
    }

    /* macOS 绿灯：进入/退出系统全屏（与 Windows 的 toggleMaximize 区分） */
    function toggleFullScreenMac() {
        if (root.visibility === Window.FullScreen)
            root.showNormal()
        else
            root.showFullScreen()
    }
    property int refreshKeyTick: 0
    property int currentTab: 1
    /* 切走固件升级页后清掉已结束的进度卡片/旧状态；传输进行中不打断，
     * 等它在后台结束后再清，保证切回来不残留旧结果。 */
    onCurrentTabChanged: {
        if (currentTab !== 0 && !otaManager.transferring)
            otaManager.clearResult()
    }
    Connections {
        target: otaManager
        function onTransferringChanged() {
            if (!otaManager.transferring && root.currentTab !== 0)
                otaManager.clearResult()
        }
    }
    property int otaSrcMode: 0       // 0=本地文件 1=网络获取
    /* 12-23: 固件升级通道 —— 0=自动(USB 优先, 只连蓝牙走蓝牙) 1=USB 串口 2=蓝牙 BLE */
    property int otaLinkMode: 0
    /* 蓝牙 BLE OTA 仅支持设备固件 >= 2.0.0（旧固件无 BLE OTA 服务）。 */
    function fwVersionAtLeast(v, major, minor, patch) {
        if (!v) return false
        var m = String(v).match(/(\d+)\.(\d+)(?:\.(\d+))?/)
        if (!m) return false
        var a = parseInt(m[1]), b = parseInt(m[2]), c = parseInt(m[3] || "0")
        return a > major || (a === major && (b > minor || (b === minor && c >= patch)))
    }
    /* USB 独立槽位功能从固件 2.0.0 开始支持；低版本在槽位下拉里隐藏。 */
    property bool usbSlotSupported: root.fwVersionAtLeast(root.curFwVersion(), 2, 0, 0)
    function otaBleVersionSupported() {
        return fwVersionAtLeast(root.curFwVersion(), 2, 0, 0)
    }
    function otaChannelEffective() {
        if (otaLinkMode === 1) return "usb"
        if (otaLinkMode === 2) return "ble"
        return portDetector.deviceConnected ? "usb" : "ble"
    }
    function otaChannelTransportReady() {
        var ch = otaChannelEffective()
        return ch === "usb" ? portDetector.deviceConnected : lightMonitor.bleConnected
    }
    function otaChannelUnsupported() {
        return otaChannelEffective() === "ble" && root.curFwVersion() !== ""
               && !root.otaBleVersionSupported()
    }
    function otaChannelReady() {
        return otaChannelTransportReady() && !root.otaChannelUnsupported()
    }
    function otaChannelLabel() {
        var ch = otaChannelEffective()
        if (ch === "usb") return "USB 串口"
        return "蓝牙 BLE"
    }
    /* 09-13: 固件更新提醒 —— 已点"稍后"的固件版本(同一版本不再弹窗打扰; 换新版会再提醒) */
    property string fwNoticeDismissed: ""

    /* 09-14: 固件版本/在线判定 —— USB 优先, 只连蓝牙时用 BLE 透传的版本(与 USB 同源) */
    function curFwVersion() {
        if (portDetector.deviceVersion) return portDetector.deviceVersion
        if (lightMonitor.bleDeviceVersion) return lightMonitor.bleDeviceVersion
        return ""
    }
    function deviceOnline() {
        return portDetector.deviceConnected || lightMonitor.bleConnected
    }
    /* 09-07: EC 编码器"按下"模式与当前手势 —— 根作用域共享(按键配置卡 + 弹窗都用同一份) */
    property int ecPressMode: 0       // 0=常规 1=手势(弹窗编辑器状态; 打开弹窗/读取完成时从数据同步)
    property int ecPressGesture: 0    // 0=单击 1=双击 2=长按
    /* 触摸板手势(固件 keycode: 1上滑 2下滑 3左滑 4右滑 5点击 6自定义轨迹; 仅 hid_mode=1 触摸板模式可选) */
    readonly property var tpGestureModel: [
        { label: "上滑", v: 1 },
        { label: "下滑", v: 2 },
        { label: "左滑", v: 3 },
        { label: "右滑", v: 4 },
        { label: "点击", v: 5 },
        { label: "自定义轨迹", v: 6 }
    ]
    function actionTypeModelWithTouchpad(base) {
        var b = base ? base.slice() : []
        if (keyConfig.hidMode === 1)
            b.push({ label: "触摸板手势", v: "touchpad" })
        return b
    }
    function tpGestureName(code) {
        if (code === 1) return "上滑"
        if (code === 2) return "下滑"
        if (code === 3) return "左滑"
        if (code === 4) return "右滑"
        if (code === 5) return "点击"
        if (code === 6) return "自定义轨迹"
        return "手势" + code
    }
    /* 09-07: EC 主卡模式显示【数据派生】—— 对齐 C/L 键徽标策略(直接绑数据源,
     * 随 ecKeysChanged 通知自动刷新), 不再依赖 configReadComplete 一次性事件:
     * 首次自动读取若早于 QML Connections 就绪而丢事件, 旧逻辑(仅 4 个手工赋值点
     * 同步 ecPressMode)会让主卡永远卡在默认"常规模式"。 */
    property bool ecPressModeGesture: {
        var _m = keyConfig.ecPressKey
        if (!_m) return false
        var md = _m.ec_mode
        if (md === 0 || md === 1) return md === 1
        /* 0xFF/字段缺失(旧 worker, 理论已被 C++ withDefaults 补 0): 按双击/长按派生 */
        return (_m.dbl_action !== undefined && _m.dbl_action !== "none") ||
               (_m.lng_action !== undefined && _m.lng_action !== "none")
    }
    function fmtSizeBytes(b) {
        if (!b || b < 0) return ""
        if (b >= 1048576) return (b / 1048576).toFixed(1) + " MB"
        if (b >= 1024) return (b / 1024).toFixed(0) + " KB"
        return b + " B"
    }
    function fmtOtaDate(d) {
        // Gitee ISO8601 -> "MM-DD HH:MM"
        if (!d) return ""
        var m = d.match(/^(\d{4})-(\d{2})-(\d{2})[T ](\d{2}):(\d{2})/)
        if (m) return m[2] + "-" + m[3] + " " + m[4] + ":" + m[5]
        return d
    }
    /* 发行说明(release body)的轻量清洗 —— 与网页端 otaNotesHtml 保持一致:
     * 去掉 Markdown 的 # 标题符、**粗体**、`行内代码`、列表符号, 保留换行。
     * 不上 Markdown 解析器: QML 里只需要"能读", 而且引入依赖不值当。 */
    function fmtNotes(s) {
        if (!s) return ""
        var t = String(s).replace(/\r\n?/g, "\n")
        t = t.replace(/^[ \t]{0,3}#{1,6}[ \t]*/gm, "")
        t = t.replace(/\*\*([^*]+)\*\*/g, "$1")
        t = t.replace(/`([^`]+)`/g, "$1")
        t = t.replace(/^[ \t]{0,3}[-*+][ \t]+/gm, "· ")
        t = t.replace(/\n{3,}/g, "\n\n")
        return t.replace(/^\s+|\s+$/g, "")
    }
    /* 有效电量：只有对应通道"确实已连接"时才采信它的电量。
     * 12-19 修复 bug：原来只看数值 >= 0 —— 断开后 C++ 侧残留的旧电量仍会被显示
     * （实测状态已"未连接"，电量图标却还挂着 48%）。USB 已连优先用 USB 电量，
     * 否则用 BLE 电量；两边都没连一律 -1（所有 batteryIndicator 的 visible 都依赖它）。 */
    property int effectiveBatteryPercent: {
        if (portDetector.deviceConnected && portDetector.batteryPercent >= 0)
            return portDetector.batteryPercent
        if (lightMonitor.bleConnected && lightMonitor.bleBatteryPercent >= 0)
            return lightMonitor.bleBatteryPercent
        return -1
    }

    /* 电池电量图标：连续填充(100% 填满)，图标小且靠近设备名；未知时显示"未知" */
    Component {
        id: batteryIndicator
        RowLayout {
            id: batteryRow
            spacing: 4
            Layout.alignment: Qt.AlignVCenter
            property color levelColor: root.effectiveBatteryPercent >= 0
                                        ? (root.effectiveBatteryPercent <= 20 ? "#ff4d4f"
                                        : (root.effectiveBatteryPercent <= 45 ? "#fa9d3b" : "#07c160"))
                                        : "#999"
            Item {
                width: 24; height: 12
                Rectangle {
                    x: 0; y: 0; width: 22; height: 12; radius: 3
                    color: "white"; border.color: "#cccccc"; border.width: 1
                }
                Rectangle {
                    x: 22; y: 4; width: 2; height: 4; radius: 1
                    color: "#cccccc"
                }
                Rectangle {
                    x: 2; y: 2
                    width: Math.max(0, Math.min(18, (root.effectiveBatteryPercent >= 0 ? root.effectiveBatteryPercent : 0) * 18 / 100))
                    height: 8; radius: 2
                    color: batteryRow.levelColor
                }
            }
            Text {
                text: root.effectiveBatteryPercent >= 0 ? (root.effectiveBatteryPercent + "%") : "未知"
                font.pointSize: 11
                color: batteryRow.levelColor
            }
        }
    }

    /* 11-24: macOS 用 Mac 的按键叫法, 与 Windows 版差异化:
     *   Command / Option / Control / Shift(不再出现 LWin/RAlt 这类 HID 名),
     *   并保留左右手 —— 捕获侧由 MacModifierWatcher 提供物理 keyCode。
     * 例: 右Command+J = 右 Command + J; 左Option = 左 Option。
     * Windows 继续用 LCtrl/RAlt 全名(保留左右手区分)。 */
    readonly property bool isMacOS: Qt.platform.os === "osx" || Qt.platform.os === "macos"

    function hidModifierName(mod) {
        var modKeys = []
        if (isMacOS) {
            /* 同侧按 Apple 习惯排序: Control, Option, Shift, Command */
            if (mod & 0x01) modKeys.push("左Control")
            if (mod & 0x04) modKeys.push("左Option")
            if (mod & 0x02) modKeys.push("左Shift")
            if (mod & 0x08) modKeys.push("左Command")
            if (mod & 0x10) modKeys.push("右Control")
            if (mod & 0x40) modKeys.push("右Option")
            if (mod & 0x20) modKeys.push("右Shift")
            if (mod & 0x80) modKeys.push("右Command")
            return modKeys.join("+")
        }
        if (mod & 0x01) modKeys.push("LCtrl")
        if (mod & 0x02) modKeys.push("LShift")
        if (mod & 0x04) modKeys.push("LAlt")
        if (mod & 0x08) modKeys.push("LWin")
        if (mod & 0x10) modKeys.push("RCtrl")
        if (mod & 0x20) modKeys.push("RShift")
        if (mod & 0x40) modKeys.push("RAlt")
        if (mod & 0x80) modKeys.push("RWin")
        return modKeys.join("+")
    }

    function hidKeyName(code) {
        /* 11-24: 这几个键在 Mac 上叫法与 PC 不同(Return / Escape / Delete /
         * Forward Delete / Page Up / Page Down), 其余沿用通用 HID 名。 */
        if (isMacOS) {
            var macNames = {
                40: "Return", 41: "Escape", 42: "Delete", 76: "Forward Delete",
                75: "Page Up", 78: "Page Down"
            }
            if (macNames[code] !== undefined) return macNames[code]
        }
        var pairs = [
            [4,"A"],[5,"B"],[6,"C"],[7,"D"],[8,"E"],[9,"F"],[10,"G"],[11,"H"],[12,"I"],[13,"J"],
            [14,"K"],[15,"L"],[16,"M"],[17,"N"],[18,"O"],[19,"P"],[20,"Q"],[21,"R"],[22,"S"],
            [23,"T"],[24,"U"],[25,"V"],[26,"W"],[27,"X"],[28,"Y"],[29,"Z"],
            [30,"1"],[31,"2"],[32,"3"],[33,"4"],[34,"5"],[35,"6"],[36,"7"],[37,"8"],[38,"9"],[39,"0"],
            [40,"Enter"],[41,"Esc"],[42,"Backspace"],[43,"Tab"],[44,"Space"],
            [45,"-"],[46,"="],[47,"["],[48,"]"],[49,"\\"],
            [51,";"],[52,"'"],[53,"`"],[54,","],[55,"."],[56,"/"],
            [58,"F1"],[59,"F2"],[60,"F3"],[61,"F4"],[62,"F5"],[63,"F6"],
            [64,"F7"],[65,"F8"],[66,"F9"],[67,"F10"],[68,"F11"],[69,"F12"],
            [73,"Insert"],[74,"Home"],[75,"PageUp"],[76,"Delete"],[77,"End"],[78,"PageDown"],
            /* 12-10: 方向键改用箭头符号(与网页端 HID_KEYS 一致)。原来是 Right/Left/Down/Up
             * 英文, 中文界面里显得突兀, 而且在窄框里更容易被 elide 截断。 */
            [79,"→"],[80,"←"],[81,"↓"],[82,"↑"]
        ]
        for (var i = 0; i < pairs.length; i++) {
            if (pairs[i][0] === code) return pairs[i][1]
        }
        return "?"
    }

    function formatShortcut(mod, kc) {
        var modStr = hidModifierName(mod)
        var keyStr = hidKeyName(kc)
        if (modStr && kc > 0) return modStr + "+" + keyStr
        if (modStr) return modStr
        if (kc > 0) return keyStr
        return ""
    }

    function getKeyShortcutText(ki) {
        var kc = keyConfig.keyConfigs
        if (ki < kc.length) {
            var t = formatShortcut(kc[ki].modifier, kc[ki].keycode)
            if (t.length > 0) return t
        }
        return "未设置"
    }

    /* 09-07: C 键手势 —— gesture 1=双击(dbl) 2=长按(lng) 固定前缀 dbl_/lng_;
     * gesture 0: 常规模式编辑主键 keys[](""), 手势模式编辑独立"单击"块 tap_ ——
     * 两者分开存储, 改手势单击【不会】影响常规模式键, 反之亦然。 */
    function cGesturePfx(ki, g) {
        if (g === 1) return "dbl_"
        if (g === 2) return "lng_"
        return cKeyIsRegular(ki) ? "" : "tap_"
    }
    function cKeyField(ki, g, field) {
        var cfg = (keyConfig.keyConfigs && keyConfig.keyConfigs[ki]) ? keyConfig.keyConfigs[ki] : null
        if (!cfg) return undefined
        return cfg[cGesturePfx(ki, g) + field]
    }
    function cKeyKeycode(ki, g) { return cKeyField(ki, g, "keycode") || 0 }
    function cKeyActionValue(ki, g) {
        var action = cKeyField(ki, g, "action")
        var kc = cKeyKeycode(ki, g)
        if (action === "mouse") {
            if (kc === 1) return "mouse_left"
            if (kc === 2) return "mouse_right"
            if (kc === 4) return "mouse_middle"
            if (kc === 5) return "wheel_up"
            if (kc === 6) return "wheel_down"
            return "mouse_left"
        }
        if (action === "airmouse") return "airmouse"
        if (action === "keyboard") return "keyboard"
        if (action === "multimedia") return "multimedia"
        if (action === "touchpad") return "touchpad"
        return "none"
    }
    /* 09-07: C 键模式判定 —— 读上位机【显式落盘】模式 c_mode(0=常规直通 1=手势)。
     * 常规模式: 按下即发/松开即发, 无视双击/长按配置(存而不用, 固件也按此执行)。
     * 旧数据/未读到(无 c_mode 字段)时按旧规则派生: 双击/长按都未设 -> 常规。 */
    function cKeyIsRegular(ki) {
        var cfg = (keyConfig.keyConfigs && keyConfig.keyConfigs[ki]) ? keyConfig.keyConfigs[ki] : null
        if (cfg && (cfg.c_mode === 0 || cfg.c_mode === 1))
            return cfg.c_mode === 0
        return cKeyField(ki, 1, "action") === "none" && cKeyField(ki, 2, "action") === "none"
    }
    function cKeyStatusText(ki, g) {
        var action = cKeyField(ki, g, "action")
        var kc = cKeyKeycode(ki, g)
        if (action === "mouse") {
            if (kc === 1) return "鼠标·左键"
            if (kc === 2) return "鼠标·右键"
            if (kc === 4) return "鼠标·中键"
            if (kc === 5) return "鼠标·滚轮上"
            if (kc === 6) return "鼠标·滚轮下"
            return "鼠标键"
        }
        if (action === "airmouse")
            return "空中鼠标·" + airMouseModeLabel(keyConfig.airMouseMode)
        if (action === "touchpad") return "触摸板·" + tpGestureName(kc)
        if (action === "multimedia") return "多媒体:" + mmCodeName(kc)
        if (action === "keyboard") {
            var t = formatShortcut(cKeyField(ki, g, "modifier") || 0, kc)
            if (t.length > 0) return t
            return "未设置"
        }
        return "未设置"
    }
    /* C 卡摘要: 仅列已设置的手势(未设置不占位, 避免卡片过宽截断)。
     * 09-07: 常规(直通)模式只展示单击动作(双击/长按存而不用, 固件无视),
     * 摘要加"直通"前缀说明按下即发/松开即发, 不再罗列被忽略的手势配置。 */
    function cCardSummaryText(ki) {
        var t0 = cKeyStatusText(ki, 0)
        if (cKeyIsRegular(ki))
            return t0 !== "未设置" ? "直通 · " + t0 : "未设置"
        var parts = []
        var labels = ["单击", "双击", "长按"]
        for (var g = 0; g < 3; g++) {
            var t = cKeyStatusText(ki, g)
            if (t !== "未设置") parts.push(labels[g] + ":" + t)
        }
        return parts.length > 0 ? parts.join("  ") : "未设置"
    }

    /* 09-05 L2/L3/L1 侧键展示辅助（which: 0=L2 1=L3 2=L1，读 l2Key/l3Key/l1Key map） */
    function lKeyMap(which) {
        return which === 0 ? keyConfig.l2Key : which === 1 ? keyConfig.l3Key : keyConfig.l1Key
    }
    function airMouseModeLabel(mode) {
        if (mode === 0) return "单击切换"
        if (mode === 2) return "短按/长按"
        return "按住移动"
    }
    function lKeyStatusText(which) {
        var m = lKeyMap(which)
        if (m.action === "airmouse")
            return "空中鼠标 · " + airMouseModeLabel(keyConfig.airMouseMode)
        if (m.action === "touchpad") return "触摸板·" + tpGestureName(m.keycode)
        if (m.action === "mouse") {
            if (m.keycode === 1) return "鼠标·左键"
            if (m.keycode === 2) return "鼠标·右键"
            if (m.keycode === 4) return "鼠标·中键"
            if (m.keycode === 5) return "鼠标·滚轮上"
            if (m.keycode === 6) return "鼠标·滚轮下"
        }
        if (m.action === "multimedia") return "多媒体:" + mmCodeName(m.keycode)
        if (m.action === "keyboard") {
            var t = formatShortcut(m.modifier, m.keycode)
            if (t.length > 0) return t
            return "未设置"
        }
        return "无动作"
    }
    /* 弹窗"快捷键"行: C 键读 keyConfigs, L1(索引 3)/L2/L3(索引 5/6) 读 l1Key/l2Key/l3Key */
    function keyStatusText(ki) {
        if (ki === 3) return lKeyStatusText(2)
        if (ki >= 5) return lKeyStatusText(ki - 5)
        return getKeyShortcutText(ki)
    }
    /* ===================== 09-07: L1/L2/L3 模式 + 三手势辅助 =====================
     * 与 C 键同架构: 每键显式模式(l_mode 0=常规直通 1=手势)。手势字段存于同一
     * l1Key/l2Key/l3Key map: 单击=tap_* 双击=dbl_* 长按=lng_*(固件 l*_tap/dbl/lng_key)。
     * which: 0=L2 1=L3 2=L1。L1(which==2)手势允许 airmouse(用户要求)。 */
    function lGestureField(which, g, field) {
        var m = lKeyMap(which)
        if (!m) return undefined
        var p = g === 1 ? "dbl_" : g === 2 ? "lng_" : "tap_"
        return m[p + field]
    }
    /* 模式判定: 显式 l_mode 优先(0=常规 1=手势); 旧数据无字段 -> 派生(双击/长按
     * 任一真实动作即手势, 与固件 key_config_get_l_mode 一致)。 */
    function lKeyIsRegular(which) {
        var m = lKeyMap(which)
        if (m && (m.l_mode === 0 || m.l_mode === 1))
            return m.l_mode === 0
        var d = lGestureField(which, 1, "action")
        var n = lGestureField(which, 2, "action")
        return (!d || d === "none") && (!n || n === "none")
    }
    function lKeyGestureStatusText(which, g) {
        var action = lGestureField(which, g, "action")
        var kc = lGestureField(which, g, "keycode") || 0
        if (action === "mouse") {
            if (kc === 1) return "鼠标·左键"
            if (kc === 2) return "鼠标·右键"
            if (kc === 4) return "鼠标·中键"
            if (kc === 5) return "鼠标·滚轮上"
            if (kc === 6) return "鼠标·滚轮下"
            return "鼠标键"
        }
        if (action === "airmouse")
            return "空中鼠标·" + airMouseModeLabel(keyConfig.airMouseMode)
        if (action === "touchpad") return "触摸板·" + tpGestureName(kc)
        if (action === "multimedia") return "多媒体:" + mmCodeName(kc)
        if (action === "keyboard") {
            var t = formatShortcut(lGestureField(which, g, "modifier") || 0, kc)
            if (t.length > 0) return t
            return "未设置"
        }
        return "未设置"
    }
    /* L 卡摘要: 常规(直通)模式只展示主键动作(加"直通"前缀, 手势配置存而不用);
     * 手势模式按已设置的单击/双击/长按罗列(未设置不占位)。 */
    function lKeySummaryText(which) {
        if (lKeyIsRegular(which)) {
            var t = lKeyStatusText(which)
            if (t === "无动作") return "无动作"
            if (t === "未设置") return "未设置"
            return "直通 · " + t
        }
        var parts = []
        var labels = ["单击", "双击", "长按"]
        for (var g = 0; g < 3; g++) {
            var s = lKeyGestureStatusText(which, g)
            if (s !== "未设置") parts.push(labels[g] + ":" + s)
        }
        return parts.length > 0 ? parts.join("  ") : "未设置"
    }
    /* L 手势组合框当前语义值(action+keycode -> mouse_left/wheel_up/airmouse...) */
    function lKeyGestureActionValue(which, g) {
        var action = lGestureField(which, g, "action")
        var kc = lGestureField(which, g, "keycode") || 0
        if (action === "airmouse") return "airmouse"
        if (action === "mouse") {
            if (kc === 1) return "mouse_left"
            if (kc === 2) return "mouse_right"
            if (kc === 4) return "mouse_middle"
            if (kc === 5) return "wheel_up"
            if (kc === 6) return "wheel_down"
            return "mouse_left"
        }
        if (action === "keyboard") return "keyboard"
        if (action === "multimedia") return "multimedia"
        if (action === "touchpad") return "touchpad"
        return "none"
    }
    /* L2/L3/L1 动作组合框当前值(action+keycode -> 组合框语义值) */
    function lKeyActionValue(which) {
        var m = lKeyMap(which)
        if (m.action === "airmouse") return "airmouse"
        if (m.action === "mouse") {
            if (m.keycode === 1) return "mouse_left"
            if (m.keycode === 2) return "mouse_right"
            if (m.keycode === 4) return "mouse_middle"
            if (m.keycode === 5) return "wheel_up"
            if (m.keycode === 6) return "wheel_down"
        }
        if (m.action === "keyboard") return "keyboard"
        if (m.action === "multimedia") return "multimedia"
        if (m.action === "touchpad") return "touchpad"
        return "none"
    }

    /* 09-05: EC 编码器三手势展示/取值辅助（g: 0=顺时针 1=按下 2=逆时针）
     * 10-04: 手势模式新增 3=按压滚动上 4=按压滚动下（数据源 ecCwPressKey/ecCcwPressKey）。
     * 三处展示/取值辅助（ecGestureText/ecActionValue/弹窗 syncCombo）都走本函数, 一处扩展全通。 */
    function ecGestureMap(g) {
        if (g === 3) return keyConfig.ecCwPressKey
        if (g === 4) return keyConfig.ecCcwPressKey
        return g === 0 ? keyConfig.ecCwKey : g === 1 ? keyConfig.ecPressKey : keyConfig.ecCcwKey
    }
    function ecMmKeyText(kc) {
        if (kc === 0xE9) return "音量+"
        if (kc === 0xEA) return "音量-"
        if (kc === 0xE2) return "静音"
        if (kc === 0xCD) return "播放/暂停"
        if (kc === 0xB7) return "停止"
        if (kc === 0xB6) return "上一曲"
        if (kc === 0xB5) return "下一曲"
        return "多媒体键"
    }
    /* 10-04: EC 弹窗行标题 —— 手势模式下"旋转上/下"改称"常规滚动上/下"(参考图),
     * 并新增"按压滚动上/下"两行; 常规模式保持"旋转 上/下"不变。 */
    function ecRowLabel(g) {
        if (g === 3) return "按压滚动上"
        if (g === 4) return "按压滚动下"
        if (g === 1) return "按下"
        if (ecPressMode === 1) return g === 0 ? "常规滚动上" : "常规滚动下"
        return g === 0 ? "旋转 上" : "旋转 下"
    }
    function ecGestureText(g) {
        var m = ecGestureMap(g)
        if (m.action === "airmouse")
            return "空中鼠标·" + airMouseModeLabel(keyConfig.airMouseMode)
        if (m.action === "touchpad") return "触摸板·" + tpGestureName(m.keycode)
        if (m.action === "mouse") {
            if (m.keycode === 5) return "鼠标·滚轮上"
            if (m.keycode === 6) return "鼠标·滚轮下"
            if (m.keycode === 1) return "鼠标·左键"
            if (m.keycode === 2) return "鼠标·右键"
            if (m.keycode === 4) return "鼠标·中键"
        }
        if (m.action === "multimedia") return "多媒体·" + ecMmKeyText(m.keycode)
        if (m.action === "keyboard") {
            var t = formatShortcut(m.modifier, m.keycode)
            if (t.length > 0) return t
            return "未设置"
        }
        return "无动作"
    }
    function mmCodeName(kc) {
        if (kc === 0xE9) return "音量+"
        if (kc === 0xEA) return "音量-"
        if (kc === 0xE2) return "静音"
        if (kc === 0xCD) return "播放/暂停"
        if (kc === 0xB6) return "上一曲"
        if (kc === 0xB5) return "下一曲"
        if (kc === 0xB7) return "停止"
        return "?"
    }
    function ecActionValue(g) {
        var m = ecGestureMap(g)
        if (m.action === "airmouse") return "airmouse"
        if (m.action === "mouse") {
            if (m.keycode === 5) return "wheel_up"
            if (m.keycode === 6) return "wheel_down"
            if (m.keycode === 1) return "mouse_left"
            if (m.keycode === 2) return "mouse_right"
            if (m.keycode === 4) return "mouse_middle"
        }
        if (m.action === "keyboard") return "keyboard"
        if (m.action === "multimedia") return "multimedia"
        if (m.action === "touchpad") return "touchpad"
        return "none"
    }
    function openEcSettings() {
        if (keyConfig.captureIndex >= 0) keyConfig.cancelCapture()
        /* 09-07: 打开时把根模式/手势状态同步到数据真实值(模式显式落盘 ec_mode,
         * 无字段旧数据按双击/长按派生 —— 与 ecPressIsRegular 判定一致) */
        ecPressMode = ecPressIsRegular() ? 0 : 1
        ecPressGesture = 0
        ecSettingsPopup.open()
        syncEcCombos()
    }
    function syncEcCombos() {
        /* 10-04: 行数固定 5(手势模式的按压滚动两行平时不可见, 但其下拉同样需要同步) */
        for (var i = 0; i < ecRowRepeater.count; i++) {
            var item = ecRowRepeater.itemAt(i)
            if (item) item.syncCombo()
        }
    }
    /* ===================== 09-07: EC 按下 模式 + 三手势 辅助 =====================
     * 手势字段存于 ec_press_key map: 单击=tap_* 双击=dbl_* 长按=lng_*(固件
     * ec_press_tap/dbl/lng_key)。g: 0=单击 1=双击 2=长按。与 C/L 键同架构。 */
    function ecPressPfx(g) {
        if (g === 1) return "dbl_"
        if (g === 2) return "lng_"
        return "tap_"
    }
    function ecPressField(g, field) {
        var m = keyConfig.ecPressKey
        if (!m) return undefined
        return m[ecPressPfx(g) + field]
    }
    /* 模式判定: 显式 ec_mode 优先(0=常规 1=手势); 无字段(旧 worker)按双击/长按
     * 派生, 与固件 key_config_get_ec_press_mode 一致。 */
    function ecPressIsRegular() {
        var m = keyConfig.ecPressKey
        if (m && (m.ec_mode === 0 || m.ec_mode === 1))
            return m.ec_mode === 0
        var d = ecPressField(1, "action")
        var n = ecPressField(2, "action")
        return (!d || d === "none") && (!n || n === "none")
    }
    /* EC 按下手势状态文本(弹窗三卡 + 按键卡三子卡共用)。
     * EC 手势合法动作 = EC 常规键同集(NONE/键盘/多媒体/MOUSE 键码 1..6 + AIRMOUSE)。 */
    function ecPressGestureStatusText(g) {
        var action = ecPressField(g, "action")
        var kc = ecPressField(g, "keycode") || 0
        if (action === "mouse") {
            if (kc === 1) return "鼠标·左键"
            if (kc === 2) return "鼠标·右键"
            if (kc === 4) return "鼠标·中键"
            if (kc === 5) return "鼠标·滚轮上"
            if (kc === 6) return "鼠标·滚轮下"
            return "鼠标·键码" + kc
        }
        if (action === "airmouse")
            return "空中鼠标·" + airMouseModeLabel(keyConfig.airMouseMode)
        if (action === "touchpad") return "触摸板·" + tpGestureName(kc)
        if (action === "multimedia") return "多媒体·" + ecMmKeyText(kc)
        if (action === "keyboard") {
            var t = formatShortcut(ecPressField(g, "modifier") || 0, kc)
            if (t.length > 0) return t
            return "未设置"
        }
        return "未设置"
    }
    /* EC 按下手势当前值(action+keycode -> 组合框语义值: mouse_left/wheel_up/airmouse...) */
    function ecPressGestureActionValue(g) {
        var action = ecPressField(g, "action")
        var kc = ecPressField(g, "keycode") || 0
        if (action === "airmouse") return "airmouse"
        if (action === "mouse") {
            if (kc === 1) return "mouse_left"
            if (kc === 2) return "mouse_right"
            if (kc === 4) return "mouse_middle"
            if (kc === 5) return "wheel_up"
            if (kc === 6) return "wheel_down"
            return "mouse_left"
        }
        if (action === "keyboard") return "keyboard"
        if (action === "multimedia") return "multimedia"
        if (action === "touchpad") return "touchpad"
        return "none"
    }
    /* 动作大类/鼠标细分 语义值 -> 鼠标键码(1 左/2 右/4 中/5 滚轮上/6 滚轮下) */
    function ecMouseKc(v) {
        if (v === "mouse_left") return 1
        if (v === "mouse_right") return 2
        if (v === "mouse_middle") return 4
        if (v === "wheel_up") return 5
        if (v === "wheel_down") return 6
        return 0
    }
    /* 09-03 摇一摇展示辅助（依赖 keyConfig.shake* 属性 NOTIFY，绑定会自动刷新） */
    function shakeSensText() {
        switch (keyConfig.shakeSens) {
        case 0: return "轻"
        case 2: return "强"
        default: return "中"
        }
    }
    function shakeShortcutText() {
        if (keyConfig.shakeAction === "none") return "未设置"
        if (keyConfig.shakeAction === "multimedia") return "多媒体键"
        var t = formatShortcut(keyConfig.shakeModifier, keyConfig.shakeKeycode)
        return t.length > 0 ? t : "未设置"
    }
    function shakeStatusLine() {
        var base = (keyConfig.shakeEnabled === 1) ? ("已开启 · 灵敏度" + shakeSensText())
                                                  : "已关闭"
        if (keyConfig.shakeAction === "none") return base
        return base + " · " + shakeShortcutText()
    }

    /* 灰色外框 - 圆角裁剪 */
    Rectangle {
        anchors.fill: parent
        color: "#e8e8e8"
        radius: 10

        /* 左侧侧边栏 */
        Rectangle {
            anchors.left: parent.left;
            anchors.top: parent.top;
            anchors.bottom: parent.bottom
            //anchors.leftMargin: 8;
            anchors.topMargin: 8;
            anchors.bottomMargin: 8;
            width: 60;
            color: "#e8e8e8";//"#e8e8e8";
            //border { color: "#35B070"; width: 1; }
            radius: 12;
            /* 左上角 logo —— ★ 10-06 用户要求: 点它用**系统浏览器**打开官网,
               与网页端侧边栏 logo 的行为保持一致。
               官网 = 仓库根的 index.html (GitHub Pages): https://lii-x.github.io/VibeKey-F3/
               ⚠️ 用 Qt.openUrlExternally(= QDesktopServices::openUrl), 走系统默认浏览器,
                  不会在应用内嵌页面里打开。 */
            Image {
                id: sidebarLogo;
                anchors.top: parent.top;
                anchors.topMargin: 34;
                anchors.horizontalCenter: parent.horizontalCenter;
                width: 33; height: 33;
                source: "qrc:/Sidebar/logo.png";
                fillMode: Image.PreserveAspectFit;
                smooth: false;
                /* 悬停动效**对齐网页端**(.side-logo-link:hover: opacity .85 + translateY(-1px)):
                   光标移上去时图标会"动一下"(上浮 1px)并轻微变淡。
                   ⚠️ 上浮用 transform(Translate) 实现, **不改 anchors.topMargin** ——
                      改 margin 会连带把下面那列导航图标顶歪。
                   ⚠️ 用 containsMouse 而不是 MouseArea.hovered —— 本机 Qt 6.11 的
                      qmltypes 里 MouseArea 没有 hovered, qmllint 会报 missing-property
                      (两者语义相同, 都需要 hoverEnabled: true)。 */
                opacity: logoArea.containsMouse ? 0.85 : 1.0
                Behavior on opacity { NumberAnimation { duration: 120 } }
                transform: Translate {
                    y: logoArea.containsMouse ? -1 : 0
                    Behavior on y {
                        NumberAnimation { duration: 120; easing.type: Easing.OutQuad }
                    }
                }

                MouseArea {
                    id: logoArea
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onEntered: logoTipDelay.restart()
                    onExited: { logoTipDelay.stop(); logoTip.visible = false; }
                    onClicked: Qt.openUrlExternally("https://lii-x.github.io/VibeKey-F3/")
                }
                /* ★ 10-06 自绘悬停气泡(替代 ToolTip)。
                   为什么不用 ToolTip.background / ToolTip.contentItem 改样式:
                   实测 qmllint 报 "Could not find property background / contentItem" ——
                   附加 ToolTip 对象在 Qt 的 qmltypes 里没声明这两个成员(本机 6.11 全部
                   qmltypes 里都搜不到 QQuickToolTip* 类型), 属于不确定的 API, 不冒险。
                   自己画一个深色圆角气泡, 样式完全可控。
                   ⚠️ parent 用 Overlay.overlay —— 与本文件 09-13 的 fwNoticePopup 同一做法:
                      放进 overlay 层就不会被侧边栏/主内容区压住或裁剪。
                      纯 Rectangle 没有 MouseArea/HoverHandler, 不会吃掉鼠标事件。 */
                Rectangle {
                    id: logoTip
                    parent: Overlay.overlay
                    visible: false
                    width: tipLabel.implicitWidth + 20
                    height: tipLabel.implicitHeight + 12
                    radius: 8
                    color: "#ffffff"
                    border.color: "#e0e0e0"
                    border.width: 1
                    /* 定位到 logo 右侧并垂直居中。overlay 坐标系, 显示时算一次即可:
                       侧边栏布局是静态的, 唯一会动的是 hover 时那 1px 上浮。 */
                    function show() {
                        var p = sidebarLogo.mapToItem(Overlay.overlay,
                                                     sidebarLogo.width + 10, sidebarLogo.height / 2);
                        x = p.x;
                        y = p.y - height / 2;
                        visible = true;
                    }
                    Text {
                        id: tipLabel
                        anchors.centerIn: parent
                        text: "打开 VibeKey-F3 官网"
                        color: "#333333"
                        font.pixelSize: 12
                    }
                }
                Timer {
                    id: logoTipDelay
                    interval: 500          // 与原 ToolTip.delay 一致
                    onTriggered: logoTip.show()
                }
            }
            Column {
                anchors.horizontalCenter: parent.horizontalCenter;
                anchors.top: sidebarLogo.bottom;
                anchors.topMargin: 18;
                spacing: 20;
                Rectangle {
                    width: 40;
                    height: 40;
                    radius: 10;
                    color: "transparent";
                    //color: currentTab === 1 ? "#e0f5e9" : "#ffffff"
                    Image {
                        anchors.centerIn: parent
                        width: 25; height: 25
                        source: currentTab === 1 ? "qrc:/Sidebar/keyseticon_current.png" : "qrc:/Sidebar/keyseticon.png"
                        fillMode: Image.PreserveAspectFit
                        smooth: false
                    }
                    MouseArea {
                        anchors.fill: parent;
                        onClicked: currentTab = 1;
                    }
                }

                Rectangle {
                    width: 40;
                    height: 40;
                    radius: 10;
                    color: "transparent";
                    Image {
                        anchors.centerIn: parent
                        width: 25; height: 25
                        source: currentTab === 2 ? "qrc:/Sidebar/statusicon_current.png" : "qrc:/Sidebar/statusicon.png"
                        fillMode: Image.PreserveAspectFit
                        smooth: false
                    }
                    MouseArea {
                        anchors.fill: parent;
                        onClicked: {
                            currentTab = 2;
                            /* USB 音频状态尚未探测成功时，进入运行状态页补探一次 */
                            if ((portDetector.deviceConnected || lightMonitor.bleConnected)
                                && !keyConfig.usbAudioProbed && !keyConfig.busy)
                                keyConfig.refreshUsbAudio();
                        }
                    }
                }

                Rectangle {
                    width: 40;
                    height: 40;
                    radius: 10;
                    color: "transparent";
                    Image {
                        anchors.centerIn: parent
                        width: 25; height: 25
                        source: currentTab === 0 ? "qrc:/Sidebar/otaicon_current.png" : "qrc:/Sidebar/otaiconn.png"
                        fillMode: Image.PreserveAspectFit
                        smooth: false
                    }
                    /* 09-13: 固件有新版本 → 图标右上角小红点(带脉冲; 任意页都能看到) */
                    Rectangle {
                        width: 10; height: 10; radius: 5
                        color: "#ff4d4f"
                        border.color: "#ffffff"; border.width: 1.5
                        anchors.right: parent.right; anchors.rightMargin: 1
                        anchors.top: parent.top; anchors.topMargin: 1
                        visible: otaManager.fwUpdateAvailable
                        SequentialAnimation on scale {
                            loops: Animation.Infinite
                            running: otaManager.fwUpdateAvailable
                            NumberAnimation { from: 1.0; to: 1.5; duration: 650 }
                            NumberAnimation { from: 1.5; to: 1.0; duration: 650 }
                        }
                    }
                    MouseArea {
                        anchors.fill: parent;
                        onClicked: currentTab = 0;
                    }
                }
            }

            /* 底部"更多"按钮 */
            Rectangle {
                width: 40;
                height: 40;
                radius: 10;
                anchors.bottom: parent.bottom;
                anchors.bottomMargin: 14;
                anchors.horizontalCenter: parent.horizontalCenter;
                color: "transparent";
                Image {
                    anchors.centerIn: parent;
                    width: 25; height: 25;
                source: currentTab === 3 ? "qrc:/Sidebar/moreicon_current.png" : "qrc:/Sidebar/moreicon.png";
                fillMode: Image.PreserveAspectFit;
                smooth: false;
            }
            MouseArea {
                anchors.fill: parent;
                onClicked: currentTab = 3;
            }
            }
        }

        /* 09-13: 固件更新提醒弹窗 —— 发现新固件(且已连接设备)时主动弹出, 不再只靠托盘气泡 */
        Popup {
            id: fwNoticePopup
            parent: Overlay.overlay
            x: Math.max(12, Math.min(parent.width - width - 12, (parent.width - width) / 2))
            y: Math.max(40, Math.min(parent.height - height - 12, (parent.height - height) / 2))
            width: 360
            padding: 16
            modal: true
            focus: true
            closePolicy: Popup.CloseOnEscape
            background: Rectangle { radius: 12; color: "white"; border.color: "#faad14"; border.width: 1 }
            Overlay.modal: Rectangle { color: "#80000000"; radius: 12 }
            ColumnLayout {
                width: parent.width
                spacing: 12
                RowLayout {
                    Layout.fillWidth: true; spacing: 8
                    Rectangle { width: 30; height: 30; radius: 15; color: "#fff1cc"
                        Text { anchors.centerIn: parent; text: "↑"; font.pointSize: 18; font.bold: true; color: "#d48806" } }
                    Text { text: "发现新固件"; font.pointSize: 15; font.bold: true; color: "#222" }
                    Item { Layout.fillWidth: true }
                }
                Text {
                    Layout.fillWidth: true; wrapMode: Text.WordWrap
                    text: "在线最新版本：v" + otaManager.latestFwVersion
                          + "\n设备当前版本：v" + (root.curFwVersion() ? root.curFwVersion() : "未知")
                    font.pointSize: 12; color: "#555"
                }
                Text {
                    Layout.fillWidth: true; wrapMode: Text.WordWrap
                    visible: !portDetector.deviceConnected && !lightMonitor.bleConnected
                    text: "提示：固件升级需要连接设备（支持 USB 或蓝牙；可先在此下载，连接后再点开始升级）。"
                    font.pointSize: 10; color: "#d48806"
                }
                RowLayout {
                    Layout.fillWidth: true; spacing: 10
                    Item { Layout.fillWidth: true }
                    Rectangle {
                        Layout.preferredWidth: 80; Layout.preferredHeight: 32; radius: 6
                        color: "#f0f0f0"
                        Text { anchors.centerIn: parent; text: "稍后"; font.pointSize: 12; color: "#666" }
                        MouseArea { anchors.fill: parent; onClicked: {
                            root.fwNoticeDismissed = otaManager.latestFwVersion
                            fwNoticePopup.close()
                        } }
                    }
                    Rectangle {
                        Layout.preferredWidth: 96; Layout.preferredHeight: 32; radius: 6
                        color: otaManager.netBusy ? "#ffe7ba" : "#faad14"
                        Text { anchors.centerIn: parent; text: otaManager.netBusy ? "下载中…" : "立即升级"; font.pointSize: 12; font.bold: true; color: "white" }
                        MouseArea { anchors.fill: parent; enabled: !otaManager.netBusy; onClicked: {
                            root.currentTab = 0
                            root.otaSrcMode = 1
                            otaManager.downloadLatestFirmware()
                            fwNoticePopup.close()
                        } }
                    }
                }
            }
        }

        /* 发现新固件时主动弹窗(仅当设备已连接且该版本未被"稍后"忽略) */
        Connections {
            target: otaManager
            function onFirmwareUpdateAvailable(version, current) {
                /* 09-14: USB 或 蓝牙 任一在线即提醒(蓝牙连上时也能感知固件有新版) */
                if (root.deviceOnline() && version !== root.fwNoticeDismissed)
                    fwNoticePopup.open()
            }
        }

        /* 顶部标题栏按钮 - 直接放在灰色外框上（Windows/Linux 风格；macOS 用左侧红绿灯） */
        RowLayout {
            visible: !root.isMacOS
            anchors.right: parent.right;
            anchors.rightMargin: 8;
            anchors.top: parent.top;
            anchors.topMargin: 4;
            spacing: 0;
            Rectangle {
                width: 34;
                height: 26; radius: 4;
                color: t1BtnMa.containsMouse ? "#d0d0d0" : "transparent";
                /* 自绘图标：三个按钮统一 8px 视觉尺寸与 1px 线宽，避免字体符号 □ 偏小偏细 */
                Canvas {
                    anchors.fill: parent
                    onPaint: {
                        var ctx = getContext("2d")
                        ctx.reset()
                        ctx.lineWidth = 1
                        ctx.strokeStyle = "#999"
                        ctx.beginPath()
                        ctx.moveTo(13, 13.5); ctx.lineTo(21, 13.5)
                        ctx.stroke()
                    }
                }
                MouseArea {
                    id: t1BtnMa;
                    anchors.fill: parent;
                    hoverEnabled: true;
                    onClicked: systemTray.minimizeToTray();
                }
            }
            Rectangle {
                width: 34;
                height: 26;
                radius: 4;
                color: t2BtnMa.containsMouse ? "#d0d0d0" : "transparent";
                Canvas {
                    anchors.fill: parent
                    onPaint: {
                        var ctx = getContext("2d")
                        ctx.reset()
                        ctx.lineWidth = 1
                        ctx.strokeStyle = "#999"
                        /* 8×8 圆角矩形（外圆角 1.5px，路径圆角 1px） */
                        ctx.beginPath()
                        ctx.moveTo(14.5, 9.5)
                        ctx.lineTo(19.5, 9.5)
                        ctx.quadraticCurveTo(20.5, 9.5, 20.5, 10.5)
                        ctx.lineTo(20.5, 15.5)
                        ctx.quadraticCurveTo(20.5, 16.5, 19.5, 16.5)
                        ctx.lineTo(14.5, 16.5)
                        ctx.quadraticCurveTo(13.5, 16.5, 13.5, 15.5)
                        ctx.lineTo(13.5, 10.5)
                        ctx.quadraticCurveTo(13.5, 9.5, 14.5, 9.5)
                        ctx.closePath()
                        ctx.stroke()
                    }
                }
                MouseArea {
                    id: t2BtnMa;
                    anchors.fill: parent;
                    hoverEnabled: true;
                    onClicked: toggleMaximize();
                }
            }
            Rectangle {
                width: 34; height: 26; radius: 4;
                color: t3BtnMa.containsMouse ? "#f56c6c" : "transparent"
                Canvas {
                    id: closeBtnIcon
                    anchors.fill: parent
                    property string iconColor: t3BtnMa.containsMouse ? "white" : "#999"
                    onIconColorChanged: requestPaint()
                    onPaint: {
                        var ctx = getContext("2d")
                        ctx.reset()
                        ctx.lineWidth = 1
                        ctx.strokeStyle = iconColor
                        ctx.beginPath()
                        ctx.moveTo(13.5, 9.5); ctx.lineTo(20.5, 16.5)
                        ctx.moveTo(20.5, 9.5); ctx.lineTo(13.5, 16.5)
                        ctx.stroke()
                    }
                }
                MouseArea { id: t3BtnMa; anchors.fill: parent; hoverEnabled: true; onClicked: root.close() }
            }
        }

        /* 拖拽区域 - 在标题栏位置 */
        MouseArea {
            anchors.left: parent.left; anchors.leftMargin: 68
            anchors.right: parent.right; anchors.rightMargin: root.isMacOS ? 12 : 116
            anchors.top: parent.top; anchors.topMargin: 4
            height: 36
            property point lastMouse
            onPressed: lastMouse = Qt.point(mouseX, mouseY)
            onPositionChanged: { if (pressed) { root.x += mouseX - lastMouse.x; root.y += mouseY - lastMouse.y } }
            onDoubleClicked: toggleMaximize()
        }

        /* macOS 风格交通灯按钮：左上角、红黄绿、12px 圆形，悬停显示符号 */
        Row {
            id: macTrafficLights
            visible: root.isMacOS
            anchors.left: parent.left
            anchors.leftMargin: 12
            anchors.top: parent.top
            anchors.topMargin: 9
            spacing: 8
            z: 100

            Repeater {
                model: ["close", "minimize", "fullscreen"]
                delegate: Rectangle {
                    id: trafficBtn
                    property string kind: modelData
                    width: 12
                    height: 12
                    radius: 6
                    border.width: 0.75
                    color: !root.active ? "#d2d2d2"
                           : (kind === "close" ? "#ff5f57"
                              : kind === "minimize" ? "#febc2e" : "#28c840")
                    border.color: !root.active ? "#bdbdbd"
                                  : (kind === "close" ? "#e0443e"
                                     : kind === "minimize" ? "#d89e24" : "#1dad2b")

                    Canvas {
                        anchors.fill: parent
                        visible: trafficMouse.containsMouse && root.active
                        onVisibleChanged: requestPaint()
                        onPaint: {
                            var ctx = getContext("2d")
                            ctx.reset()
                            ctx.lineWidth = 1.25
                            ctx.lineCap = "round"
                            ctx.lineJoin = "round"
                            ctx.strokeStyle = kind === "close" ? "#7a0d08"
                                              : kind === "minimize" ? "#8a5a00" : "#0b6b18"
                            ctx.beginPath()
                            if (kind === "close") {
                                ctx.moveTo(3.6, 3.6); ctx.lineTo(8.4, 8.4)
                                ctx.moveTo(8.4, 3.6); ctx.lineTo(3.6, 8.4)
                            } else if (kind === "minimize") {
                                ctx.moveTo(3.2, 6); ctx.lineTo(8.8, 6)
                            } else {
                                /* 全屏：沿对角线向外展开的双箭头 */
                                ctx.moveTo(3.6, 8.4); ctx.lineTo(8.4, 3.6)
                                ctx.moveTo(8.4, 3.6); ctx.lineTo(6.2, 3.6)
                                ctx.moveTo(8.4, 3.6); ctx.lineTo(8.4, 5.8)
                                ctx.moveTo(3.6, 8.4); ctx.lineTo(5.8, 8.4)
                                ctx.moveTo(3.6, 8.4); ctx.lineTo(3.6, 6.2)
                            }
                            ctx.stroke()
                        }
                    }

                    MouseArea {
                        id: trafficMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: {
                            if (kind === "close") root.close()
                            else if (kind === "minimize") root.showMinimized()
                            else toggleFullScreenMac()
                        }
                    }
                }
            }
        }

        /* 白色内容区 - 带圆角 */
        Rectangle {
            anchors.left: parent.left;
            anchors.leftMargin: 60
            anchors.top: parent.top;
            anchors.topMargin: 30
            anchors.right: parent.right;
            anchors.rightMargin: 8
            anchors.bottom: parent.bottom;
            anchors.bottomMargin: 8
            color: "white";
            radius: 12; clip: true

            ColumnLayout { anchors.fill: parent; anchors.margins: 4; anchors.topMargin: 12; spacing: 0

                /* Header bar */
                Rectangle {
                    Layout.fillWidth: true; height: 56; color: "white"
                    RowLayout { anchors.fill: parent; anchors.leftMargin: 20; anchors.rightMargin: 16; spacing: 12
                        Text { text: currentTab === 0 ? "固件升级" : (currentTab === 1 ? "按键配置" : (currentTab === 2 ? "运行状态" : "更多")); font.pointSize: 16; font.bold: true; color: "#333" }
                        Item { Layout.fillWidth: true }
                        Text {
                            text: keyConfig.busy ? "通信中..." : ""; font.pointSize: 11; color: "#07c160"
                            visible: keyConfig.busy
                        }
                        /* 12-20 连接状态（圆点 + 设备名/版本 + 电量）从按键配置状态卡移到右上角 Header */
                        RowLayout {
                            spacing: 5
                            Rectangle {
                                width: 7; height: 7; radius: 3
                                color: (portDetector.deviceConnected || lightMonitor.bleConnected) ? "#07c160" : "#ccc"
                            }
                            Text {
                                /* 09-03: 连接状态同时认 USB 与蓝牙, 并明确标注通道;
                                 * 之前只认 USB, 蓝牙连接时误显"USB未连接"。 */
                                text: {
                                    var usb = portDetector.deviceConnected
                                    var ble = lightMonitor.bleConnected
                                    if (!usb && !ble)
                                        return "未连接"
                                    var name = ""
                                    if (usb)
                                        name = portDetector.deviceName + (portDetector.deviceVersion ? (" v" + portDetector.deviceVersion) : "")
                                    else if (ble)
                                        name = (lightMonitor.bleDeviceName ? lightMonitor.bleDeviceName : "VibeKey") + (lightMonitor.bleDeviceVersion ? (" v" + lightMonitor.bleDeviceVersion) : "")
                                    return "已连接" + (name ? "  " + name : "")
                                }
                                font.pointSize: 10
                                color: (portDetector.deviceConnected || lightMonitor.bleConnected) ? "#07c160" : "#999"
                            }
                            Loader { sourceComponent: batteryIndicator; Layout.alignment: Qt.AlignVCenter; visible: root.effectiveBatteryPercent >= 0 }
                            /* macOS：设备未通过 USB/蓝牙连接时给出**针对性**引导。
                             *
                             * 光说"未连接"帮不上忙 —— 换一台没配过的 Mac 时用户根本
                             * 不知道是设备睡了、要去配对、还是设备槽位绑在老电脑上
                             * （固件白名单只放行已记录的那一个地址）。按 bleDiagnostic
                             * 区分六种情况（探针会先用 system_profiler 读系统蓝牙
                             * 开关/配对表，不需要蓝牙权限）：
                             *   btoff  -> 蓝牙关着，先打开蓝牙
                             *   noperm -> 扫描被 TCC 拦截，去隐私设置授权（关键：
                             *             没权限时扫描静默失败，和"设备不在"一样）
                             *   paired -> 本机有配对记录但未连接，去系统蓝牙点连接
                             *   busy   -> 系统显示已连接但配置通道不可用，配对记录残留
                             *   found  -> 设备就在旁边广播，但系统没连：去系统设置配对
                             *   absent -> 附近扫不到设备：先按键唤醒（广播只维持 60s） */
                            Rectangle {
                                id: btHintBtn
                                Layout.alignment: Qt.AlignVCenter
                                Layout.preferredWidth: btHintText.implicitWidth + 18
                                Layout.preferredHeight: 24
                                radius: 12
                                visible: root.isMacOS && !portDetector.deviceConnected && !lightMonitor.bleConnected
                                color: btHintMa.containsMouse ? "#e6f4ff" : "#f0f7ff"
                                border.color: "#91caff"; border.width: 1
                                Text {
                                    id: btHintText
                                    anchors.centerIn: parent
                                    text: {
                                        switch (lightMonitor.bleDiagnostic) {
                                        case "slot":   return "设备在别的槽位，按 C 键切槽"
                                        case "found":  return "已发现设备，去配对 / 换槽位"
                                        case "paired": return "已配对未连接，去系统蓝牙连接"
                                        case "busy":   return "已连接但配置通道异常"
                                        case "btoff":  return "蓝牙已关闭，点此打开"
                                        case "noperm": return "无蓝牙权限，点此授权"
                                        case "absent": return "未发现设备：按键唤醒后再试"
                                        default:       return "蓝牙未连接？检查设备"
                                        }
                                    }
                                    font.pointSize: 9
                                    color: {
                                        if (lightMonitor.bleDiagnostic === "noperm") return "#cf1322"
                                        if (lightMonitor.bleDiagnostic === "btoff"
                                                || lightMonitor.bleDiagnostic === "absent"
                                                || lightMonitor.bleDiagnostic === "slot") return "#d48806"
                                        return "#1677ff"
                                    }
                                }
                                MouseArea {
                                    id: btHintMa
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    cursorShape: Qt.PointingHandCursor
                                    /* 点一次做两件事：先重新诊断（异步，结论稍后经
                                     * bleDiagnosticChanged 回来），再按**当前已得到的**
                                     * 结论把用户送到对应的系统面板：
                                     *   noperm                 -> 隐私 → 蓝牙
                                     *   btoff/paired/busy/found-> 系统蓝牙
                                     *   slot/absent            -> 只重扫（要动设备本身）
                                     * 注意别在这里判断 bleDiagnostic：probe 是异步的，
                                     * 紧跟其后的读取拿到的还是上一次结论。分派逻辑放在
                                     * C++ 的 openDiagnosticSettings() 里。 */
                                    onClicked: {
                                        lightMonitor.probeBleDiagnostics()
                                        lightMonitor.openDiagnosticSettings()
                                    }
                                }
                            }
                        }
                    }
                }

                /* Content area */
                /* ★ 10-05: 本层是 ColumnLayout 的**直接子项**, 原先缺 Layout.fillWidth/fillHeight。
                 * ColumnLayout 对"不 fill"的子项只按 implicit size 分配 —— 于是内容区
                 * **填不满窗口, 下方留白**(用户反馈"主页面显得小")。
                 * 内层 mainStack 虽有 fill*, 但那是**相对本层**生效: 本层不被撑开,
                 * 内层自然也撑不开 —— 这是 fill* 的传递性, 极易忽略。
                 * 补上后内容区随窗口伸缩, 放大窗口才真正有意义。 */
                StackLayout {
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                StackLayout {
                    id: mainStack
                    Layout.fillWidth: true; Layout.fillHeight: true; currentIndex: currentTab

                    /* OTA Tab */
                    Rectangle {
                        color: "white"
                        /* ★ 11-23: 中心水印(otabg.png)已按需求移除。
                         * 原先它 z:2 顶在内容上、盖住"传输完成/进度条"；
                         * 改成 z:-1 后用户仍觉多余，直接删掉。
                         * 若以后要恢复，加回:
                         *   Image { anchors.centerIn: parent; width:120; height:120
                         *           source:"qrc:/otabg.png"; fillMode: Image.PreserveAspectFit
                         *           z: -1; opacity: 0.4 }
                         */
                        /* 09-14: 整页可滚动 —— 新固件横幅 + 在线版本列表可能把底部"开始升级"
                         * 顶出可视区(用户实测: 横幅出现后按钮被挤掉且滚不动)。用 ScrollView
                         * 包裹; 内层 ColumnLayout 里 Item{Layout.fillHeight} 占位在 ScrollView
                         * 中自然塌缩为 0, 按钮紧跟内容, 超出即可滚动查看。 */
                        ScrollView {
                            anchors.fill: parent
                            topPadding: 16
                            bottomPadding: 16
                            ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
                            ScrollBar.vertical.policy: ScrollBar.AsNeeded
                            contentWidth: availableWidth

                        ColumnLayout {
                            width: parent.width - 32
                            x: 16
                            spacing: 16

                            /* 09-13: 固件有新版本提醒(在线最新 > 设备当前) */
                            Rectangle {
                                Layout.fillWidth: true; Layout.alignment: Qt.AlignTop
                                visible: otaManager.fwUpdateAvailable
                                implicitHeight: fwNoticeRow.implicitHeight + 20
                                color: "#fff8e6"; radius: 10
                                border.color: "#faad14"; border.width: 1
                                RowLayout {
                                    id: fwNoticeRow
                                    anchors.fill: parent; anchors.margins: 10; spacing: 10
                                    Text { text: "↑"; font.pointSize: 18; font.bold: true; color: "#faad14" }
                                    ColumnLayout { spacing: 2
                                        Text {
                                            text: "发现新固件 v" + otaManager.latestFwVersion
                                            font.pointSize: 12; font.bold: true; color: "#ad6800"
                                        }
                                        Text {
                                            text: "设备当前 v" + (root.curFwVersion() ? root.curFwVersion() : "未知")
                                                  + " · 建议升级到最新固件"
                                            font.pointSize: 10; color: "#ad6800"
                                        }
                                    }
                                    Item { Layout.fillWidth: true }
                                    Rectangle {
                                        Layout.preferredWidth: 78; Layout.preferredHeight: 28; radius: 6
                                        color: otaManager.netBusy ? "#ffe7ba" : "#faad14"
                                        Text {
                                            anchors.centerIn: parent
                                            text: otaManager.netBusy ? "下载中…" : "立即升级"
                                            font.pointSize: 11; font.bold: true; color: "white"
                                        }
                                        MouseArea {
                                            anchors.fill: parent
                                            enabled: !otaManager.netBusy
                                            onClicked: {
                                                root.otaSrcMode = 1   /* 切到"网络获取"以便看到下载进度 */
                                                otaManager.downloadLatestFirmware()
                                            }
                                        }
                                    }
                                }
                            }

                            /* 升级通道 (12-23: 新增蓝牙 BLE OTA 通道；原「设备 ● 已连接… 电量 刷新」一行
                               与右上角 Header 的连接状态/设备名版本/电量重复，已移除) */
                            Rectangle {
                                id: otaDevCard
                                Layout.fillWidth: true; Layout.alignment: Qt.AlignTop; color: "white"; radius: 10
                                implicitHeight: otaDevCol.implicitHeight + 24
                                ColumnLayout {
                                    id: otaDevCol
                                    anchors.fill: parent; anchors.margins: 12; spacing: 8
                                    RowLayout {
                                        Layout.fillWidth: true; spacing: 8
                                        Text { text: "通道"; font.pointSize: 12; color: "#999"; Layout.preferredWidth: 40 }
                                        Rectangle {
                                            width: 62; height: 24; radius: 6
                                            color: root.otaLinkMode === 0 ? "#07c160" : "#eef1f0"
                                            Text { anchors.centerIn: parent; text: "自动"; font.pointSize: 11; color: root.otaLinkMode === 0 ? "white" : "#666" }
                                            MouseArea { anchors.fill: parent; enabled: !otaManager.transferring; onClicked: root.otaLinkMode = 0 }
                                        }
                                        Rectangle {
                                            width: 78; height: 24; radius: 6
                                            color: root.otaLinkMode === 1 ? "#07c160" : "#eef1f0"
                                            opacity: portDetector.deviceConnected ? 1.0 : 0.55
                                            Text { anchors.centerIn: parent; text: "USB 串口"; font.pointSize: 11; color: root.otaLinkMode === 1 ? "white" : "#666" }
                                            MouseArea { anchors.fill: parent; enabled: !otaManager.transferring; onClicked: root.otaLinkMode = 1 }
                                        }
                                        Rectangle {
                                            width: 86; height: 24; radius: 6
                                            color: root.otaLinkMode === 2 ? "#07c160" : "#eef1f0"
                                            opacity: (lightMonitor.bleConnected && root.otaBleVersionSupported()) ? 1.0 : 0.55
                                            Text { anchors.centerIn: parent; text: "蓝牙 BLE"; font.pointSize: 11; color: root.otaLinkMode === 2 ? "white" : "#666" }
                                            MouseArea { anchors.fill: parent; enabled: !otaManager.transferring; onClicked: root.otaLinkMode = 2 }
                                        }
                                        Item { Layout.fillWidth: true }
                                        Text {
                                            text: "当前：" + root.otaChannelLabel()
                                                  + (!root.otaChannelTransportReady() ? " (未连接)"
                                                     : (root.otaChannelUnsupported() ? " (需固件 ≥ 2.0.0)" : ""))
                                            font.pointSize: 10
                                            color: root.otaChannelReady() ? "#666" : "#d48806"
                                        }
                                    }
                                    Text {
                                        Layout.fillWidth: true; wrapMode: Text.WordWrap
                                        visible: !root.otaChannelReady()
                                        text: root.otaChannelTransportReady() && root.otaChannelUnsupported()
                                              ? "当前通道不可用：蓝牙 BLE 升级需要设备固件版本 2.0.0 及以上，请改用 USB 串口升级。"
                                              : "当前通道不可用：USB 需插线并识别为串口设备；蓝牙需先在系统蓝牙中连接 VibeKey-F3（固件 2.0.0 及以上）。"
                                        font.pointSize: 10; color: "#d48806"
                                    }
                                }
                                /* 外发光 */
                                Rectangle { anchors.fill: parent; anchors.margins: -2; color: "#20e0e0e0"; radius: parent.radius + 2; z: -1 }
                                Rectangle { anchors.fill: parent; anchors.margins: -4; color: "#0ce0e0e0"; radius: parent.radius + 4; z: -1 }
                            }

                            /* 固件来源 + 选择（09-05: 本地文件 / 网络获取 分段） */
                            Rectangle {
                                Layout.fillWidth: true; Layout.alignment: Qt.AlignTop; color: "white"; radius: 10
                                implicitHeight: otaSrcCol.implicitHeight + 20
                                ColumnLayout {
                                    id: otaSrcCol
                                    anchors.fill: parent
                                    anchors.margins: 10
                                    spacing: 6

                                    /* 来源切换 */
                                    RowLayout {
                                        Layout.fillWidth: true; spacing: 8
                                        Text { text: "固件来源"; font.pointSize: 12; font.bold: true; color: "#333" }
                                        Item { Layout.fillWidth: true }
                                        Rectangle {
                                            width: 76; height: 24; radius: 6
                                            color: root.otaSrcMode === 0 ? "#07c160" : "#eef1f0"
                                            Text { anchors.centerIn: parent; text: "本地文件"; font.pointSize: 11; color: root.otaSrcMode === 0 ? "white" : "#666" }
                                            MouseArea { anchors.fill: parent; onClicked: root.otaSrcMode = 0 }
                                        }
                                        Rectangle {
                                            width: 76; height: 24; radius: 6
                                            color: root.otaSrcMode === 1 ? "#07c160" : "#eef1f0"
                                            Text { anchors.centerIn: parent; text: "网络获取"; font.pointSize: 11; color: root.otaSrcMode === 1 ? "white" : "#666" }
                                            MouseArea { anchors.fill: parent; onClicked: root.otaSrcMode = 1 }
                                        }
                                    }

                                    /* ---- 本地模式: 浏览 .bin ---- */
                                    RowLayout {
                                        Layout.fillWidth: true; spacing: 10
                                        Layout.preferredHeight: root.otaSrcMode === 0 ? -1 : 0
                                        Layout.minimumHeight: 0
                                        Layout.maximumHeight: root.otaSrcMode === 0 ? 16777215 : 0
                                        visible: root.otaSrcMode === 0
                                        Rectangle {
                                            Layout.fillWidth: true; height: 30; color: "#f2f3f5"; radius: 6
                                            Text {
                                                anchors.verticalCenter: parent.verticalCenter
                                                anchors.left: parent.left; anchors.leftMargin: 10
                                                anchors.right: parent.right; anchors.rightMargin: 10
                                                text: otaManager.firmwareInfo ? otaManager.firmwareInfo : "选择固件文件 - 点击浏览选择 .bin 文件"
                                                font.pointSize: 12
                                                color: otaManager.firmwareInfo ? "#333" : "#999"
                                                elide: Text.ElideRight
                                            }
                                        }
                                        Text {
                                            text: "浏览"; font.pointSize: 13; color: "#07c160"
                                            MouseArea { anchors.fill: parent; anchors.margins: -8; onClicked: fileDialog.open() }
                                        }
                                    }

                                    /* ---- 网络模式: 在线版本列表 ---- */
                                    ColumnLayout {
                                        Layout.fillWidth: true
                                        Layout.preferredHeight: root.otaSrcMode === 1 ? -1 : 0
                                        Layout.minimumHeight: 0
                                        Layout.maximumHeight: root.otaSrcMode === 1 ? 16777215 : 0
                                        visible: root.otaSrcMode === 1
                                        spacing: 6

                                        RowLayout {
                                            Layout.fillWidth: true; spacing: 8
                                            Text { text: "在线版本"; font.pointSize: 11; font.bold: true; color: "#333" }
                                            Text {
                                                text: portDetector.deviceVersion ? ("当前设备 v" + portDetector.deviceVersion) : ""
                                                font.pointSize: 10; color: "#999"
                                            }
                                            Item { Layout.fillWidth: true }
                                            Text {
                                                text: otaManager.netBusy ? "处理中…" : "刷新"
                                                font.pointSize: 13
                                                color: otaManager.netBusy ? "#bbb" : "#07c160"
                                                MouseArea {
                                                    anchors.fill: parent; anchors.margins: -8
                                                    enabled: !otaManager.netBusy
                                                    onClicked: otaManager.refreshReleases()
                                                }
                                            }
                                        }

                                        Text {
                                            Layout.fillWidth: true
                                            visible: !otaManager.netBusy && otaManager.releasesModel.count === 0
                                            text: otaManager.releasesModel.count === 0 && !otaManager.netBusy
                                                  ? "暂无可用版本"
                                                  : ""
                                            font.pointSize: 11; color: "#999"
                                            wrapMode: Text.WordWrap
                                        }

                                        /* 版本列表: 用普通 Column 替代 Flickable, 避免高度计算不准遮挡下方文字 */
                                        Column {
                                            Layout.fillWidth: true
                                            spacing: 4
                                            visible: otaManager.releasesModel.count > 0
                                            Repeater {
                                                model: otaManager.releasesModel
                                                /* ★ 2026-12-06 每个版本行下面可展开"更新说明"。
                                                 * 数据来源: ReleasesModel 的 body 角色(Gitee/GitHub
                                                 * release 的 body 字段, C++ 侧早已解析进模型, 无需改 C++)。
                                                 * 版式与网页端一致: 行右侧"说明/收起"按钮 + 灰色面板。 */
                                                delegate: Column {
                                                    id: relItem
                                                    width: parent.width
                                                    spacing: 4
                                                    property bool notesOpen: false
                                                    readonly property string notesText: root.fmtNotes(body)
                                                    Rectangle {
                                                    width: parent.width
                                                    height: 34
                                                    radius: 6
                                                    color: area.containsMouse ? "#f2f9f5" : "white"
                                                    border.color: area.containsMouse ? "#b9e5cf" : "#ececec"
                                                    border.width: 1
                                                    /* ★ 2026-12-06 顺序有讲究：整行 MouseArea 必须声明在 RowLayout
                                                     * **之前**。QML 里后声明的兄弟节点在上层 —— 原来它写在
                                                     * RowLayout 后面，整行的点击区把"说明"按钮盖住了，
                                                     * 点"说明"实际触发的是整行的 downloadRelease → 一直"处理中"。
                                                     * 放到前面后，RowLayout 里的按钮 MouseArea 在上层，先收到点击。 */
                                                    MouseArea {
                                                        id: area
                                                        anchors.fill: parent
                                                        hoverEnabled: true
                                                        enabled: !otaManager.netBusy
                                                        onClicked: otaManager.downloadRelease(index)
                                                    }
                                                    RowLayout {
                                                        anchors.fill: parent
                                                        anchors.leftMargin: 10; anchors.rightMargin: 8
                                                        spacing: 8
                                                        Text { text: tag; font.pointSize: 12; font.bold: true; color: "#07c160" }
                                                        Text {
                                                            text: file
                                                            font.pointSize: 10; color: "#999"
                                                            elide: Text.ElideRight; Layout.fillWidth: true
                                                        }
                                                        Text { text: root.fmtSizeBytes(size); font.pointSize: 10; color: "#999" }
                                                        Text { text: root.fmtOtaDate(date); font.pointSize: 10; color: "#999" }
                                                        /* 说明按钮: 自己有 MouseArea, 点击不会冒泡到整行(不会触发下载) */
                                                        Rectangle {
                                                            visible: relItem.notesText.length > 0
                                                            /* RowLayout 管理的子项不能写 width/height(会被布局覆盖),
                                                             * 用 implicitWidth/Height 表达"希望的尺寸"。 */
                                                            implicitWidth: 40; implicitHeight: 20; radius: 4
                                                            color: relItem.notesOpen ? "#07c160" : "#f6fdf9"
                                                            border.width: 1
                                                            border.color: relItem.notesOpen ? "#07c160" : "#cdeedb"
                                                            Text {
                                                                anchors.centerIn: parent
                                                                text: relItem.notesOpen ? "收起" : "说明"
                                                                font.pointSize: 9
                                                                color: relItem.notesOpen ? "white" : "#07c160"
                                                            }
                                                            MouseArea {
                                                                anchors.fill: parent
                                                                cursorShape: Qt.PointingHandCursor
                                                                onClicked: relItem.notesOpen = !relItem.notesOpen
                                                            }
                                                        }
                                                        Text {
                                                            text: otaManager.netBusy ? "" : "下载"
                                                            font.pointSize: 11; font.bold: true; color: "#07c160"
                                                        }
                                                    }
                                                    }
                                                    /* 说明面板: 高度随文字自适应(用 Text.implicitHeight,
                                                     * 不能 anchors.fill —— 会和父高度形成绑定循环) */
                                                    Rectangle {
                                                        width: parent.width
                                                        visible: relItem.notesOpen && relItem.notesText.length > 0
                                                        height: notesLabel.implicitHeight + 16
                                                        radius: 6
                                                        color: "#fafafa"
                                                        border.width: 1; border.color: "#ececec"
                                                        Text {
                                                            id: notesLabel
                                                            x: 8; y: 8
                                                            width: parent.width - 16
                                                            text: relItem.notesText
                                                            textFormat: Text.PlainText
                                                            wrapMode: Text.WordWrap
                                                            font.pointSize: 9.5
                                                            color: "#444"
                                                            lineHeight: 1.25
                                                        }
                                                    }
                                                }
                                            }
                                        }

                                        Text {
                                            Layout.fillWidth: true
                                            visible: !otaManager.netBusy && otaManager.firmwareInfo.length > 0
                                            text: "已选固件: " + otaManager.firmwareInfo
                                            font.pointSize: 11; color: "#333"
                                            elide: Text.ElideRight
                                        }
                                    }
                                }
                                /* 外发光 */
                                Rectangle { anchors.fill: parent; anchors.margins: -2; color: "#20e0e0e0"; radius: parent.radius + 2; z: -1 }
                                Rectangle { anchors.fill: parent; anchors.margins: -4; color: "#0ce0e0e0"; radius: parent.radius + 4; z: -1 }
                            }



                            FileDialog {
                                id: fileDialog; title: "选择固件"; nameFilters: ["*.bin", "*.*"]
                                onAccepted: {
                                    var path = selectedFile.toString()
                                    if (Qt.platform.os === "windows") path = path.replace(/^file:\/\/\//, "")
                                    else path = path.replace(/^file:\/\//, "")
                                    otaManager.selectFirmware(path)
                                }
                            }

                            /* 未开始传输时的提示（如未连接设备点“开始升级”、未选固件等）：
                               放在固件来源卡片下方；进度卡片显示期间隐藏，连接/通道恢复后自动隐藏。 */
                            Text {
                                id: otaIdleStatusText
                                Layout.fillWidth: true
                                Layout.leftMargin: 4
                                horizontalAlignment: Text.AlignLeft
                                wrapMode: Text.WordWrap
                                font.pointSize: 11
                                color: "#999"
                                text: otaManager.statusMessage
                                visible: !otaManager.transferring && otaManager.progress === 0
                                         && text.length > 0
                                         && !(root.otaChannelReady()
                                              && (text.indexOf("未检测到蓝牙设备") === 0
                                                  || text.indexOf("未检测到设备") === 0))
                            }

                            /* 进度条（传输时显示）—— 用纯 Rectangle 自绘，避免 QC2 ProgressBar
                               在 native 风格下自定义 contentItem 引发的 warning/崩溃 */
                            Rectangle {
                                id: otaProgressCard
                                Layout.fillWidth: true; height: 56; color: "white"; radius: 8; visible: otaManager.progress > 0 || otaManager.transferring
                                /* 12-23: 传输用时 —— 开始传输时计时，结束/取消后冻结为总用时 */
                                property double otaStartMs: 0
                                property int otaElapsedSec: 0
                                function otaFmtDuration(sec) {
                                    var s = Math.max(0, Math.floor(sec))
                                    var h = Math.floor(s / 3600); s -= h * 3600
                                    var m = Math.floor(s / 60); var ss = s - m * 60
                                    var p2 = function(n) { return (n < 10 ? "0" : "") + n }
                                    return h > 0 ? (h + ":" + p2(m) + ":" + p2(ss)) : (p2(m) + ":" + p2(ss))
                                }
                                Timer {
                                    id: otaElapsedTimer
                                    interval: 200; repeat: true
                                    running: otaManager.transferring
                                    onRunningChanged: {
                                        if (running) {
                                            otaProgressCard.otaStartMs = Date.now()
                                            otaProgressCard.otaElapsedSec = 0
                                        }
                                    }
                                    onTriggered: {
                                        if (otaProgressCard.otaStartMs > 0)
                                            otaProgressCard.otaElapsedSec = Math.floor((Date.now() - otaProgressCard.otaStartMs) / 1000)
                                    }
                                }
                                ColumnLayout { anchors.fill: parent; anchors.margins: 12; spacing: 8
                                    RowLayout { Layout.fillWidth: true; spacing: 8
                                        Text { text: otaManager.progress >= 100 ? "传输完成" : (otaManager.transferring ? "正在传输..." : "等待开始"); font.pointSize: 11; color: "#666" }
                                        Item { Layout.fillWidth: true }
                                        Text { text: otaManager.progress + "%"; font.pointSize: 13; font.bold: true; color: "#333"; horizontalAlignment: Text.AlignRight }
                                    }
                                    Rectangle {
                                        Layout.fillWidth: true; height: 4; radius: 2; color: "#e8e8e8"
                                        clip: true
                                        Rectangle {
                                            width: parent.width * Math.max(0, Math.min(1, otaManager.progress / 100.0))
                                            height: parent.height; radius: 2; color: "#07c160"
                                        }
                                    }
                                    /* 状态文本(08-27): 显示 otaManager.statusMessage —— 让"等待设备重启/
                                       验证中"等过程状态可见; 升级失败走 transferFailed 红色横幅。
                                       12-25: 已用时移至进度条下方右侧，避免挤在右上角与百分比重叠。 */
                                    RowLayout {
                                        Layout.fillWidth: true; spacing: 8
                                        Text {
                                            text: otaManager.statusMessage
                                            visible: text.length > 0
                                                     && (otaManager.transferring || !root.otaChannelReady()
                                                         || (text.indexOf("未检测到蓝牙设备") !== 0
                                                             && text.indexOf("未检测到设备") !== 0))
                                            font.pointSize: 11; color: "#666"
                                            elide: Text.ElideRight
                                            Layout.fillWidth: true
                                            wrapMode: Text.WordWrap
                                        }
                                        Text {
                                            id: otaElapsedText
                                            text: otaProgressCard.otaFmtDuration(otaProgressCard.otaElapsedSec)
                                            font.pointSize: 10; color: "#888"
                                            visible: otaManager.transferring || otaProgressCard.otaElapsedSec > 0
                                            Layout.alignment: Qt.AlignRight | Qt.AlignTop
                                        }
                                    }
                                }
                            }

                            /* 占位: 占满剩余高度, 把开始升级推到底部 */
                            Item { Layout.fillHeight: true }

                            /* 开始升级 */
                            Rectangle {
                                Layout.alignment: Qt.AlignHCenter
                                width: 200; height: 44; radius: 22
                                color: otaManager.transferring ? "#f56c6c" : (sBtnMa.pressed ? "#06ad56" : "#07c160")
                                Text { anchors.centerIn: parent; text: otaManager.transferring ? "取消" : "开始升级"; font.pointSize: 14; font.bold: true; color: "white" }
                                MouseArea { id: sBtnMa; anchors.fill: parent; onClicked: { if (otaManager.transferring) otaManager.cancelTransfer(); else otaManager.startTransfer(root.otaChannelEffective()) } }
                            }
                        }
                        }   /* ScrollView 收尾(09-14) */

                        /* 12-25: 固件升级页右下角问题反馈入口 → GitHub Issues */
                        Rectangle {
                            id: otaFeedbackBtn
                            anchors.right: parent.right; anchors.rightMargin: 16
                            anchors.bottom: parent.bottom; anchors.bottomMargin: 12
                            width: 32; height: 32; radius: 16
                            z: 5
                            color: fbMa.containsMouse ? "#eafaf1" : "transparent"
                            Canvas {
                                id: fbIcon
                                width: 26; height: 26
                                anchors.centerIn: parent
                                antialiasing: true
                                property color glyphColor: fbMa.containsMouse ? "#07c160" : "#b3bac0"
                                onGlyphColorChanged: requestPaint()
                                onPaint: {
                                    var ctx = getContext("2d");
                                    ctx.reset();
                                    ctx.fillStyle = glyphColor;
                                    /* 圆角气泡主体 */
                                    var x = 2, y = 2.5, w = 22, h = 16.5, r = 7;
                                    ctx.beginPath();
                                    ctx.moveTo(x + r, y);
                                    ctx.arcTo(x + w, y, x + w, y + h, r);
                                    ctx.arcTo(x + w, y + h, x, y + h, r);
                                    ctx.arcTo(x, y + h, x, y, r);
                                    ctx.arcTo(x, y, x + w, y, r);
                                    ctx.closePath();
                                    ctx.fill();
                                    /* 底部小尾巴：曲线收尖，和主体同色无缝融合 */
                                    ctx.beginPath();
                                    ctx.moveTo(5.2, y + h - 1);
                                    ctx.quadraticCurveTo(5.2, y + h + 1.6, 4.6, y + h + 4.2);
                                    ctx.quadraticCurveTo(7.2, y + h + 2.2, 9.8, y + h - 1);
                                    ctx.closePath();
                                    ctx.fill();
                                    /* 三个圆点 */
                                    ctx.fillStyle = "#ffffff";
                                    var dots = [8.2, 13, 17.8];
                                    for (var i = 0; i < dots.length; i++) {
                                        ctx.beginPath();
                                        ctx.arc(dots[i], y + h / 2, 1.55, 0, Math.PI * 2);
                                        ctx.fill();
                                    }
                                }
                            }
                            MouseArea {
                                id: fbMa
                                anchors.fill: parent
                                hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor
                                onEntered: {
                                    var p = otaFeedbackBtn.mapToItem(Overlay.overlay,
                                                                     otaFeedbackBtn.width / 2, -6)
                                    fbTip.x = Math.max(4, Math.min(Overlay.overlay.width - fbTip.width - 4,
                                                                    p.x - fbTip.width / 2))
                                    fbTip.y = p.y - fbTip.height
                                    fbTip.visible = true
                                }
                                onExited: fbTip.visible = false
                                onClicked: Qt.openUrlExternally("https://github.com/lii-x/VibeKey-F3/issues")
                            }
                        }
                        Rectangle {
                            id: fbTip
                            parent: Overlay.overlay
                            visible: false
                            z: 1000
                            width: fbTipText.implicitWidth + 20
                            height: fbTipText.implicitHeight + 12
                            radius: 6
                            color: "#ffffff"
                            border.color: "#e0e0e0"
                            border.width: 1
                            Text {
                                id: fbTipText
                                anchors.centerIn: parent
                                text: "问题反馈"
                                color: "#333333"
                                font.pixelSize: 12
                            }
                        }
                    }

                    /* Key Config Tab */
                    ColumnLayout { spacing: 0

                        /* 12-20 操作条合并为一行（与网页端一致）：连接状态已上移到右上角 Header，
                           本卡只保留一行 —— 槽位 / 休眠 / 蓝牙 + 读取 写入 复制 恢复 + 操作状态提示 */
                        Rectangle {
                            Layout.fillWidth: true
                            Layout.leftMargin: 12
                            Layout.rightMargin: 12
                            Layout.topMargin: 10
                            Layout.bottomMargin: 8
                            height: 48
                            radius: 10
                            color: "#fafbfa"
                            border.color: "#e8edea"
                            border.width: 1
                            clip: true

                            RowLayout {
                                id: opBar
                                anchors.fill: parent
                                anchors.leftMargin: 12
                                anchors.rightMargin: 12
                                anchors.topMargin: 7
                                anchors.bottomMargin: 7
                                spacing: 6

                                /* 12-20 槽位改为下拉（与网页端一致）：原 蓝牙1/2/3 胶囊分段选择器
                                 * 12-21 新增第 4 项「USB」：选 USB = 切到 USB 麦克风模式（设备级 0x08=1，立即生效）；
                                 * 正处 USB 麦克风模式时选任一蓝牙槽 = 写 0x08=0 切回蓝牙模式（设备重启生效）；
                                 * USB 麦克风模式下本下拉显示「USB」（对齐网页端 slotSel value=3）。 */
                                RowLayout {
                                    spacing: 4
                                    Text { text: "槽位"; font.pointSize: 9; color: "#666" }
                                    ComboBox {
                                        id: slotCombo
                                        font.pointSize: 9
                                        model: {
                                            var m = [
                                                { text: "蓝牙1", value: 0 },
                                                { text: "蓝牙2", value: 1 },
                                                { text: "蓝牙3", value: 2 },
                                            ]
                                            if (root.usbSlotSupported) {
                                                m.push({ text: "USB", value: 3,
                                                         tip: "USB 独立槽位（固件第 4 槽，独立存储键鼠/麦克风配置，写入不影响蓝牙1~3）。设备插着 USB 开机时运行 USB 麦克风模式并使用本槽配置。" })
                                            }
                                            return m
                                        }
                                        textRole: "text"
                                        valueRole: "value"
                                        /* 12-23: 对齐网页端 —— 宽度随当前文本自适应(用真实 Text 的 implicitWidth 量宽，避免字号换算偏差)
                                           12-23 二版: 收窄文字右内边距 20→14 来收紧文字到三角的空隙(约 14px→8px)，
                                           余量保持 +8（减余量会被 ComboBox 内部占用吃掉宽度导致文本省略号） */
                                        Layout.preferredWidth: Math.ceil(slotContent.implicitWidth) + 8
                                        function slotDisplayText() {
                                            var v = keyConfig.slot
                                            var m = slotCombo.model
                                            for (var i = 0; i < m.length; i++)
                                                if (m[i].value === v) return m[i].text
                                            return "蓝牙1"
                                        }
                                                                                function slotIndex() {
                                            var v = keyConfig.slot
                                            for (var i = 0; i < model.length; i++)
                                                if (model[i].value === v) return i
                                            return 0
                                        }
                                        Component.onCompleted: currentIndex = slotIndex()
                                        Connections {
                                            target: keyConfig
                                            function onSlotChanged() {
                                                slotCombo.currentIndex = slotCombo.slotIndex()
                                            }
                                            function onUsbAudioChanged() {
                                                /* 12-21: 设备模式变化时固件 INFO 槽位会同步上报(USB 模式=4)，
                                                 * 由 onSlotChanged 自动切槽；这里只刷新下拉显示 */
                                                root.lastUsbAudioMode = keyConfig.usbAudioMode
                                                slotCombo.currentIndex = slotCombo.slotIndex()
                                            }
                                        }
                                        Connections {
                                            target: root
                                            function onUsbSlotSupportedChanged() {
                                                if (!root.usbSlotSupported && keyConfig.slot === 3)
                                                    keyConfig.setSlot(0)
                                                slotCombo.currentIndex = slotCombo.slotIndex()
                                            }
                                        }
                                        background: Rectangle {
                                            implicitWidth: slotCombo.width
                                            implicitHeight: 26
                                            radius: 8
                                            color: "white"
                                            border.color: "#d0e0d8"
                                            border.width: 1
                                            /* 12-23: 对齐网页端 —— 悬停槽位框显示白底气泡 */
                                            MouseArea {
                                                anchors.fill: parent
                                                hoverEnabled: true
                                                acceptedButtons: Qt.NoButton
                                                onEntered: {
                                                    if (slotCombo.popup.opened) return
                                                    /* 12-24: 操作条提示精简为短句（与网页端 data-tip 一致） */
                                                    btFlagTip.show(slotCombo, root.usbSlotSupported ? "选择要配置的槽位（蓝牙 1~3 / USB）"
                                                                                 : "选择要配置的槽位（蓝牙 1~3）")
                                                }
                                                onExited: {
                                                    if (!slotCombo.popup.opened) btFlagTip.hide()
                                                }
                                            }
                                        }
                                        contentItem: Text {
                                            leftPadding: 6
                                            /* 12-23 二版: 20→14，收紧文字到绿色三角的空隙（同槽位/模式） */
                                            rightPadding: 14
                                            /* 同 sleepMinCombo：显示文本不依赖 currentIndex/displayText，直接由 keyConfig.slot/usbAudioMode 反查 */
                                            id: slotContent
                                            text: slotCombo.slotDisplayText()
                                            font: slotCombo.font
                                            color: "#333"
                                            verticalAlignment: Text.AlignVCenter
                                            elide: Text.ElideRight
                                        }
                                        indicator: Canvas {
                                            x: slotCombo.width - width - 7
                                            y: slotCombo.height / 2 - height / 2
                                            width: 7; height: 4
                                            contextType: "2d"
                                            onPaint: {
                                                var ctx = getContext("2d")
                                                ctx.reset()
                                                ctx.moveTo(0, 0)
                                                ctx.lineTo(width, 0)
                                                ctx.lineTo(width / 2, height)
                                                ctx.closePath()
                                                ctx.fillStyle = "#07c160"
                                                ctx.fill()
                                            }
                                        }
                                        popup: Popup {
                                            /* 12-24: 弹层最小宽 64 可能宽于胶囊（如 59），原来 x=0 左对齐会整体右偏；改为相对胶囊水平居中 */
                                            x: (slotCombo.width - width) / 2
                                            y: slotCombo.height + 4
                                            width: Math.max(64, slotCombo.width)
                                            padding: 3
                                            implicitHeight: 30 * slotCombo.model.length + 6
                                            onOpened: btFlagTip.hide()
                                            onClosed: btOptTip.hide()
                                            background: Rectangle {
                                                radius: 8
                                                color: "white"
                                                border.color: "#e0e0e0"
                                                border.width: 1
                                            }
                                            contentItem: ListView {
                                                clip: true
                                                implicitHeight: 30 * slotCombo.model.length
                                                model: slotCombo.delegateModel
                                                currentIndex: slotCombo.highlightedIndex
                                                delegate: ItemDelegate {
                                                    id: slotOptDel
                                                    width: ListView.view.width
                                                    height: 30
                                                    highlighted: ListView.isCurrentItem
                                                    /* USB 槽位只在固件 >= 2.0.0 时提供；版本变化后若当前正停在隐藏的 USB 槽，切回蓝牙1 */
                                                    contentItem: Text {
                                                        text: slotCombo.model[index].text
                                                        color: parent.highlighted ? "#07c160" : "#333"
                                                        font: slotCombo.font
                                                        verticalAlignment: Text.AlignVCenter
                                                        elide: Text.ElideRight
                                                        leftPadding: 6
                                                    }
                                                    background: Rectangle {
                                                        color: parent.highlighted ? "#e6f5ec" : "transparent"
                                                        radius: 6
                                                    }
                                                    MouseArea {
                                                        anchors.fill: parent
                                                        hoverEnabled: true
                                                        cursorShape: Qt.PointingHandCursor
                                                        onEntered: {
                                                            var d = slotCombo.model[index]
                                                            if (d && d.tip) btOptTip.show(slotCombo, slotOptDel, d.tip)
                                                            else btOptTip.hide()
                                                        }
                                                        onExited: btOptTip.hide()
                                                        /* 12-21: USB 为独立第 4 槽，切槽统一走 keyConfig.setSlot(v) 回读该槽配置 */
                                                        onClicked: {
                                                            slotCombo.popup.close()
                                                            var v = slotCombo.model[index].value
                                                            keyConfig.setSlot(v)
                                                            slotCombo.currentIndex = slotCombo.slotIndex()
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }

                                /* 自动休眠（紧凑版） */
                                RowLayout {
                                    spacing: 4
                                    Text { text: "休眠"; font.pointSize: 9; color: "#666" }
                                    ComboBox {
                                        id: sleepMinCombo
                                        font.pointSize: 9
                                        model: [
                                            { text: "45 分钟", value: 45 },
                                            { text: "1 小时", value: 60 },
                                            { text: "1.5 小时", value: 90 },
                                            { text: "2 小时", value: 120 },
                                            { text: "3 小时", value: 180 },
                                            { text: "永不", value: 0 },
                                        ]
                                        textRole: "text"
                                        valueRole: "value"
                                        /* ⚠️ 绝不能给 currentIndex 绑表达式: ComboBox 内部
                                         * (打开/关闭弹窗、键盘导航)会写 currentIndex →
                                         * 断绑定, 之后显示可能变空白(实测"点开下拉再收回 →
                                         * 空白")。改为函数 + 显式同步(初始化/数据变更时赋值)。 */
                                        /* 12-23: 对齐网页端 —— 宽度随当前文本自适应(真实 Text 量宽)
                                           12-23 二版: 靠收窄文字右内边距 20→14 收紧空隙，余量保持 +8 不省略 */
                                        Layout.preferredWidth: Math.ceil(sleepContent.implicitWidth) + 8
                                        function sleepDisplayText() {
                                            var v = keyConfig.sleepMin
                                            var m = sleepMinCombo.model
                                            for (var i = 0; i < m.length; i++)
                                                if (m[i].value === v) return m[i].text
                                            return "45 分钟"
                                        }
                                        function sleepMinIndex() {
                                            var v = keyConfig.sleepMin
                                            for (var i = 0; i < model.length; i++)
                                                if (model[i].value === v) return i
                                            return 0
                                        }
                                        Component.onCompleted: currentIndex = sleepMinIndex()
                                        Connections {
                                            target: keyConfig
                                            function onSleepMinChanged() {
                                                sleepMinCombo.currentIndex = sleepMinCombo.sleepMinIndex()
                                            }
                                        }
                                        /* 防御: currentIndex 可能被控件内部改成无效值, 故仅在
                                         * 合法时才用它的值; 正常选择由弹窗 delegate 直接写回。 */
                                        onActivated: {
                                            if (currentIndex >= 0 && currentIndex < model.length)
                                                keyConfig.setSleepMin(model[currentIndex].value)
                                        }

                                        background: Rectangle {
                                            implicitWidth: sleepMinCombo.width
                                            implicitHeight: 26
                                            radius: 8
                                            color: "white"
                                            border.color: "#d0e0d8"
                                            border.width: 1
                                            /* 12-23: 对齐网页端 —— 悬停休眠框显示白底气泡 */
                                            MouseArea {
                                                anchors.fill: parent
                                                hoverEnabled: true
                                                acceptedButtons: Qt.NoButton
                                                onEntered: {
                                                    if (sleepMinCombo.popup.opened) return
                                                    btFlagTip.show(sleepMinCombo, "无操作后自动休眠的时间（写入后生效）")
                                                }
                                                onExited: {
                                                    if (!sleepMinCombo.popup.opened) btFlagTip.hide()
                                                }
                                            }
                                        }
                                        contentItem: Text {
                                            leftPadding: 6
                                            /* 12-23 二版: 20→14，收紧文字到绿色三角的空隙（同槽位/休眠） */
                                            rightPadding: 14
                                            /* ⚠️ 显示文本【完全不依赖 currentIndex/displayText】:
                                             * 该控件内部会把自己的 currentIndex 改成无效值(实测
                                             * 打开再收起下拉后就变了), 于是 displayText 取不到 →
                                             * 空白/「—」。直接由数据源 keyConfig.sleepMin 反查文本,
                                             * 保证显示永远正确。 */
                                            id: sleepContent
                                            text: sleepMinCombo.sleepDisplayText()
                                            font: sleepMinCombo.font
                                            color: "#333"
                                            verticalAlignment: Text.AlignVCenter
                                            elide: Text.ElideRight
                                        }
                                        indicator: Canvas {
                                            x: sleepMinCombo.width - width - 7
                                            y: sleepMinCombo.height / 2 - height / 2
                                            width: 7; height: 4
                                            contextType: "2d"
                                            onPaint: {
                                                var ctx = getContext("2d")
                                                ctx.reset()
                                                ctx.moveTo(0, 0)
                                                ctx.lineTo(width, 0)
                                                ctx.lineTo(width / 2, height)
                                                ctx.closePath()
                                                ctx.fillStyle = "#07c160"
                                                ctx.fill()
                                            }
                                        }

                                        popup: Popup {
                                            id: sleepPopup
                                            /* 12-24: 悬停项下标（-1=未悬停）；与槽位弹层一致，高亮跟随鼠标移动，移出弹层回到当前选中项 */
                                            property int hoverIdx: -1
                                            onOpened: { hoverIdx = -1; btFlagTip.hide() }
                                            /* 注意：当前 Qt 版本的 Popup 没有 exited 信号，移出某行时由 delegate onHoveredChanged 清掉 hoverIdx */
                                            /* 12-24: 同槽位弹层，宽度大于胶囊时相对胶囊水平居中，避免右偏 */
                                            x: (sleepMinCombo.width - width) / 2
                                            y: sleepMinCombo.height + 4
                                            width: Math.max(72, sleepMinCombo.width)
                                            padding: 3
                                            implicitHeight: 30 * sleepMinCombo.model.length + 6
                                            background: Rectangle {
                                                radius: 8
                                                color: "white"
                                                border.color: "#e0e0e0"
                                                border.width: 1
                                            }
                                            contentItem: ListView {
                                                clip: true
                                                implicitHeight: 30 * sleepMinCombo.model.length
                                                model: sleepMinCombo.delegateModel
                                                /* 12-23: 高亮不跟 ListView.isCurrentItem / ComboBox.highlightedIndex 走 ——
                                                   currentIndex 会被 ComboBox 内部改成无效值(见上方注释)，导致弹层没有选中项高亮；
                                                   改为按数据值直接比对当前休眠设置 */
                                                delegate: ItemDelegate {
                                                    id: sleepOptDel
                                                    width: ListView.view.width
                                                    height: 30
                                                    hoverEnabled: true
                                                    /* 12-24: 当前选中项由数据值比对；鼠标悬停时高亮跟随鼠标（同槽位弹层） */
                                                    property bool isSelected: sleepMinCombo.model[index].value === keyConfig.sleepMin
                                                    highlighted: sleepPopup.hoverIdx >= 0 ? index === sleepPopup.hoverIdx : isSelected
                                                    onHoveredChanged: {
                                                        if (hovered) sleepPopup.hoverIdx = index
                                                        else if (sleepPopup.hoverIdx === index) sleepPopup.hoverIdx = -1
                                                    }
                                                    /* 直接用被点项的 value 写回(不经过 currentIndex/
                                                     * activated —— 控件内部会把 currentIndex 弄坏,
                                                     * 走 activated 会写到错误的值) */
                                                    onClicked: {
                                                        keyConfig.setSleepMin(sleepMinCombo.model[index].value)
                                                        sleepMinCombo.popup.close()
                                                    }
                                                    contentItem: Text {
                                                        text: sleepMinCombo.model[index].text
                                                        color: parent.highlighted ? "#07c160" : "#333"
                                                        font: sleepMinCombo.font
                                                        verticalAlignment: Text.AlignVCenter
                                                        elide: Text.ElideRight
                                                        leftPadding: 6
                                                    }
                                                    background: Rectangle {
                                                        color: parent.highlighted ? "#e6f5ec" : "transparent"
                                                        radius: 6
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }

/* 12-20 对齐网页端：「蓝牙」下拉改名「模式」（与网页端 12-20 版一致）:
                                 * 一级 3 项：3 个蓝牙模式（写入配置 + 重启生效）；
                                 * 12-21: 「USB 麦克风」项移出「模式」下拉，改放到左侧「槽位」下拉的「USB」项
                                 * （设备级 0x08，立即生效；见 slotCombo / KeyConfigManager::setSlot）；
                                 * 悬停某个蓝牙项 → 右侧展开该组合下可选的 HID 项（BLE/BR/EDR · 键鼠/触摸板，对应协议栈关掉的项不列出），
                                 * 悬停二级项 → 弹该项说明气泡；
                                 * 点二级项一次同时提交「蓝牙模式 + HID 通道 + HID 模式」；点一级项只改蓝牙模式。 */
                                RowLayout {
                                    spacing: 4
                                    Text { text: "模式"; font.pointSize: 9; color: "#666" }
                                    ComboBox {
                                        id: btModeCombo
                                        font.pointSize: 9
                                        /* 12-23: 对齐网页端 —— 宽度随当前文本自适应(真实 Text 量宽)
                                           12-23 二版: 靠收窄文字右内边距 20→14 收紧空隙，余量保持 +10 不省略 */
                                        Layout.preferredWidth: Math.ceil(btModeContent.implicitWidth) + 10
                                        /* 12-21: 槽位=USB（界面 USB 视图）时通道只有 USB，模式框只显示「USB HID + 麦克风」且不展开蓝牙选项 */
                                        enabled: !root.usbSlotView
                                        model: [
                                            { text: "BR/EDR + BLE · 麦克风", value: 3,
                                              tip: "蓝牙模式：同时开启经典蓝牙 BR/EDR 与低功耗蓝牙 BLE（BR/EDR 支持麦克风）。写入配置并重启设备后生效" },
                                            { text: "仅 BR/EDR · 麦克风", value: 1,
                                              tip: "蓝牙模式：仅开启经典蓝牙 BR/EDR（键鼠 / HFP 麦克风链路）。写入配置并重启设备后生效" },
                                            { text: "仅 BLE", value: 2,
                                              tip: "蓝牙模式：仅开启低功耗蓝牙 BLE（配置通道 / 信标）。写入配置并重启设备后生效" },
                                        ]
                                        textRole: "text"
                                        valueRole: "value"
                                        /* 当前显示项下标：按槽位 bt_en_flags（USB 麦克风状态改由「槽位」下拉显示） */
                                        function btModeIndex() {
                                            var v = keyConfig.btEnFlags & 3
                                            if (v === 0) v = 3
                                            for (var i = 0; i < model.length; i++)
                                                if (model[i].value === v) return i
                                            return 0
                                        }
                                        /* 12-21: 选中闭合框精简为「协议模式 · HID 模式」：双模显示「双模 · 键鼠/触摸板」,
                                           仅单栈显示「仅 BLE · 键鼠/触摸板」「仅 BR/EDR · 键鼠/触摸板」(通道细节留给展开下拉/提示)。
                                           槽位=USB（USB 麦克风模式）时固定显示「USB 键鼠 + 麦克风」 */
                                        function modeDisplayText() {
                                            if (root.usbSlotView) return "USB 键鼠 + 麦克风"
                                            var v = keyConfig.btEnFlags & 3
                                            if (v === 0) v = 3
                                            var base = "双模"
                                            for (var i = 0; i < model.length; i++) {
                                                if (model[i].value === v) {
                                                    base = (v === 3) ? "双模" : ((v === 1) ? "仅 BR/EDR" : model[i].text)
                                                    break
                                                }
                                            }
                                            var m = (keyConfig.hidMode === 1) ? "触摸板" : "键鼠"
                                            /* 12-21: 双模时给键鼠标明 HID 走哪个通道(BLE/BR/EDR)，单栈模式本身已明确通道 */
                                            if (v === 3) m = ((keyConfig.hidTransport === 0) ? "BLE " : "BR/EDR ") + m
                                            /* 12-21: 只要模式含 BR/EDR 就带上"麦克风"标记(BR/EDR 支持 HFP 麦克风) */
                                            return base + " · " + m + ((v & 1) ? " · 麦克风" : "")
                                        }
                                        /* 点一级项：改槽位 bt_en_flags（写入后重启生效；退出 USB 麦克风模式由「槽位」下拉负责） */
                                        function applyBtOnly(btVal) {
                                            if (!(btVal >= 1 && btVal <= 3))
                                                return
                                            if (btVal !== (keyConfig.btEnFlags & 3))
                                                keyConfig.setBtEnabled(btVal & 1, (btVal & 2) >> 1)
                                        }
                                        /* 点二级项：一次提交「蓝牙模式 + HID 通道 + HID 模式」（对齐网页端 applyBtHidSelection） */
                                        function applyBtHid(btVal, hidVal) {
                                            keyConfig.applyBtHid(btVal, hidVal)
                                        }
                                        Component.onCompleted: currentIndex = btModeIndex()
                                        Connections {
                                            target: keyConfig
                                            function onBtEnFlagsChanged() {
                                                btModeCombo.currentIndex = btModeCombo.btModeIndex()
                                            }
                                            function onHidTransportChanged() {
                                                btModeCombo.currentIndex = btModeCombo.btModeIndex()
                                            }
                                            function onHidModeChanged() {
                                                btModeCombo.currentIndex = btModeCombo.btModeIndex()
                                            }
                                        }
                                        background: Rectangle {
                                            implicitWidth: btModeCombo.width
                                            implicitHeight: 26
                                            radius: 8
                                            color: "white"
                                            border.color: "#d0e0d8"
                                            border.width: 1
                                            /* 12-24: 悬停模式框的提示改为与槽位/休眠一致 —— 显示在控件正上方（btFlagTip），
                                               不再用显示在右侧的 btOptTip */
                                            MouseArea {
                                                anchors.fill: parent
                                                hoverEnabled: true
                                                acceptedButtons: Qt.NoButton
                                                onEntered: {
                                                    if (!btModeCombo.enabled || btModePopup.opened) return
                                                    btFlagTip.show(btModeCombo,
                                                                   "当前：" + btModeCombo.modeDisplayText() + "（切换后需写入并重启生效）")
                                                }
                                                onExited: {
                                                    if (!btModePopup.opened) btFlagTip.hide()
                                                }
                                            }
                                        }
                                        contentItem: Text {
                                            id: btModeContent
                                            leftPadding: 6
                                            /* 12-23 二版: 20→14，收紧文字到绿色三角的空隙（同槽位/休眠） */
                                            rightPadding: 14
                                            text: btModeCombo.modeDisplayText()
                                            font: btModeCombo.font
                                            color: "#333"
                                            verticalAlignment: Text.AlignVCenter
                                            elide: Text.ElideRight
                                        }
                                        indicator: Canvas {
                                            /* 12-21: 槽位=USB 时模式只有「USB HID + 麦克风」且不可展开，不显示绿色下拉三角 */
                                            visible: !root.usbSlotView
                                            x: btModeCombo.width - width - 7
                                            y: btModeCombo.height / 2 - height / 2
                                            width: 7; height: 4
                                            contextType: "2d"
                                            onPaint: {
                                                var ctx = getContext("2d")
                                                ctx.reset()
                                                ctx.moveTo(0, 0)
                                                ctx.lineTo(width, 0)
                                                ctx.lineTo(width / 2, height)
                                                ctx.closePath()
                                                ctx.fillStyle = "#07c160"
                                                ctx.fill()
                                            }
                                        }
                                        popup: Popup {
                                            id: btModePopup
                                            readonly property int rowH: 30
                                            /* 12-23: 主列表宽度按最长一级文案自适应（对齐网页端 .sel-pop 宽度随内容），
                                               不再固定 204 留出右侧大块空白；+24 = 文字左内边距 8 + 右内边距 16（含 › 箭头） */
                                            readonly property int listW: Math.ceil(btModeMeasure.implicitWidth) + 24
                                            readonly property int subW: 172       /* 同网页端 .sel-pop-sub (含"· 麦克风"后缀) */
                                            readonly property int gap: 4          /* 同网页端二级菜单左距 +4 */
                                            /* 内容区高度 = 3 行 + 4px 余量（一级 3 个蓝牙模式；二级 4 项由独立卡片 btSubPopup 显示） */
                                            readonly property int contentH: rowH * 3 + 4
                                            /* 当前高亮（悬停）的一级项下标（-1=不展开二级菜单）及其可选 HID 项 */
                                            property int hoverIndex: -1
                                            property var hoverItems: []
                                            property int hoverSub: -1
                                            x: 0
                                            y: btModeCombo.height + 4
                                            padding: 3
                                            /* 12-20 修正：二级菜单不是套在本弹层里面，而是像网页端 #selPopupSub 一样
                                               独立一张卡片（btSubPopup）浮在主列表右侧 —— 主列表宽度固定，不随二级菜单变宽 */
                                            width: listW + 6
                                            height: contentH + 6
                                            /* 让独立二级菜单卡片贴到主列表右侧（放不下翻到左侧），纵向对齐高亮的父选项并收敛在列表高度内 */
                                            function positionSub() {
                                                var ov = Overlay.overlay
                                                if (!ov || !btSubPopup || hoverIndex < 0) return
                                                var pr
                                                if (btPopBg && btPopBg.width > 0) {
                                                    pr = btPopBg.mapToItem(ov, 0, 0)
                                                    pr = { x: pr.x, y: pr.y, width: btPopBg.width }
                                                } else {
                                                    /* 兜底：弹层背景尚未就绪时按 ComboBox 位置 + popup 偏移推算 */
                                                    var cr = btModeCombo.mapToItem(ov, 0, 0)
                                                    pr = { x: cr.x + btModePopup.x, y: cr.y + btModePopup.y, width: btModePopup.width }
                                                }
                                                var px = Math.round(pr.x + pr.width + gap)
                                                if (px + btSubPopup.width > ov.width - 8)
                                                    px = Math.round(pr.x - btSubPopup.width - gap)
                                                var listTop = pr.y + 3
                                                var listBottom = pr.y + 3 + rowH * 3
                                                var ty = listTop + hoverIndex * rowH
                                                var y = Math.max(listTop, Math.min(listBottom - btSubPopup.height, ty))
                                                btSubPopup.x = px
                                                btSubPopup.y = Math.round(y)
                                            }
                                            /* 12-23: 二级菜单当前项按悬停的父级模式做有效通道换算(仅 BR/EDR / 仅 BLE 时用唯一可用通道) */
                                            function effectiveHidValue() {
                                                if (hoverIndex < 0 || hoverIndex >= btModeCombo.model.length) return -1
                                                var mode = btModeCombo.model[hoverIndex].value
                                                var t = keyConfig.hidTransport
                                                var classicOn = (mode & 1) !== 0
                                                var bleOn = (mode & 2) !== 0
                                                if (t === 1 && !classicOn && bleOn) t = 0
                                                else if (t === 0 && !bleOn && classicOn) t = 1
                                                return t * 2 + ((keyConfig.hidMode === 1) ? 1 : 0)
                                            }
                                            /* 二级项附 tip：悬停时在二级菜单右侧弹说明气泡（文案对齐网页端 hidComboSel 的 data-tip） */
                                            function itemsFor(idx) {
                                                var arr = []
                                                if (idx < 0 || idx >= btModeCombo.model.length) return arr
                                                var v = btModeCombo.model[idx].value
                                                if (!(v >= 1 && v <= 3)) return arr   /* USB 麦克风：无二级菜单 */
                                                /* 12-23: 对齐网页端 —— 二级菜单按功能分组显示：键鼠在前，触摸板在后
                                                   0 BLE·键鼠 → 2 BR/EDR·键鼠 → 1 BLE·触摸板 → 3 BR/EDR·触摸板 */
                                                if (v & 2) {
                                                    arr.push({ label: "BLE · 键鼠", value: 0,
                                                        tip: "HID 走 BLE 通道（描述符不含触摸屏集合）" })
                                                }
                                                if (v & 1) {
                                                    arr.push({ label: "BR/EDR · 键鼠", value: 2,
                                                        tip: "HID 走经典蓝牙 BR/EDR 通道（描述符不含触摸屏集合）" })
                                                }
                                                if (v & 2) {
                                                    arr.push({ label: "BLE · 触摸板", value: 1,
                                                        tip: "HID 走 BLE 通道，触摸板模式：触摸上/下滑等手势可用" })
                                                }
                                                if (v & 1) {
                                                    arr.push({ label: "BR/EDR · 触摸板", value: 3,
                                                        tip: "HID 走经典蓝牙 BR/EDR 通道，触摸板模式：触摸上/下滑等手势可用" })
                                                }
                                                return arr
                                            }
                                            function showSub(idx) {
                                                if (hoverIndex !== idx) {
                                                    hoverIndex = idx
                                                    hoverSub = -1
                                                    hoverItems = itemsFor(idx)
                                                }
                                                btOptTip.hide()
                                                if (hoverItems.length > 0) {
                                                    btSubPopup.height = hoverItems.length * rowH + 4
                                                    positionSub()
                                                    if (!btSubPopup.opened)
                                                        btSubPopup.open()
                                                    /* 12-23: 弹层首次展开时尺寸/位置尚未最终确定，下一帧再定位一次，避免二级菜单错位到主列表上方 */
                                                    Qt.callLater(positionSub)
                                                } else if (btSubPopup.opened) {
                                                    btSubPopup.close()
                                                }
                                            }
                                            /* 12-20 对齐网页端：弹层打开即高亮当前模式项并展开其二级菜单；
                                               悬停其它父项时二级菜单跟随切换，离开父项不收起（同网页端，
                                               方便鼠标跨过间隙移入二级菜单看提示）。 */
                                            onAboutToShow: { btOptTip.hide(); btFlagTip.hide(); showSub(btModeCombo.btModeIndex()) }
                                            onOpened: { Qt.callLater(positionSub) }
                                            onClosed: {
                                                hoverIndex = -1; hoverSub = -1; hoverItems = []
                                                if (btSubPopup.opened) btSubPopup.close()
                                                btOptTip.hide()
                                            }
                                            /* 12-20 背景加 id：气泡定位时以主弹层为参照（同网页端 spShowTip 以面板为参照） */
                                            background: Rectangle {
                                                id: btPopBg
                                                radius: 8
                                                color: "white"
                                                border.color: "#e0e0e0"
                                                border.width: 1
                                            }
                                            contentItem: Item {
                                                /* 隐藏量宽文本：取一级项里最长的一项，决定主列表宽度 */
                                                Text {
                                                    id: btModeMeasure
                                                    visible: false
                                                    font: btModeCombo.font
                                                    text: {
                                                        var best = ""
                                                        for (var i = 0; i < btModeCombo.model.length; i++) {
                                                            if (btModeCombo.model[i].text.length > best.length)
                                                                best = btModeCombo.model[i].text
                                                        }
                                                        return best
                                                    }
                                                }
                                                /* 一级：模式三项（3 个蓝牙模式；USB 麦克风已移到「槽位」下拉） */
                                                Column {
                                                    x: 0; y: 0
                                                    width: btModePopup.listW
                                                    Repeater {
                                                        model: btModeCombo.model
                                                        delegate: Rectangle {
                                                            width: btModePopup.listW
                                                            height: btModePopup.rowH
                                                            radius: 6
                                                            property bool hot: btModePopup.hoverIndex === index
                                                            color: hot ? "#e6f5ec" : "transparent"
                                                            Text {
                                                                anchors.fill: parent
                                                                leftPadding: 8
                                                                rightPadding: 16
                                                                verticalAlignment: Text.AlignVCenter
                                                                text: modelData.text
                                                                font: btModeCombo.font
                                                                /* 与网页端 .sel-opt.hl 一致：高亮项绿底绿字 */
                                                                color: hot ? "#07c160" : "#333"
                                                                elide: Text.ElideRight
                                                            }
                                                            /* 每项右侧带 ›（同网页端 .sel-opt-more：一级项都有二级菜单） */
                                                            Text {
                                                                anchors.right: parent.right
                                                                anchors.rightMargin: 7
                                                                anchors.verticalCenter: parent.verticalCenter
                                                                text: "›"
                                                                font.pixelSize: 13
                                                                color: hot ? "#07c160" : "#999"
                                                                opacity: hot ? 1.0 : 0.65
                                                            }
                                                            MouseArea {
                                                                anchors.fill: parent
                                                                hoverEnabled: true
                                                                cursorShape: Qt.PointingHandCursor
                                                                onEntered: {
                                                                    btModePopup.showSub(index)
                                                                    /* 无二级菜单的一级项（防御分支）：直接在弹层右侧弹该项说明气泡 */
                                                                    if (btModePopup.hoverItems.length === 0)
                                                                        btOptTip.show(btPopBg, parent, modelData.tip)
                                                                }
                                                                onExited: {
                                                                    if (btModePopup.hoverIndex === index && btModePopup.hoverItems.length === 0)
                                                                        btOptTip.hide()
                                                                }
                                                                onClicked: {
                                                                    btModeCombo.applyBtOnly(modelData.value)
                                                                    btModePopup.close()
                                                                }
                                                            }
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                        /* 12-20 二级菜单（对齐网页端 #selPopupSub）：独立卡片浮在主列表右侧（不套在主弹层里），
                                           内容 = 悬停项对应的 HID 项（对应协议栈关掉的不列出，当前生效项绿色）。
                                           位置由 btModePopup.positionSub() 在展开时计算；悬停某项时右侧弹说明气泡 btOptTip。 */
                                        Popup {
                                            id: btSubPopup
                                            parent: Overlay.overlay
                                            padding: 2
                                            /* 12-23: 宽度按二级项最长文案自适应，避免右侧大块空白 */
                                            width: Math.ceil(btSubMeasure.implicitWidth) + 22
                                            height: btModePopup.rowH * 2 + 4
                                            modal: false
                                            closePolicy: Popup.CloseOnEscape
                                            background: Rectangle {
                                                id: btSubBg
                                                radius: 8
                                                color: "white"
                                                border.color: "#e0e0e0"
                                                border.width: 1
                                            }
                                            contentItem: Column {
                                                spacing: 0
                                                /* 隐藏量宽文本：取当前二级项里最长的一项，决定弹层宽度 */
                                                Text {
                                                    id: btSubMeasure
                                                    visible: false
                                                    font: btModeCombo.font
                                                    text: {
                                                        var arr = btModePopup.hoverItems || []
                                                        var best = ""
                                                        for (var i = 0; i < arr.length; i++) {
                                                            if (arr[i].label.length > best.length) best = arr[i].label
                                                        }
                                                        return best
                                                    }
                                                }
                                                Repeater {
                                                    model: btModePopup.hoverItems
                                                    delegate: Rectangle {
                                                        width: btSubPopup.availableWidth
                                                        height: btModePopup.rowH
                                                        radius: 6
                                                        property bool hot: btModePopup.hoverSub === index
                                                        /* 当前生效项 = 通道*2 + 模式（0 BLE·键鼠 1 BLE·触摸板 2 BR/EDR·键鼠 3 BR/EDR·触摸板） */
                                                        property bool isCur: btModePopup.effectiveHidValue() === modelData.value
                                                        /* 网页端二级菜单：当前生效项绿底绿字；hover 只铺浅色底 */
                                                        color: isCur ? "#e6f5ec" : (hot ? "#f4f9f6" : "transparent")
                                                        Text {
                                                            anchors.fill: parent
                                                            leftPadding: 8
                                                            rightPadding: 8
                                                            verticalAlignment: Text.AlignVCenter
                                                            text: modelData.label
                                                            font: btModeCombo.font
                                                            color: isCur ? "#07c160" : "#333"
                                                            elide: Text.ElideRight
                                                        }
                                                        MouseArea {
                                                            anchors.fill: parent
                                                            hoverEnabled: true
                                                            cursorShape: Qt.PointingHandCursor
                                                            onEntered: {
                                                                btModePopup.hoverSub = index
                                                                btOptTip.show(btSubBg, parent, modelData.tip)
                                                            }
                                                            onExited: {
                                                                /* 移动到相邻二级项时 onEntered(新项) 会先于 onExited(旧项) 触发，
                                                                   只在仍是当前悬停项时清状态并收起气泡，避免把新项的提示关掉 */
                                                                if (btModePopup.hoverSub === index) {
                                                                    btModePopup.hoverSub = -1
                                                                    btOptTip.hide()
                                                                }
                                                            }
                                                            onClicked: {
                                                                var bv = btModeCombo.model[btModePopup.hoverIndex].value
                                                                btModeCombo.applyBtHid(bv, modelData.value)
                                                                btModePopup.close()
                                                            }
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                        /* 12-20 选项说明气泡（对齐网页端 .sel-tip）：白底圆角卡片，
                                           显示在面板右侧（放不下翻到左侧），垂直跟随悬停项，
                                           收敛在窗口内。放 Overlay.overlay 层，避免被弹层/卡片裁剪。 */
                                        Rectangle {
                                            id: btOptTip
                                            parent: Overlay.overlay
                                            visible: false
                                            z: 2000
                                            width: Math.min(btOptTipText.implicitWidth + 20, 240)
                                            height: btOptTipText.implicitHeight + 16
                                            radius: 8
                                            color: "#ffffff"
                                            border.color: "#e0e0e0"
                                            border.width: 1
                                            property string message: ""
                                            function show(panel, item, msg) {
                                                if (!msg || msg.length === 0) { hide(); return }
                                                message = msg
                                                var ov = Overlay.overlay
                                                var pr = panel.mapToItem(ov, 0, 0)
                                                var or = item.mapToItem(ov, 0, 0)
                                                var gap = 8, edge = 8
                                                var left = pr.x + panel.width + gap
                                                if (left + width > ov.width - edge) left = pr.x - width - gap
                                                if (left < edge) left = Math.max(edge, Math.min(ov.width - edge - width, pr.x))
                                                var top = or.y + (item.height - height) / 2
                                                top = Math.max(edge, Math.min(ov.height - edge - height, top))
                                                x = Math.round(left)
                                                y = Math.round(top)
                                                visible = true
                                            }
                                            function hide() { visible = false }
                                            Text {
                                                id: btOptTipText
                                                x: 10; y: 8
                                                width: Math.min(implicitWidth, 220)
                                                text: btOptTip.message
                                                color: "#333"
                                                font.pixelSize: 12
                                                lineHeight: 1.55
                                                wrapMode: Text.WordWrap
                                            }
                                        }
                                    }
                                }

                                Item { Layout.fillWidth: true }

                                /* 源槽列表：只列另外两个槽（当前槽不列）。
                                 * 12-03 二版：原来是一个纯白硬边方块＋两行裸文字，看着"糊上去的"。
                                 * 改为卡片式：圆角 + 内边距 + hover 高亮 + 淡入，
                                 * 阴影用多层矩形模拟外发光（不用 DropShadow/MultiEffect，避免额外依赖）。 */
                                Popup {
                                    id: copyMenu
                                    /* 显式挂到 overlay：x/y 才是相对窗口的绝对坐标，
                                     * 也保证不会被状态卡的 clip 裁掉。 */
                                    parent: Overlay.overlay
                                    /* 12-24: 宽度按菜单文案自适应（原固定 152 右侧空一大块），与「复制」胶囊右缘对齐 */
                                    width: Math.ceil(copyMenuMeasure.implicitWidth) + 22
                                    padding: 5
                                    modal: false
                                    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
                                    background: Item {
                                        /* 12-24: 量宽文本移到 Popup 外（见下方 copyMenuMeasure），
                                           Popup 未打开时 background 尚未实例化，量不到宽度会导致初次定位偏移 */
                                        /* 12-03 八版：再收一档（用户："还是有点重，再小点，也不要这么发散"）。
                                         * 边缘 6%→4.5%、铺开 12→8px、衰减 ×0.76→×0.70、边框 →#f2f4f3。
                                         * 实测三档对照（真实尺寸 152×74）：6%/12px 仍偏重；
                                         * 4.5%/9px 是"紧贴卡片的一层薄晕"；3.5%/7px 无边框几乎是平的了。 */
                                        Repeater {
                                            model: 8
                                            delegate: Rectangle {
                                                required property int index
                                                readonly property int d: index + 1
                                                x: -d
                                                y: -d
                                                width: parent.width + 2 * d
                                                height: parent.height + 2 * d
                                                radius: 10 + d
                                                color: Qt.rgba(0, 0, 0, 0.045 * 0.30 * Math.pow(0.70, index))
                                            }
                                        }
                                        Rectangle {
                                            id: copyMenuCard
                                            anchors.fill: parent
                                            radius: 10
                                            color: "#ffffff"
                                            border.color: "#f2f4f3"
                                            border.width: 1
                                        }
                                    }
                                    contentItem: Column {
                                        id: copyMenuCol
                                        spacing: 2
                                        opacity: 0
                                        Component.onCompleted: copyMenuFade.start()
                                        NumberAnimation {
                                            id: copyMenuFade
                                            target: copyMenuCol
                                            property: "opacity"
                                            from: 0; to: 1
                                            duration: 120
                                            easing.type: Easing.OutCubic
                                        }
                                        Repeater {
                                            model: 4
                                            delegate: Rectangle {
                                                required property int index
                                                readonly property bool isSelf: keyConfig.slot === index
                                                visible: !isSelf
                                                width: copyMenu.availableWidth
                                                height: 30
                                                radius: 8
                                                color: cMenuMa.containsMouse ? "#f1f9f4" : "transparent"
                                                Text {
                                                    /* 12-24: 文案在菜单项内水平/垂直居中，左右留白对称 */
                                                    anchors.centerIn: parent
                                                    text: "从 " + (index === 3 ? "USB" : ("蓝牙" + (index + 1))) + " 复制"
                                                    font.pointSize: 10
                                                    color: cMenuMa.containsMouse ? "#07c160" : "#333"
                                                }
                                                MouseArea {
                                                    id: cMenuMa
                                                    anchors.fill: parent
                                                    hoverEnabled: true
                                                    cursorShape: Qt.PointingHandCursor
                                                    onClicked: {
                                                        copyMenu.close()
                                                        keyConfig.copyConfigFromSlot(index)
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                                Rectangle { id: readBtn; width: 50; height: 26; radius: 13; color: rBtnMa.pressed ? "#e6f5ec" : "transparent"; border.color: "#07c160"; border.width: 1
                                    Text { anchors.centerIn: parent; text: "读取"; font.pointSize: 10; color: "#07c160" }
                                    MouseArea { id: rBtnMa; anchors.fill: parent; hoverEnabled: true
                                        /* 12-23: 对齐网页端 —— 悬停显示说明气泡 */
                                        onEntered: btFlagTip.show(readBtn, "从设备读取当前槽位配置")
                                        onExited: btFlagTip.hide()
                                        onClicked: { btFlagTip.hide(); keyConfig.readConfig() } }
                                }
                                Rectangle { id: writeBtn; width: 50; height: 26; radius: 13; color: wBtnMa.pressed ? "#e6f5ec" : "transparent"; border.color: "#07c160"; border.width: 1
                                    Text { anchors.centerIn: parent; text: "写入"; font.pointSize: 10; color: "#07c160" }
                                    MouseArea { id: wBtnMa; anchors.fill: parent; hoverEnabled: true
                                        onEntered: btFlagTip.show(writeBtn, "把当前配置写入设备当前槽位")
                                        onExited: btFlagTip.hide()
                                        onClicked: { btFlagTip.hide(); keyConfig.writeConfig() } }
                                }
                                /* ★ 12-03 槽位复制：把别的槽的按键/功能配置搬进当前槽。
                                 * 复制由 worker 的 copy 命令完成（读源槽→合并→写目标槽），
                                 * 不复制休眠/蓝牙开关/HID 通道；完成后自动重读刷新界面。
                                 * 12-18: 顺序调整为 读取/写入/复制/恢复，复制放写入与恢复中间。 */
                                Rectangle {
                                    id: copyBtn
                                    width: 50; height: 26; radius: 13
                                    color: cpBtnMa.pressed ? "#f4f5f4" : "transparent"
                                    border.color: cpBtnMa.containsMouse ? "#b9dcc8" : "#d8dcd9"
                                    border.width: 1
                                    Text {
                                        anchors.centerIn: parent
                                        text: "复制"
                                        font.pointSize: 10
                                        color: cpBtnMa.containsMouse ? "#333" : "#666"
                                    }
                                    MouseArea {
                                        id: cpBtnMa
                                        anchors.fill: parent
                                        hoverEnabled: true
                                        cursorShape: Qt.PointingHandCursor
                                        /* 12-20 对齐网页端 #copyBtn 的 data-tip：悬停显示说明气泡 */
                                        onEntered: btFlagTip.show(copyBtn, "复制其他槽位的按键配置到当前槽")
                                        onExited: btFlagTip.hide()
                                        onClicked: {
                                            /* ⚠️ 必须把坐标映射到 copyMenu.parent（= Overlay.overlay）
                                             * 再赋值：Popup 的 x/y 是相对**它的 parent** 的。
                                             * 12-03 第一版没写 parent，Qt 默认拿声明处的状态卡当父项，
                                             * 却传了窗口坐标 ⇒ 菜单跑到设备卡片区去了。 */
                                            var ov = copyMenu.parent
                                            var p = cpBtnMa.mapToItem(ov, 0, cpBtnMa.height + 5)
                                            /* 12-24: 水平居中在「复制」胶囊正下方（原先右缘对齐，窄菜单看起来像挂在写入/复制之间） */
                                            copyMenu.x = Math.max(4, Math.min(ov.width - copyMenu.width - 4,
                                                                     p.x + (cpBtnMa.width - copyMenu.width) / 2))
                                            copyMenu.y = p.y
                                            copyMenu.open()
                                        }
                                    }
                                }

                                /* 12-24: 隐藏量宽文本（与复制菜单同字号，放 Popup 外保证定位时已有 implicitWidth） */
                                Text {
                                    id: copyMenuMeasure
                                    visible: false
                                    text: "从 蓝牙1 复制"
                                    font.pointSize: 10
                                }
                                Rectangle { id: resetBtn; width: 50; height: 26; radius: 13; color: rstBtnMa.pressed ? "#fef0e6" : "transparent"; border.color: "#fa9d3b"; border.width: 1
                                    Text { anchors.centerIn: parent; text: "恢复"; font.pointSize: 10; color: "#fa9d3b" }
                                    MouseArea { id: rstBtnMa; anchors.fill: parent; hoverEnabled: true
                                        onEntered: btFlagTip.show(resetBtn, "恢复当前槽位为出厂默认")
                                        onExited: btFlagTip.hide()
                                        onClicked: { btFlagTip.hide(); keyConfig.resetConfig() } }
                                }

                                /* 12-19 操作状态提示：放在操作条最右侧（恢复按钮右边），
                                 * 不再用悬浮 Toast 盖住下方卡片；提示文案已在 KeyConfigManager
                                 * 里精简过（目标 ≤20 字）。 */
                                Text {
                                    id: opStatusText
                                    text: keyConfig.statusMessage
                                    font.pointSize: 10
                                    color: "#07c160"
                                    elide: Text.ElideRight
                                    horizontalAlignment: Text.AlignRight
                                    verticalAlignment: Text.AlignVCenter
                                    /* 12-23: 成功类提示显示 3 秒后自动隐藏，失败/错误提示保持显示
                                     * 01-01: “XX已更改，写入后生效”这类待写入提示也不再常驻 ——
                                     *   与成功类一样 3 秒后自动隐藏；
                                     *   失败/错误(失败/错误/超时/请)与进行中(正在...)的提示保持显示 */
                                    property bool autoHidden: false
                                    visible: text.length > 0 && !autoHidden
                                    Connections {
                                        target: keyConfig
                                        function onStatusMessageChanged() {
                                            opStatusText.autoHidden = false
                                            opStatusTimer.stop()
                                            var msg = keyConfig.statusMessage
                                            if (msg.length === 0)
                                                return
                                            if (msg.indexOf("失败") >= 0 || msg.indexOf("错误") >= 0
                                                    || msg.indexOf("超时") >= 0 || msg.indexOf("请") >= 0)
                                                return                      /* 失败/错误/需要用户操作的提示：常显 */
                                            if (msg.indexOf("正在") === 0)
                                                return                      /* 进行中：由后续结果提示替换 */
                                            opStatusTimer.restart()         /* 其余提示统一 3 秒 */
                                        }
                                    }
                                    Timer {
                                        id: opStatusTimer
                                        interval: 3000
                                        repeat: false
                                        onTriggered: {
                                            opStatusText.autoHidden = true
                                            btFlagTip.hide()
                                        }
                                    }
                                    Layout.minimumWidth: 0
                                    Layout.maximumWidth: Math.max(0, opBar.width - opBar.opBarFixedWidth - 12)
                                    /* 静止态空间不够被省略时，悬停用气泡看全文 */
                                    HoverHandler {
                                        id: opStatusHover
                                        enabled: opStatusText.visible && opStatusText.truncated
                                        onHoveredChanged: {
                                            if (hovered)
                                                btFlagTip.show(opStatusText, keyConfig.statusMessage)
                                            else
                                                btFlagTip.hide()
                                        }
                                    }
                                }

                                /* 操作条里除状态文本外各控件的总占位（用于给状态文本算上限：
                                 * 槽位组 ~100 + 休眠组 ~106 + 蓝牙组 ~144 + 按钮组 ~218 + 间距/边距 ~54 ≈ 622） */
                                readonly property real opBarFixedWidth: 630
                            }
                        }

                        /* macOS 诊断说明条：把"下一步具体做什么"写清楚。
                         * 这几条是换机场景的必要信息：
                         *   · 每个蓝牙槽位是**不同的本机蓝牙地址**（bt_identity.c），
                         *     而槽位只在开机瞬间由按键决定（bt_multi_boot_select）——
                         *     所以"设备当前跑在哪个槽位"决定这台 Mac 能不能连上。
                         *   · 固件连接模式有白名单，只放行本槽位已记录的那台电脑。
                         *   · 固件只在开机/按键后广播 60s 就停播进深睡。
                         *   · 按住 L 键会清掉原电脑在该槽位的配对；换机优先用没占用的槽位。 */
                        Rectangle {
                            Layout.fillWidth: true
                            Layout.leftMargin: 12
                            Layout.rightMargin: 12
                            Layout.bottomMargin: 6
                            height: btDiagText.implicitHeight + 12
                            radius: 6
                            visible: root.isMacOS && !portDetector.deviceConnected
                                     && !lightMonitor.bleConnected
                                     && lightMonitor.bleDiagnostic !== ""
                            color: {
                                if (lightMonitor.bleDiagnostic === "noperm") return "#fff1f0"
                                if (lightMonitor.bleDiagnostic === "found"
                                        || lightMonitor.bleDiagnostic === "paired") return "#f0f7ff"
                                return "#fffbe6"
                            }
                            border.width: 1
                            border.color: {
                                if (lightMonitor.bleDiagnostic === "noperm") return "#ffccc7"
                                if (lightMonitor.bleDiagnostic === "found"
                                        || lightMonitor.bleDiagnostic === "paired") return "#bae0ff"
                                return "#ffe58f"
                            }
                            Text {
                                id: btDiagText
                                anchors.fill: parent
                                anchors.margins: 6
                                wrapMode: Text.WordWrap
                                font.pointSize: 9
                                color: "#555"
                                text: {
                                    switch (lightMonitor.bleDiagnostic) {
                                    case "btoff":
                                        return "这台 Mac 的蓝牙处于关闭状态。请打开「系统设置 → 蓝牙」后重试（点上方按钮可直接打开）。"
                                    case "noperm":
                                        return "客户端没有蓝牙权限，扫描会被系统静默拦截——表现得和“设备不在附近”完全一样。"
                                             + "请到「系统设置 → 隐私与安全性 → 蓝牙」勾选 VibeKey-F3 Studio，然后重启客户端。"
                                    case "slot":
                                        return "扫描到了 VibeKey-F3，但它的蓝牙地址和本机配对的那个不一样——"
                                             + "说明设备现在停在别的蓝牙槽位上（每个槽位的蓝牙地址不同）。"
                                             + "请把设备关机，按住本机对应槽位的「C」键再开机（C1/C2/C3 = 蓝牙1/2/3），"
                                             + "然后点上方按钮重新检查。这台 Mac 配过哪个槽位就是哪个 C 键。"
                                    case "paired":
                                        return "这台 Mac 有 VibeKey-F3 的配对记录，但当前没有连接。请到「系统设置 → 蓝牙」点击连接；"
                                             + "若连不上，先确认设备开在**同一个槽位**上（关机后按住本机配过的那个 C 键开机）。"
                                             + "如果这个槽位本来就该给这台 Mac 用，也可以让设备进入配对模式重配："
                                             + "关机后按住 L1/L2/L3（对应槽位）开机，黄灯闪烁时配对。"
                                    case "busy":
                                        return "系统显示设备已连接，但客户端拿不到配置通道（常见于旧的配对记录残留）。"
                                             + "请到「系统设置 → 蓝牙」里“忽略此设备”，然后关机按住对应槽位的 L 键开机（黄灯闪）重新配对。"
                                    case "found":
                                        return "已扫描到 VibeKey，但系统未连接。请打开「系统设置 → 蓝牙」连接它；"
                                             + "若连接失败，说明设备当前槽位绑定在另一台电脑上 —— 关机后按住 L2/L3（选没占用的槽位）开机，"
                                             + "黄灯闪烁时再配对。注意：L 键会清掉原电脑在该槽位的配对，换机请优先用没占用的槽位。"
                                    default:
                                        return "附近没有扫描到 VibeKey。设备空闲 60 秒会停止广播进入休眠：先按任意键唤醒（或短按开机），"
                                             + "再点上方按钮重新检查。若设备正连着另一台电脑，它不会广播——请先关掉那台电脑的蓝牙或把设备关机。"
                                             + "若要用另一个槽位，需关机后按住对应的 C 键（连接）或 L 键（重新配对）开机。"
                                             + "也可以直接用 USB 线连接——插线即可配置，不需要蓝牙。"
                                    }
                                }
                            }
                        }

                        /* 12-13 蓝牙开关悬停提示：复用本文件自绘气泡方案
                         * (不用 ToolTip.background/contentItem——Qt 6.11 qmltypes 里
                         * 没声明这些成员，见 logoTip 处说明)。放在 Overlay.overlay
                         * 层避免被裁剪；show() 每次按目标按钮实时算位置。 */
                        Rectangle {
                            id: btFlagTip
                            parent: Overlay.overlay
                            visible: false
                            z: 1000
                            /* 12-23: 改为与其他悬停提示一致的白底卡片，不再用深灰黑底 */
                            width: Math.min(btFlagTipText.implicitWidth + 20, 300)
                            height: btFlagTipText.implicitHeight + 14
                            radius: 8
                            color: "#ffffff"
                            border.color: "#e0e0e0"
                            border.width: 1
                            property string message: ""
                            function show(target, msg) {
                                message = msg
                                var p = target.mapToItem(Overlay.overlay,
                                                         target.width / 2, -6)
                                x = p.x - width / 2
                                y = p.y - height
                                if (x < 4) x = 4
                                if (x + width > Overlay.overlay.width - 4)
                                    x = Overlay.overlay.width - width - 4
                                visible = true
                            }
                            function hide() { visible = false }
                            Text {
                                id: btFlagTipText
                                anchors.centerIn: parent
                                width: Math.min(implicitWidth, 280)
                                text: btFlagTip.message
                                color: "#333333"
                                font.pixelSize: 12
                                wrapMode: Text.WordWrap
                            }
                        }
                        /* Device visual + settings popup */
                        Rectangle {
                            id: keyConfigArea
                            Layout.fillWidth: true
                            Layout.fillHeight: true
                            color: "white"
                            clip: true

                            property real deviceScale: {
                                var availH = mainStack.height - 116
                                var byH = (availH - 160) / 230
                                var byW = (mainStack.width - 320) / 94
                                return Math.max(0.65, Math.min(0.9, Math.min(byH, byW)))
                            }
                            /* ★ 10-05: 卡片与设备图之间的"呼吸间距"(自然像素, 会再乘 deviceScale)。
                             * 原为 左列 10 / 右列 12 —— 实际只有 9~10.8px, 用户反馈
                             * "卡片不要靠产品图太近"。网页端 `03-cards.css` 的三列 gap 是
                             * **32px**(注释:"设备与卡片两侧的呼吸区"), 这里取 32 与之对齐
                             * (实际 ≈28.8px @ deviceScale=0.9)。
                             * 提成属性是为了以后只改这一处 —— 4 个卡片的 defX 都引用它。 */
                            property real cardGap: 32
                            onDeviceScaleChanged: {
                                Qt.callLater(keyConfigArea.relayoutLCards)
                                Qt.callLater(keyConfigArea.relayoutRCards)
                            }
                            property real keyNaturalX: 12
                            property real keyNaturalY: 18
                            property real keyNaturalW: 58
                            property real keyNaturalH: 56
                            property real keyNaturalGap: 8
                            /* KEY L1 侧键在设备图左侧的自然坐标(原图 82x230 像素坐标系) */
                            property real l1NaturalX: 2
                            property real l1NaturalY: 28
                            property real l1NaturalW: 12
                            property real l1NaturalH: 42
                            /* 12-25: L1 实际侧键凸起很小(设备图量得 y≈25.5~38.5, x≈0~3)，
                             * l1Natural* 仍用于卡片默认位置；热点单独用这组坐标对齐实际按键，
                             * 尺寸/居中方式与 L2/L3 热点一致(14x20, 以侧键为中心)。 */
                            property real l1HotNaturalX: -4
                            property real l1HotNaturalY: 22
                            property real l1HotNaturalW: 14
                            property real l1HotNaturalH: 20
                            /* 09-05: EC 编码器旋钮(设备图右缘凸出旋钮)。09-06 修:
                             * 编码器旋钮实际在设备图右缘中上部(C1 键高度, 用户箭头所指),
                             * 原 ecNaturalY=182 指到设备下部(C3 键高度)的红色按钮, 导致
                             * EC 卡片虚线小圆点指错位置。
                             * ecNaturalY = 虚线锚点高度; ecCardNaturalY = 卡片默认停留
                             * 高度(独立控制, 避免锚点上移后卡片与 C1 卡片默认重叠)。 */
                            property real ecNaturalY: 45
                            property real ecNaturalH: 10
                            /* 09-06: 卡片列默认位置。EC 卡片(4行, 高约80px)比 C 卡片
                             * (2行, 高约46px)高近一倍, 小窗口(scale≈0.8)下间距不足会
                             * 叠在一起。为保证任意窗口尺寸下都有间隙:
                             * C1 上移到列顶(-41), EC 放 C1/C2 之间(44, 贴近锚点50),
                             * C2/C3 各下移20 给 EC 让位(虚线斜约18px, 可接受)。 */
                            property real c1CardNaturalY: -51
                            property real ecCardNaturalY: 59
                            property real c2CardNaturalY: 169
                            property real c3CardNaturalY: 259
                            /* 09-06: 右列卡片整体垂直偏移(自然单位, 随 deviceScale 缩放)。
                             * ★ 11-23 由 +8 改为 -6，让右列【上下居中于设备图】：
                             *   列顶 C1 = -51，列底 C3 = 259 + 卡片高(≈51) = 310
                             *   ⇒ 列中心 = 129.5，而设备中心 = 230/2 = 115
                             *   ⇒ 需上移 14.5；原 +8 反而又往下推了 8，合计偏低 ~22px，
                             *     表现为"右列明显偏下、C3 卡片贴到面板底边"(用户反馈)。
                             * 微调只需改这一个数：负数上移、正数下移。 */
                            property real rightCardsYOffset: -6
                            /* 09-05: L2/L3 侧键(设备图左缘的两个小圆点凸起)。
                             * l2/l3NaturalY = 热点矩形顶部; 连线端点 = 矩形中心。
                             * lHotNaturalX = 圆点中心 X(自然坐标, 按设备图 82x230 目测)。
                             * 偏了只影响热点/红线的视觉对位, 可微调。 */
                            /* ★ 11-23 对齐网页版：网页端用的是【按设备图高度归一化】的
                             * 锚点（web_config/js/15-capture-edit.js 的 L_NUB）：
                             *   l_key.0=0.1383  l_key.1=0.2880  l_key.2=0.4543
                             * 乘本端自然高度 230 ⇒ 中心 31.8 / 66.2 / 104.5。
                             * 原值 38 / 73 / 115 是"目测"出来的，整体偏低 6~10px，
                             * 表现为虚线端点落在按键上沿而非中心（用户反馈）。
                             * 端点 = 热点矩形中心，所以热点与虚线一并修正。 */
                            property real l2NaturalY: 56.2     /* 66.2 - lNaturalH/2 */
                            property real l3NaturalY: 94.5     /* 104.5 - lNaturalH/2 */
                            property real lNaturalW: 14
                            property real lNaturalH: 20
                            property real lHotNaturalX: 3
                            /* 08-31: 绑定到 C++ 的 configRead 属性，比只依赖信号更可靠 */
                            property bool hasRead: keyConfig.configRead
                            /* 12-25: 设备图物理按键 / 卡片互相联动高亮
                             * hoveredKeyIndex  = 鼠标停在设备图某个物理按键上
                             * hoveredCardIndex = 鼠标停在某张配置卡片上
                             * 两者任一命中同一按键时：该按键热点、对应卡片、连接虚线一起变绿 */
                            property int hoveredKeyIndex: -1
                            property int hoveredCardIndex: -1
                            onHoveredKeyIndexChanged: lineCanvas.requestPaint()
                            /* 12-03: 首次读到配置时卡片刚变可见，此时 delegates 的高度/位置还没定，
                             * 直接 requestPaint 会画在旧几何上 ⇒ 用户看到"刚打开时线不对，拖动卡片才正常"
                             * （拖动会触发一次重排+重绘）。这里排到下一轮事件循环再统一重排/居中/重绘。 */
                            onHasReadChanged: Qt.callLater(function() {
                                keyConfigArea.relayoutLCards()
                                keyConfigArea.centerRCards()
                                lineCanvas.requestPaint()
                            })

                            /* 09-07: L/R 列信息卡在默认状态下均分间隙。
                             * 保持每列最上、最下卡片位置不变, 把中间卡片均匀插空, 让默认
                             * 间隙一致。空间不足(会重叠)时退化为 8px 最小间隙并向下推开。
                             * 内容变高/缩放变化/显示时自动触发(Qt.callLater 防绑定环)。 */
                            function distributeCardGaps(items) {
                                var minGap = 8
                                var n = items.length
                                if (n < 2) return
                                // 按自然默认位置排序, 默认状态即 L1/L2/L3 或 C1/EC/C2/C3 顺序
                                items.sort(function(a, b) { return a.defY - b.defY })
                                // 顶/底卡片位置(含手动拖拽偏移)保持不变, 只在它们之间均分
                                var topY = items[0].defY + items[0].dragOffsetY
                                var bottomY = items[n-1].defY + items[n-1].dragOffsetY + items[n-1].height
                                var span = bottomY - topY
                                var totalItemH = 0
                                for (var i = 0; i < n; i++) totalItemH += items[i].height
                                var gap = (span - totalItemH) / (n - 1)
                                if (gap < minGap) gap = minGap
                                var y = topY
                                for (var j = 0; j < n; j++) {
                                    if (j > 0) y += gap
                                    /* 改写 dragOffsetY 而非 y —— 直接写 y 会解除绑定,
                                     * 放大窗口后卡片停在旧位置; 写偏移保留绑定, 默认位置随窗口重算 */
                                    if (y !== items[j].y) items[j].dragOffsetY = y - items[j].defY
                                    y += items[j].height
                                }
                            }

                            function relayoutLCards() {
                                var items = []
                                if (l1InfoCard.visible) items.push(l1InfoCard)
                                for (var i = 0; i < 2; i++) {
                                    var it = lCardRepeater.itemAt(i)
                                    if (it && it.visible) items.push(it)
                                }
                                distributeCardGaps(items)
                                /* 12-03: 重排会改 dragOffsetY ⇒ 卡片位置变了，画布必须跟着重画，
                                 * 否则线还停在旧端点上（"拖动卡片才对齐"就是这么来的）。 */
                                lineCanvas.requestPaint()
                            }

                            /* ★★ 11-23 右列改为【按真实高度整体垂直居中】。
                             * 原来的 distributeCardGaps() 是"顶卡片不动、底卡片按 defY 固定"，
                             * 卡片一变高就只能往下长 —— 手势模式下每张 C 卡多一排
                             * "单击/双击/长按"、EC 卡也变高，整列直接长出面板底边被裁
                             * (用户反馈"还是会被挤下")。
                             * 现在按实际 height 求和后把整列居中到设备中心：
                             * 常规/手势两种密度都自动居中，多出来的高度上下各分一半，
                             * 不会再全部堆在下面。 */
                            function centerRCards() {
                                var items = []
                                for (var i = 0; i < 3; i++) {
                                    var it = cCardRepeater.itemAt(i)
                                    if (it && it.visible) items.push(it)
                                }
                                if (ecInfoCard.visible) items.push(ecInfoCard)
                                if (items.length < 2) return

                                items.sort(function(a, b) { return a.defY - b.defY })

                                var gap = 8 * deviceScale          /* 视觉间距 8px, 随缩放 */
                                var totalH = 0
                                for (var k = 0; k < items.length; k++) totalH += items[k].height
                                var span = totalH + gap * (items.length - 1)

                                /* rightCardsYOffset 仍作为【整体微调】保留：
                                 * 居中之后想再上下挪一点，改那个数即可（负数上移）。 */
                                var centerY = deviceFrame.y + deviceFrame.height / 2
                                              + rightCardsYOffset * deviceScale
                                var y = centerY - span / 2
                                for (var j = 0; j < items.length; j++) {
                                    /* 改写 dragOffsetY 而不是 y —— 保持 defY 的声明式绑定，
                                     * 窗口缩放时默认位置仍会重算（同 distributeCardGaps 的约定） */
                                    if (y !== items[j].y) items[j].dragOffsetY = y - items[j].defY
                                    y += items[j].height + gap
                                }
                                /* 12-03: 同 distributeCardGaps —— 卡片动了就得重画连线 */
                                lineCanvas.requestPaint()
                            }

                            function relayoutRCards() { centerRCards() }

                            /* ---- 12-19 卡片位置统一复位（对齐网页端右上角「恢复卡片位置」） ----
                             * 注意：dragOffsetY 同时被 distributeCardGaps/centerRCards 用来做自动排布，
                             * 不能拿偏移是否为 0 判断"用户拖过" —— 用各卡片自己的 wasDragged 标记。 */
                            property bool anyCardMoved: false
                            function syncCardMoved() {
                                var moved = l1InfoCard.wasDragged || ecInfoCard.wasDragged
                                for (var i = 0; !moved && i < cCardRepeater.count; i++) {
                                    var c = cCardRepeater.itemAt(i)
                                    if (c && c.wasDragged) moved = true
                                }
                                for (var j = 0; !moved && j < lCardRepeater.count; j++) {
                                    var l = lCardRepeater.itemAt(j)
                                    if (l && l.wasDragged) moved = true
                                }
                                anyCardMoved = moved
                            }
                            function resetCardPositions() {
                                l1InfoCard.dragOffsetX = 0; l1InfoCard.dragOffsetY = 0; l1InfoCard.wasDragged = false
                                ecInfoCard.dragOffsetX = 0; ecInfoCard.dragOffsetY = 0; ecInfoCard.wasDragged = false
                                for (var i = 0; i < cCardRepeater.count; i++) {
                                    var c = cCardRepeater.itemAt(i)
                                    if (c) { c.dragOffsetX = 0; c.dragOffsetY = 0; c.wasDragged = false }
                                }
                                for (var j = 0; j < lCardRepeater.count; j++) {
                                    var l = lCardRepeater.itemAt(j)
                                    if (l) { l.dragOffsetX = 0; l.dragOffsetY = 0; l.wasDragged = false }
                                }
                                /* 偏移清零后走正常自动排布（左列均分间隙 / 右列整体居中）回到默认位置，并重画连线 */
                                relayoutLCards()
                                relayoutRCards()
                                lineCanvas.requestPaint()
                                syncCardMoved()
                            }

                            function showKeySettings(ki) {
                                if (keyConfig.captureIndex >= 0 && keyConfig.captureIndex !== ki)
                                    keyConfig.cancelCapture()
                                if (ki === 7) {   /* 09-06: EC 编码器走专属弹窗(三手势动作),
                                                   * 通用弹窗无其编辑区, 原实现打开后只能看不能改 */
                                    openEcSettings()
                                    return
                                }
                                keySettingsPopup.selectedKeyIndex = ki
                                if (ki < 3) {
                                    keySettingsPopup.cGestureState = 0
                                } else if (ki === 3 || ki === 5 || ki === 6) {
                                    /* 09-07: L 键三手势 —— 默认编辑"单击", 模式/手势下拉待 open 后同步 */
                                    keySettingsPopup.lGestureState = 0
                                }
                                keySettingsPopup.open()
                                /* 09-07: 同步放到 open() 之后 —— 弹窗内容实例化后再读写子控件才稳妥 */
                                if (ki < 3) {
                                    keySettingsPopup.syncFromColor()
                                    keySettingsPopup.syncCKeyMode()
                                    keySettingsPopup.syncCKeyCombo()
                                } else if (ki === 3 || ki === 5 || ki === 6) {
                                    keySettingsPopup.syncLModeUi()
                                    keySettingsPopup.syncLGCombo()
                                }
                                syncLKeyCombo()
                            }

                            /* 09-05: L1/L2/L3 动作组合框与设备配置同步。
                             * 每次打开弹窗显式设置(用户选择会断开 currentIndex 的声明式绑定,
                             * 声明式绑定本身不可靠, 必须在 open 前手动同步)。
                             * L1(索引 3) 用 l1Model(含"空中鼠标"), L2/L3(5/6) 用 cModel。 */
                            function syncLKeyCombo() {
                                var ki = keySettingsPopup.selectedKeyIndex
                                if (ki !== 3 && ki !== 5 && ki !== 6) return
                                var which = (ki === 3) ? 2 : ki - 5
                                var av = lKeyActionValue(which)
                                /* 大类: 鼠标族(含空中鼠标)归"鼠标" */
                                var cat = (av === "wheel_up" || av === "wheel_down" || av === "mouse_left" ||
                                           av === "mouse_right" || av === "mouse_middle" || av === "airmouse") ? "mouse" : av
                                var tm = lTypeCombo.model
                                for (var i = 0; i < tm.length; i++) {
                                    if (tm[i].v === cat) { lTypeCombo.currentIndex = i; break }
                                }
                                /* 细分: 12-21 起 L1/L2/L3 所有键统一用 l1TriggerModel(含空中鼠标) */
                                lTriggerCombo.model = lTypeCombo.l1TriggerModel
                                var mm = lTriggerCombo.model
                                for (var j = 0; j < mm.length; j++) {
                                    if (mm[j].v === av) { lTriggerCombo.currentIndex = j; break }
                                }
                                /* 多媒体细分同步 */
                                var mk = lKeyMap(which).keycode
                                var mmm = lMmCombo.model
                                for (var k = 0; k < mmm.length; k++) {
                                    if (mmm[k].v === mk) { lMmCombo.currentIndex = k; break }
                                }
                                /* 触摸板手势细分同步 */
                                var tpm = lTpCombo.model
                                for (var t = 0; t < tpm.length; t++) {
                                    if (tpm[t].v === mk) { lTpCombo.currentIndex = t; break }
                                }
                            }

                            /* 返回指定按键在 keyConfigArea 坐标系中的中心点（用于画红线） */
                            function hotspotCenter(ki) {
                                var cx, cy
                                if (ki === 3) { // L1 -> 设备左侧长条侧键中心（侧键凸出在设备图外，用硬坐标修正）
                                    cx = deviceFrame.x   /* 端点贴住设备图左缘的实际侧键凸起；绿框悬停时由短实线头压住框边 */
                                    /* 11-23: 38 → 31.8。网页端 L1 锚点 = 0.1383 × 高度，
                                     * 230 × 0.1383 = 31.8。原值偏低 6px，线插在按键上沿。 */
                                    cy = deviceFrame.y + (keyConfigArea.l1HotNaturalY + keyConfigArea.l1HotNaturalH / 2) * deviceScale
                                } else if (ki >= 0 && ki < 3) { // C1-C3 -> 各自色块右侧边缘中点
                                    cx = deviceFrame.x + (keyNaturalX + keyNaturalW) * deviceScale
                                    cy = deviceFrame.y + (keyNaturalY + ki * (keyNaturalH + keyNaturalGap) + keyNaturalH / 2) * deviceScale
                                } else if (ki === 4) { // 摇一摇 -> 设备中心
                                    cx = deviceFrame.x + deviceFrame.width / 2
                                    cy = deviceFrame.y + deviceFrame.height / 2
                                } else if (ki === 5 || ki === 6) { // 09-05: L2/L3 -> 设备左缘小圆点中心
                                    var lk = (ki === 5) ? l2NaturalY : l3NaturalY
                                    /* 12-25: 端点落在设备图左缘的实际侧键凸起上(x=0)；
                                     * 热点绿框左缘在 -4，补的 3px 短实线头正好压住绿框边。 */
                                    cx = deviceFrame.x
                                    cy = deviceFrame.y + (lk + lNaturalH / 2) * deviceScale
                                } else if (ki === 7) { // 09-05: EC 编码器 -> 右缘中上部凸出旋钮中心(09-06 修: 原指下部红按钮)
                                    /* 12-25: 端点落在 EC 热点绿框右外缘(热点 x 到 deviceFrame 右缘), 贴紧绿框 */
                                    cx = deviceFrame.x + deviceFrame.width
                                    cy = deviceFrame.y + (ecNaturalY + ecNaturalH / 2) * deviceScale
                                } else {
                                    return null
                                }
                                return Qt.point(cx, cy)
                            }

                            /* 08-31: StackLayout 只对自己的直接子项设 visible，本 Rectangle 是孙项，
                             * 它的 visible 恒为 true，onVisibleChanged 永远不会触发。
                             * 因此改用 currentTab 判断当前是否停在按键配置页。 */
                            property bool isActiveTab: currentTab === 1

                            onVisibleChanged: {
                                if (visible) {
                                    /* 09-07 修: 必须与上方 deviceScale 属性绑定【同公式】。
                                     * 旧版此处用了另一套 keyConfigArea 尺寸 + [0.8,1.35] 区间,
                                     * 导致切页再切回时被覆盖成更大的 scale, C/L/EC 卡片纵向
                                     * 间距被整体拉大。改用与属性绑定一致的 mainStack 公式,
                                     * 仅强制重绑一次(隐藏期 mainStack 尺寸异常时的残留值兜底)。 */
                                    deviceScale = Qt.binding(function() {
                                        var availH = mainStack.height - 116
                                        var byH = (availH - 160) / 230
                                        var byW = (mainStack.width - 320) / 94
                                        return Math.max(0.65, Math.min(0.9, Math.min(byH, byW)))
                                    })
                                }
                            }

                            /* 切到按键配置页时，若设备已连上且还没读过，自动读一次 */
                            onIsActiveTabChanged: {
                                if (isActiveTab && portDetector.deviceConnected && !hasRead)
                                    keyConfig.readConfig()
                            }

                            /* 开局就插着设备的情况：deviceConnectedChanged 可能在 QML 加载完成前
                             * 就发过了，上面两个入口都抓不到，这里补一次。 */
                            Component.onCompleted: {
                                if (isActiveTab && portDetector.deviceConnected && !hasRead)
                                    keyConfig.readConfig()
                            }

                            Connections {
                                target: keyConfig
                                function onPhysicalKeyPressed(keyIndex) {
                                    currentTab = 1
                                    keyConfigArea.showKeySettings(keyIndex)
                                }
                                function onCaptured(keyIndex, modifier, keycode) {
                                    refreshKeyTick++
                                    /* 09-07: C 键手势键盘捕获结束(索引=10+ki*3+g) → 同步下拉/编辑态 */
                                    if (keyIndex >= 10 && keyIndex < 19 && keySettingsPopup.opened &&
                                        keySettingsPopup.selectedKeyIndex >= 0 && keySettingsPopup.selectedKeyIndex < 3) {
                                        keySettingsPopup.syncCKeyCombo()
                                        keySettingsPopup.syncCKeyMode()
                                    }
                                    /* 09-07: L 键手势键盘捕获结束(索引=19+li*3+g) → 同步下拉/编辑态 */
                                    if (keyIndex >= 19 && keyIndex < 28 && keySettingsPopup.opened &&
                                        (keySettingsPopup.selectedKeyIndex === 3 ||
                                         keySettingsPopup.selectedKeyIndex === 5 ||
                                         keySettingsPopup.selectedKeyIndex === 6)) {
                                        keySettingsPopup.syncLModeUi()
                                        keySettingsPopup.syncLGCombo()
                                    }
                                }
                            }

                            /* 08-31: 「设备连上就自动读」由 C++ KeyConfigManager 负责
                             * （带 150ms 延迟，等 QML 就绪），这里不再重复触发，避免
                             * 两条路径同时调 readConfig() 冒出"正在处理中..."。
                             * ⚠️ 千万别给 hasRead 赋值！它是绑定到 keyConfig.configRead
                             * 的属性，一旦赋值就断开绑定，之后 configRead 变化不再更新，
                             * 会导致"拔掉再插上不显示"。断线复位由 C++ 处理。 */

                            Item {
                                id: deviceFrame
                                anchors.centerIn: parent
                                width: 82 * keyConfigArea.deviceScale
                                height: 230 * keyConfigArea.deviceScale
                                onXChanged: lineCanvas.requestPaint()
                                onYChanged: lineCanvas.requestPaint()
                                onWidthChanged: lineCanvas.requestPaint()
                                onHeightChanged: lineCanvas.requestPaint()

                                Image {
                                    id: deviceImage
                                    anchors.fill: parent
                                    source: "qrc:/VibeKey-F3.png"
                                    smooth: true
                                    fillMode: Image.PreserveAspectFit
                                }

                                Repeater {
                                    id: keyHotspotRepeater
                                    model: 4
                                    delegate: Rectangle {
                                        id: keyHotspot
                                        property int ki: index
                                        visible: keyConfigArea.hasRead
                                        x: (ki === 3) ? (keyConfigArea.l1HotNaturalX * keyConfigArea.deviceScale)
                                                      : (keyConfigArea.keyNaturalX * keyConfigArea.deviceScale)
                                        y: (ki === 3) ? (keyConfigArea.l1HotNaturalY * keyConfigArea.deviceScale)
                                                      : ((keyConfigArea.keyNaturalY + ki * (keyConfigArea.keyNaturalH + keyConfigArea.keyNaturalGap)) * keyConfigArea.deviceScale)
                                        width: (ki === 3) ? (keyConfigArea.l1HotNaturalW * keyConfigArea.deviceScale)
                                                          : (keyConfigArea.keyNaturalW * keyConfigArea.deviceScale)
                                        height: (ki === 3) ? (keyConfigArea.l1HotNaturalH * keyConfigArea.deviceScale)
                                                           : (keyConfigArea.keyNaturalH * keyConfigArea.deviceScale)
                                        radius: (ki === 3) ? 6 : 10
                                        color: {
                                            if (ki === 3) return "#15ffffff"
                                            var kc0 = keyConfig.keyConfigs && keyConfig.keyConfigs[ki]
                                            if (kc0 && kc0.rgb_enabled) {
                                                var alpha = 0.35
                                                var c = kc0.rgb_color
                                                return Qt.rgba(((c >> 16) & 0xFF) / 255, ((c >> 8) & 0xFF) / 255, (c & 0xFF) / 255, alpha)
                                            }
                                            return "#15ffffff"
                                        }
                                        border.color: "transparent"
                                        border.width: 0

                                        MouseArea {
                                            anchors.fill: parent
                                            hoverEnabled: true
                                            cursorShape: Qt.PointingHandCursor
                                            onClicked: keyConfigArea.showKeySettings(ki)
                                            onEntered: keyConfigArea.hoveredKeyIndex = ki
                                            onExited: if (keyConfigArea.hoveredKeyIndex === ki) keyConfigArea.hoveredKeyIndex = -1
                                        }
                                    }
                                }

                                /* 09-05: L2/L3 侧键热点(设备左缘小圆点, 可点弹出快捷键设置) */
                                Repeater {
                                    id: lKeyHotspotRepeater
                                    model: 2
                                    delegate: Rectangle {
                                        property int ki: 5 + index
                                        visible: keyConfigArea.hasRead
                                        x: (keyConfigArea.lHotNaturalX - keyConfigArea.lNaturalW / 2) * keyConfigArea.deviceScale
                                        y: ((index === 0) ? keyConfigArea.l2NaturalY
                                                          : keyConfigArea.l3NaturalY) * keyConfigArea.deviceScale
                                        width: keyConfigArea.lNaturalW * keyConfigArea.deviceScale
                                        height: keyConfigArea.lNaturalH * keyConfigArea.deviceScale
                                        radius: 6
                                        color: "#15ffffff"
                                        border.color: "transparent"
                                        border.width: 0

                                        MouseArea {
                                            anchors.fill: parent
                                            hoverEnabled: true
                                            cursorShape: Qt.PointingHandCursor
                                            onClicked: keyConfigArea.showKeySettings(ki)
                                            onEntered: keyConfigArea.hoveredKeyIndex = ki
                                            onExited: if (keyConfigArea.hoveredKeyIndex === ki) keyConfigArea.hoveredKeyIndex = -1
                                        }
                                    }
                                }

                                /* 12-25: EC 编码器旋钮热点(设备右缘凸出旋钮) ——
                                 * 悬停联动 EC 卡片与虚线高亮, 点击打开 EC 专属弹窗 */
                                Rectangle {
                                    visible: keyConfigArea.hasRead
                                    x: 70 * keyConfigArea.deviceScale
                                    y: 36 * keyConfigArea.deviceScale
                                    width: 12 * keyConfigArea.deviceScale
                                    height: 28 * keyConfigArea.deviceScale
                                    radius: 6
                                    color: "transparent"
                                    border.color: "transparent"
                                    border.width: 0

                                    MouseArea {
                                        anchors.fill: parent
                                        hoverEnabled: true
                                        cursorShape: Qt.PointingHandCursor
                                        onClicked: keyConfigArea.showKeySettings(7)
                                        onEntered: keyConfigArea.hoveredKeyIndex = 7
                                        onExited: if (keyConfigArea.hoveredKeyIndex === 7) keyConfigArea.hoveredKeyIndex = -1
                                    }
                                }
                            }

                            /* KEY L1 空中鼠标状态提示卡片（09-03 改造：可拖动，红线连接） */
                            Rectangle {
                                id: l1InfoCard
                                objectName: "cardL1"
                                property int cardIndex: 3
                                property bool hovered: false
                                onHoveredChanged: lineCanvas.requestPaint()
                                visible: keyConfigArea.hasRead
                                onVisibleChanged: if (visible) Qt.callLater(keyConfigArea.relayoutLCards)
                                onHeightChanged: Qt.callLater(keyConfigArea.relayoutLCards)
                                /* 09-07: 默认位置绑定 + 拖动偏移 —— 拖动只改 offset 不破坏绑定,
                                 * 放大窗口时 defX/defY 随窗口重算, 卡片不再错位 */
                                property real defX: deviceFrame.x - width - keyConfigArea.cardGap * keyConfigArea.deviceScale
                                property real defY: deviceFrame.y + keyConfigArea.l1NaturalY * keyConfigArea.deviceScale
                                   + (keyConfigArea.l1NaturalH * keyConfigArea.deviceScale - height) / 2
                                   - 20 * keyConfigArea.deviceScale
                                property real dragOffsetX: 0
                                property real dragOffsetY: 0
                                property real pressCardX: 0
                                property real pressCardY: 0
                                property real pressGlobalX: 0
                                property real pressGlobalY: 0
                                property bool wasDragged: false
                                onWasDraggedChanged: keyConfigArea.syncCardMoved()
                                x: defX + dragOffsetX
                                y: defY + dragOffsetY
                                width: lKeyIsRegular(2) ? Math.max(200, Math.max(l1TitleRow.implicitWidth, l1RegText.implicitWidth) + 16) : 200
                                height: l1InfoCol.height + 12
                                radius: 8
                                color: "#ffffff"
                                border.color: (hovered || keyConfigArea.hoveredKeyIndex === cardIndex) ? "#07c160" : "#ececec"
                                border.width: (hovered || keyConfigArea.hoveredKeyIndex === cardIndex) ? 0.5 : 0

                                /* 12-23: 卡片阴影改为多层低透明度扩散，过渡更柔和、不生硬 */
                                Rectangle { anchors.fill: parent; anchors.margins: -1; radius: parent.radius + 1; color: "#09000000"; z: -1 }
                                Rectangle {
                                    anchors.fill: parent
                                    anchors.margins: -2
                                    radius: parent.radius + 2
                                    color: "#06000000"
                                    z: -1
                                }
                                Rectangle {
                                    anchors.fill: parent
                                    anchors.margins: -4
                                    radius: parent.radius + 4
                                    color: "#03000000"
                                    z: -1
                                }
                                Rectangle {
                                    anchors.fill: parent
                                    anchors.margins: -7
                                    radius: parent.radius + 7
                                    color: "#01000000"
                                    z: -1
                                }

                                onXChanged: lineCanvas.requestPaint()
                                onYChanged: lineCanvas.requestPaint()

                                ColumnLayout {
                                    id: l1InfoCol
                                    anchors.left: parent.left
                                    anchors.right: parent.right
                                    anchors.verticalCenter: parent.verticalCenter
                                    anchors.leftMargin: 8
                                    anchors.rightMargin: 8
                                    spacing: 5

                                    RowLayout {
                                        id: l1TitleRow
                                        spacing: 4
                                        Text {
                                            text: "KEY L1:"
                                            font.pointSize: 10
                                            color: "#333"
                                            font.bold: true
                                            Layout.fillWidth: true
                                        }
                                        Rectangle {
                                            Layout.preferredHeight: 18
                                            radius: 4
                                            color: "#07c160"
                                            Layout.alignment: Qt.AlignVCenter
                                            Layout.preferredWidth: l1ModeLabel.implicitWidth + 14
                                            Text {
                                                id: l1ModeLabel
                                                anchors.centerIn: parent
                                                text: lKeyIsRegular(2) ? "常规模式" : "手势模式"
                                                font.pointSize: 8
                                                color: "white"
                                                font.bold: true
                                            }
                                        }
                                    }

                                    RowLayout {
                                        visible: !lKeyIsRegular(2)
                                        spacing: 3
                                        Repeater {
                                            model: 3
                                            Rectangle {
                                                Layout.preferredWidth: 58
                                                Layout.preferredHeight: 38
                                                radius: 4
                                                color: "#f5f5f5"
                                                ColumnLayout {
                                                    anchors.fill: parent
                                                    anchors.margins: 2
                                                    spacing: 0
                                                    Text {
                                                        text: ["单击", "双击", "长按"][index]
                                                        font.pointSize: 7
                                                        color: "#999"
                                                        Layout.fillWidth: true
                                                        horizontalAlignment: Text.AlignHCenter
                                                    }
                                                    Text {
                                                        text: { var _ = refreshKeyTick; return lKeyGestureStatusText(2, index) }
                                                        font.pointSize: 8
                                                        color: "#333"
                                                        Layout.fillWidth: true
                                                        horizontalAlignment: Text.AlignHCenter
                                                        elide: Text.ElideRight
                                                    }
                                                }
                                            }
                                        }
                                    }

                                    Rectangle {
                                        visible: lKeyIsRegular(2)
                                        Layout.fillWidth: true
                                        Layout.preferredHeight: 28
                                        radius: 4
                                        color: "#f5f5f5"
                                        Text {
                                            id: l1RegText
                                            anchors.fill: parent
                                            anchors.leftMargin: 6
                                            anchors.rightMargin: 6
                                            verticalAlignment: Text.AlignVCenter
                                            text: { var _ = refreshKeyTick; return lKeyStatusText(2) }
                                            font.pointSize: 9
                                            color: "#333"
                                        }
                                    }
                                }

                                MouseArea {
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    onPressed: {
                                        parent.wasDragged = false
                                        parent.pressCardX = parent.x
                                        parent.pressCardY = parent.y
                                        var _g = mapToGlobal(Qt.point(mouseX, mouseY))
                                        parent.pressGlobalX = _g.x
                                        parent.pressGlobalY = _g.y
                                    }
                                    onPositionChanged: {
                                        if (!pressed) return   /* 09-07 修: 悬停移动不拖动, 仅按住才累加偏移 */
                                        var _g = mapToGlobal(Qt.point(mouseX, mouseY))
                                        var dx = _g.x - parent.pressGlobalX
                                        var dy = _g.y - parent.pressGlobalY
                                        if (Math.abs(dx) > 2 || Math.abs(dy) > 2) {
                                            parent.wasDragged = true
                                            parent.dragOffsetX = Math.max(-parent.defX, Math.min(keyConfigArea.width - parent.width - parent.defX, parent.pressCardX + dx - parent.defX))
                                            parent.dragOffsetY = Math.max(-parent.defY, Math.min(keyConfigArea.height - parent.height - parent.defY, parent.pressCardY + dy - parent.defY))
                                        }
                                    }
                                    cursorShape: pressed ? Qt.ClosedHandCursor : Qt.PointingHandCursor
                                    onClicked: { if (!parent.wasDragged) keyConfigArea.showKeySettings(l1InfoCard.cardIndex) }
                                    onEntered: { parent.hovered = true; keyConfigArea.hoveredCardIndex = parent.cardIndex }
                                    onExited: { parent.hovered = false; if (keyConfigArea.hoveredCardIndex === parent.cardIndex) keyConfigArea.hoveredCardIndex = -1 }
                                }
                            }

                            /* 09-03: 摇一摇状态卡片 —— 固定左下角，不连红线，仅点击弹窗。
                             * 仅新固件(52B 回包)才有此功能, 但旧固件读回默认"关", 卡片
                             * 同样显示(写回仍安全: python 用 43B payload, 旧固件忽略新字段)。 */
                            Rectangle {
                                id: shakeInfoCard
                                property int cardIndex: 4
                                property bool hovered: false
                                visible: keyConfigArea.hasRead
                                x: 12
                                y: keyConfigArea.height - height - 12
                                width: shakeInfoCol.width + 16
                                height: shakeInfoCol.height + 12
                                radius: 8
                                color: "#ffffff"
                                border.color: (hovered || keyConfigArea.hoveredKeyIndex === cardIndex) ? "#07c160" : "#ececec"
                                border.width: (hovered || keyConfigArea.hoveredKeyIndex === cardIndex) ? 0.5 : 0

                                Rectangle { anchors.fill: parent; anchors.margins: -1; radius: parent.radius + 1; color: "#09000000"; z: -1 }
                                Rectangle {
                                    anchors.fill: parent
                                    anchors.margins: -2
                                    radius: parent.radius + 2
                                    color: "#06000000"
                                    z: -1
                                }
                                Rectangle {
                                    anchors.fill: parent
                                    anchors.margins: -4
                                    radius: parent.radius + 4
                                    color: "#03000000"
                                    z: -1
                                }
                                Rectangle {
                                    anchors.fill: parent
                                    anchors.margins: -7
                                    radius: parent.radius + 7
                                    color: "#01000000"
                                    z: -1
                                }

                                Column {
                                    id: shakeInfoCol
                                    anchors.centerIn: parent
                                    spacing: 2
                                    Text {
                                        text: "摇一摇:"
                                        font.pointSize: 10
                                        font.bold: true
                                        color: "#666"
                                    }
                                    Text {
                                        text: shakeStatusLine()
                                        font.pointSize: 9
                                        color: "#333"
                                        width: 170
                                        elide: Text.ElideRight
                                    }
                                }

                                MouseArea {
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    cursorShape: Qt.PointingHandCursor
                                    onClicked: {
                                        if (keyConfig.captureIndex === -2)
                                            keyConfig.cancelCapture()   /* 正在捕获摇一摇时点卡片=取消 */
                                        shakeSettingsPopup.open()
                                    }
                                    onEntered: parent.hovered = true
                                    onExited: parent.hovered = false
                                }
                            }

                            /* ★ 12-03 HID 通道已并入顶部操作条（与网页版一致），
                             * 设备区不再有 HID 浮动卡。
                             * 原「蓝牙」开关卡片更早已按需求移除 —— 经典 + BLE 两套协议栈
                             * **固定全开**，不给用户改（固件侧 key_config_bt_flags()
                             * 也常量返回 0x03，双保险）。
                             * 注意：设备区这里曾因两块卡互相引用导致首帧 NaN → Debug 版 abort，
                             * 现在没有任何浮动卡，这个坑自然消失，不要再往这里塞互相引用的卡。 */

                            /* KEY C1/C2/C3 配置卡片（可拖动，红线连接） */
                            Repeater {
                                id: cCardRepeater
                                model: 3
                                delegate: Rectangle {
                                    property int ki: index
                                    objectName: "cardC" + (ki + 1)
                                    property int cardIndex: ki
                                    property bool hovered: false
                                    onHoveredChanged: lineCanvas.requestPaint()
                                    visible: keyConfigArea.hasRead
                                    onVisibleChanged: if (visible) Qt.callLater(keyConfigArea.relayoutRCards)
                                    onHeightChanged: Qt.callLater(keyConfigArea.relayoutRCards)
                                    /* 09-07: 默认位置绑定 + 拖动偏移(见 L1 卡说明) */
                                    property real defX: deviceFrame.x + deviceFrame.width + keyConfigArea.cardGap * keyConfigArea.deviceScale
                                    property real defY: deviceFrame.y
                                          + (ki === 0 ? keyConfigArea.c1CardNaturalY
                                                      : ki === 1 ? keyConfigArea.c2CardNaturalY
                                                                 : keyConfigArea.c3CardNaturalY) * keyConfigArea.deviceScale
                                          + keyConfigArea.rightCardsYOffset * keyConfigArea.deviceScale
                                          - height / 2
                                    property real dragOffsetX: 0
                                    property real dragOffsetY: 0
                                    property real pressCardX: 0
                                    property real pressCardY: 0
                                    property real pressGlobalX: 0
                                    property real pressGlobalY: 0
                                    property bool wasDragged: false
                                    onWasDraggedChanged: keyConfigArea.syncCardMoved()
                                    x: defX + dragOffsetX
                                    y: defY + dragOffsetY
                                    width: 220
                                    height: cCardContent.implicitHeight + 12
                                    radius: 8
                                    color: "#ffffff"
                                    border.color: (hovered || keyConfigArea.hoveredKeyIndex === cardIndex) ? "#07c160" : "#ececec"
                                    border.width: (hovered || keyConfigArea.hoveredKeyIndex === cardIndex) ? 0.5 : 0

                                    Rectangle { anchors.fill: parent; anchors.margins: -1; radius: parent.radius + 1; color: "#09000000"; z: -1 }
                                    Rectangle {
                                        anchors.fill: parent
                                        anchors.margins: -2
                                        radius: parent.radius + 2
                                        color: "#06000000"
                                        z: -1
                                    }
                                    Rectangle {
                                        anchors.fill: parent
                                        anchors.margins: -4
                                        radius: parent.radius + 4
                                        color: "#03000000"
                                        z: -1
                                    }
                                    Rectangle {
                                        anchors.fill: parent
                                        anchors.margins: -7
                                        radius: parent.radius + 7
                                        color: "#01000000"
                                        z: -1
                                    }

                                    onXChanged: lineCanvas.requestPaint()
                                    onYChanged: lineCanvas.requestPaint()

                                    ColumnLayout {
                                            id: cCardContent
                                            anchors.left: parent.left
                                            anchors.right: parent.right
                                            anchors.verticalCenter: parent.verticalCenter
                                            anchors.leftMargin: 8
                                            anchors.rightMargin: 8
                                            spacing: 5

                                            /* 标题行: RGB色块 + KEY C1: + 绿色模式标签 */
                                            RowLayout {
                                                Layout.fillWidth: true
                                                spacing: 4

                                                Rectangle {
                                                    Layout.preferredWidth: 16; Layout.preferredHeight: 16; radius: 4
                                                    Layout.alignment: Qt.AlignVCenter
                                                    color: {
                                                        var kc1 = keyConfig.keyConfigs && keyConfig.keyConfigs[ki]
                                                        if (kc1 && kc1.rgb_enabled) {
                                                            var c = kc1.rgb_color
                                                            return Qt.rgba(((c >> 16) & 0xFF) / 255, ((c >> 8) & 0xFF) / 255, (c & 0xFF) / 255, 0.35)
                                                        }
                                                        return "#cccccc"
                                                    }
                                                    border.color: "#dddddd"
                                                    border.width: 1
                                                }

                                                Text {
                                                    text: "KEY C" + (ki + 1) + ":"
                                                    font.pointSize: 10
                                                    color: "#333"
                                                    font.bold: true
                                                    Layout.fillWidth: true
                                                }

                                                Rectangle {
                                                    Layout.preferredHeight: 20
                                                    radius: 4
                                                    color: "#07c160"
                                                    Layout.alignment: Qt.AlignVCenter
                                                    Layout.preferredWidth: modeLabel.implicitWidth + 16
                                                    Text {
                                                        id: modeLabel
                                                        anchors.centerIn: parent
                                                        text: cKeyIsRegular(ki) ? "常规模式" : "手势模式"
                                                        font.pointSize: 8
                                                        color: "white"
                                                        font.bold: true
                                                    }
                                                }
                                            }

                                            /* 手势模式: 三列 单击/双击/长按 */
                                            RowLayout {
                                                visible: !cKeyIsRegular(ki)
                                                Layout.fillWidth: true
                                                Layout.preferredHeight: 40
                                                spacing: 4

                                                Repeater {
                                                    model: 3
                                                    Rectangle {
                                                        Layout.fillWidth: true
                                                        Layout.preferredHeight: 40
                                                        radius: 4
                                                        color: "#f5f5f5"
                                                        ColumnLayout {
                                                            anchors.fill: parent
                                                            anchors.margins: 3
                                                            spacing: 0
                                                            Text {
                                                                text: ["单击", "双击", "长按"][index]
                                                                font.pointSize: 7
                                                                color: "#999"
                                                                Layout.fillWidth: true
                                                                horizontalAlignment: Text.AlignHCenter
                                                            }
                                                            Text {
                                                                text: { var _ = refreshKeyTick; return cKeyStatusText(ki, index) }
                                                                font.pointSize: 8
                                                                color: "#333"
                                                                Layout.fillWidth: true
                                                                horizontalAlignment: Text.AlignHCenter
                                                                elide: Text.ElideRight
                                                            }
                                                        }
                                                    }
                                                }
                                            }

                                            /* 常规模式: 一列 */
                                            Rectangle {
                                                visible: cKeyIsRegular(ki)
                                                Layout.fillWidth: true
                                                Layout.preferredHeight: 30
                                                radius: 4
                                                color: "#f5f5f5"
                                                Text {
                                                    anchors.fill: parent
                                                    anchors.leftMargin: 8
                                                    verticalAlignment: Text.AlignVCenter
                                                    text: { var _ = refreshKeyTick; return cKeyStatusText(ki, 0) }
                                                    font.pointSize: 9
                                                    color: "#333"
                                                }
                                            }
                                        }

                                        MouseArea {
                                                    anchors.fill: parent
                                            hoverEnabled: true
                                            onPressed: {
                                                parent.wasDragged = false
                                                parent.pressCardX = parent.x
                                                parent.pressCardY = parent.y
                                                var _g = mapToGlobal(Qt.point(mouseX, mouseY))
                                                parent.pressGlobalX = _g.x
                                                parent.pressGlobalY = _g.y
                                            }
                                            onPositionChanged: {
                                                if (!pressed) return   /* 09-07 修: 悬停移动不拖动, 仅按住才累加偏移 */
                                                var _g = mapToGlobal(Qt.point(mouseX, mouseY))
                                                var dx = _g.x - parent.pressGlobalX
                                                var dy = _g.y - parent.pressGlobalY
                                                if (Math.abs(dx) > 2 || Math.abs(dy) > 2) {
                                                    parent.wasDragged = true
                                                    parent.dragOffsetX = Math.max(-parent.defX, Math.min(keyConfigArea.width - parent.width - parent.defX, parent.pressCardX + dx - parent.defX))
                                                    parent.dragOffsetY = Math.max(-parent.defY, Math.min(keyConfigArea.height - parent.height - parent.defY, parent.pressCardY + dy - parent.defY))
                                                }
                                            }
                                            cursorShape: pressed ? Qt.ClosedHandCursor : Qt.PointingHandCursor
                                            onClicked: { if (!parent.wasDragged) keyConfigArea.showKeySettings(ki) }
                                            onEntered: { parent.hovered = true; keyConfigArea.hoveredCardIndex = parent.cardIndex }
                                            onExited: { parent.hovered = false; if (keyConfigArea.hoveredCardIndex === parent.cardIndex) keyConfigArea.hoveredCardIndex = -1 }
                                        }
                                    }
                                }

                                /* 09-05: KEY L2/L3 快捷键卡片(设备左缘, 与 C 卡同款可拖动+红线)。
                                 * 无 RGB 硬件 -> 不带色块; 索引 5/6(3=L1, 4=摇一摇)。 */
                                Repeater {
                                    id: lCardRepeater
                                    model: 2
                                    delegate: Rectangle {
                                        property int ki: 5 + index
                                        property int which: index    /* 0=L2 1=L3, 供内层 Repeater 访问 */
                                        property int cardIndex: ki   /* 红线画布按 cardIndex 找端点 */
                                        objectName: "cardL" + (index + 2)
                                        property bool hovered: false
                                    onHoveredChanged: lineCanvas.requestPaint()
                                        visible: keyConfigArea.hasRead
                                        onVisibleChanged: if (visible) Qt.callLater(keyConfigArea.relayoutLCards)
                                        onHeightChanged: Qt.callLater(keyConfigArea.relayoutLCards)
                                        /* 09-07: 默认位置绑定 + 拖动偏移(见 L1 卡说明) */
                                        property real defX: deviceFrame.x - width - keyConfigArea.cardGap * keyConfigArea.deviceScale
                                        property real defY: deviceFrame.y
                                          + (((index === 0) ? keyConfigArea.l2NaturalY : keyConfigArea.l3NaturalY)
                                             + keyConfigArea.lNaturalH / 2) * keyConfigArea.deviceScale
                                          - height / 2
                                        property real dragOffsetX: 0
                                        property real dragOffsetY: 0
                                        property real pressCardX: 0
                                        property real pressCardY: 0
                                        property real pressGlobalX: 0
                                        property real pressGlobalY: 0
                                        property bool wasDragged: false
                                        onWasDraggedChanged: keyConfigArea.syncCardMoved()
                                        x: defX + dragOffsetX
                                        y: defY + dragOffsetY
                                        width: lKeyIsRegular(which) ? Math.max(200, Math.max(lTitleRow.implicitWidth, lRegText.implicitWidth) + 16) : 200
                                        height: lCardContent.implicitHeight + 12
                                        radius: 8
                                        color: "#ffffff"
                                        border.color: (hovered || keyConfigArea.hoveredKeyIndex === cardIndex) ? "#07c160" : "#ececec"
                                        border.width: (hovered || keyConfigArea.hoveredKeyIndex === cardIndex) ? 0.5 : 0

                                        Rectangle { anchors.fill: parent; anchors.margins: -1; radius: parent.radius + 1; color: "#09000000"; z: -1 }
                                        Rectangle {
                                            anchors.fill: parent
                                            anchors.margins: -2
                                            radius: parent.radius + 2
                                            color: "#06000000"
                                            z: -1
                                        }
                                        Rectangle {
                                            anchors.fill: parent
                                            anchors.margins: -4
                                            radius: parent.radius + 4
                                            color: "#03000000"
                                            z: -1
                                        }
                                        Rectangle {
                                            anchors.fill: parent
                                            anchors.margins: -7
                                            radius: parent.radius + 7
                                            color: "#01000000"
                                            z: -1
                                        }

                                        onXChanged: lineCanvas.requestPaint()
                                        onYChanged: lineCanvas.requestPaint()

                                        ColumnLayout {
                                            id: lCardContent
                                            anchors.left: parent.left
                                            anchors.right: parent.right
                                            anchors.verticalCenter: parent.verticalCenter
                                            anchors.leftMargin: 8
                                            anchors.rightMargin: 8
                                            spacing: 5

                                            RowLayout {
                                                id: lTitleRow
                                                Layout.fillWidth: true
                                                spacing: 4
                                                Text {
                                                    text: "KEY L" + (which + 2) + ":"
                                                    font.pointSize: 10
                                                    color: "#333"
                                                    font.bold: true
                                                    Layout.fillWidth: true
                                                }
                                                Rectangle {
                                                    Layout.preferredHeight: 18
                                                    radius: 4
                                                    color: "#07c160"
                                                    Layout.alignment: Qt.AlignVCenter
                                                    Layout.preferredWidth: lModeLabel.implicitWidth + 14
                                                    Text {
                                                        id: lModeLabel
                                                        anchors.centerIn: parent
                                                        text: lKeyIsRegular(which) ? "常规模式" : "手势模式"
                                                        font.pointSize: 8
                                                        color: "white"
                                                        font.bold: true
                                                    }
                                                }
                                            }

                                            RowLayout {
                                                visible: !lKeyIsRegular(which)
                                                spacing: 3
                                                Repeater {
                                                    model: 3
                                                    Rectangle {
                                                        Layout.preferredWidth: 58
                                                        Layout.preferredHeight: 38
                                                        radius: 4
                                                        color: "#f5f5f5"
                                                        ColumnLayout {
                                                            anchors.fill: parent
                                                            anchors.margins: 2
                                                            spacing: 0
                                                            Text {
                                                                text: ["单击", "双击", "长按"][index]
                                                                font.pointSize: 7
                                                                color: "#999"
                                                                Layout.fillWidth: true
                                                                horizontalAlignment: Text.AlignHCenter
                                                            }
                                                            Text {
                                                                text: { var _ = refreshKeyTick; return lKeyGestureStatusText(which, index) }
                                                                font.pointSize: 8
                                                                color: "#333"
                                                                Layout.fillWidth: true
                                                                horizontalAlignment: Text.AlignHCenter
                                                                elide: Text.ElideRight
                                                            }
                                                        }
                                                    }
                                                }
                                            }

                                            Rectangle {
                                                visible: lKeyIsRegular(which)
                                                Layout.fillWidth: true
                                                Layout.preferredHeight: 28
                                                radius: 4
                                                color: "#f5f5f5"
                                                Text {
                                                    id: lRegText
                                                    anchors.fill: parent
                                                    anchors.leftMargin: 6
                                                    anchors.rightMargin: 6
                                                    verticalAlignment: Text.AlignVCenter
                                                    text: { var _ = refreshKeyTick; return lKeyStatusText(which) }
                                                    font.pointSize: 9
                                                    color: "#333"
                                                }
                                            }
                                        }

                                        MouseArea {
                                            anchors.fill: parent
                                            hoverEnabled: true
                                            onPressed: {
                                                parent.wasDragged = false
                                                parent.pressCardX = parent.x
                                                parent.pressCardY = parent.y
                                                var _g = mapToGlobal(Qt.point(mouseX, mouseY))
                                                parent.pressGlobalX = _g.x
                                                parent.pressGlobalY = _g.y
                                            }
                                            onPositionChanged: {
                                                if (!pressed) return   /* 09-07 修: 悬停移动不拖动, 仅按住才累加偏移 */
                                                var _g = mapToGlobal(Qt.point(mouseX, mouseY))
                                                var dx = _g.x - parent.pressGlobalX
                                                var dy = _g.y - parent.pressGlobalY
                                                if (Math.abs(dx) > 2 || Math.abs(dy) > 2) {
                                                    parent.wasDragged = true
                                                    parent.dragOffsetX = Math.max(-parent.defX, Math.min(keyConfigArea.width - parent.width - parent.defX, parent.pressCardX + dx - parent.defX))
                                                    parent.dragOffsetY = Math.max(-parent.defY, Math.min(keyConfigArea.height - parent.height - parent.defY, parent.pressCardY + dy - parent.defY))
                                                }
                                            }
                                            cursorShape: pressed ? Qt.ClosedHandCursor : Qt.PointingHandCursor
                                            onClicked: { if (!parent.wasDragged) keyConfigArea.showKeySettings(ki) }
                                            onEntered: { parent.hovered = true; keyConfigArea.hoveredCardIndex = parent.cardIndex }
                                            onExited: { parent.hovered = false; if (keyConfigArea.hoveredCardIndex === parent.cardIndex) keyConfigArea.hoveredCardIndex = -1 }
                                        }
                                    }
                                }

                                /* 09-05: EC 编码器配置卡片(三手势: 旋转上/按下/旋转下, 可拖动+红线) */
                                Rectangle {
                                    id: ecInfoCard
                                    property int cardIndex: 7
                                    objectName: "cardEC"
                                    property bool hovered: false
                                    onHoveredChanged: lineCanvas.requestPaint()
                                    visible: keyConfigArea.hasRead
                                    onVisibleChanged: if (visible) Qt.callLater(keyConfigArea.relayoutRCards)
                                    onHeightChanged: Qt.callLater(keyConfigArea.relayoutRCards)
                                    /* 09-07: 默认位置绑定 + 拖动偏移(见 L1 卡说明) */
                                    property real defX: deviceFrame.x + deviceFrame.width + keyConfigArea.cardGap * keyConfigArea.deviceScale
                                    property real defY: deviceFrame.y
                                      + keyConfigArea.ecCardNaturalY * keyConfigArea.deviceScale
                                      + keyConfigArea.rightCardsYOffset * keyConfigArea.deviceScale
                                      - height / 2
                                    property real dragOffsetX: 0
                                    property real dragOffsetY: 0
                                    property real pressCardX: 0
                                    property real pressCardY: 0
                                    property real pressGlobalX: 0
                                    property real pressGlobalY: 0
                                    property bool wasDragged: false
                                    onWasDraggedChanged: keyConfigArea.syncCardMoved()
                                    x: defX + dragOffsetX
                                    y: defY + dragOffsetY
                                    width: 220
                                    height: ecCardContent.implicitHeight + 12
                                    radius: 8
                                    color: "#ffffff"
                                    border.color: (hovered || keyConfigArea.hoveredKeyIndex === cardIndex) ? "#07c160" : "#ececec"
                                    border.width: (hovered || keyConfigArea.hoveredKeyIndex === cardIndex) ? 0.5 : 0

                                    Rectangle { anchors.fill: parent; anchors.margins: -1; radius: parent.radius + 1; color: "#09000000"; z: -1 }
                                    Rectangle {
                                        anchors.fill: parent
                                        anchors.margins: -2
                                        radius: parent.radius + 2
                                        color: "#06000000"
                                        z: -1
                                    }
                                    Rectangle {
                                        anchors.fill: parent
                                        anchors.margins: -4
                                        radius: parent.radius + 4
                                        color: "#03000000"
                                        z: -1
                                    }
                                    Rectangle {
                                        anchors.fill: parent
                                        anchors.margins: -7
                                        radius: parent.radius + 7
                                        color: "#01000000"
                                        z: -1
                                    }

                                    onXChanged: lineCanvas.requestPaint()
                                    onYChanged: lineCanvas.requestPaint()

                                    ColumnLayout {
                                        id: ecCardContent
                                        anchors.left: parent.left
                                        anchors.right: parent.right
                                        anchors.verticalCenter: parent.verticalCenter
                                        anchors.leftMargin: 8
                                        anchors.rightMargin: 6
                                        spacing: 4

                                        /* 标题 + 模式徽标 */
                                        RowLayout {
                                            id: ecTitleRow
                                            Layout.fillWidth: true
                                            spacing: 4
                                            Text {
                                                text: "EC 编码器:"
                                                font.pointSize: 10
                                                font.bold: true
                                                color: "#666"
                                                Layout.fillWidth: true
                                                elide: Text.ElideRight
                                            }
                                            Rectangle {
                                                Layout.preferredHeight: 20
                                                radius: 4
                                                color: "#07c160"
                                                Layout.alignment: Qt.AlignVCenter
                                                Layout.preferredWidth: ecModeBadgeText.implicitWidth + 16
                                                Text {
                                                    id: ecModeBadgeText
                                                    anchors.centerIn: parent
                                                    text: ecPressModeGesture ? "手势模式" : "常规模式"
                                                    font.pointSize: 8
                                                    color: "white"
                                                    font.bold: true
                                                }
                                            }
                                        }

                                        /* 上: gesture 0 —— 始终显示动作
                                           10-05: 行首「上:」文字标签换成图标(与网页端 EC 卡一致)——
                                           图标落在卡片白底上, 数值装进灰条; 不参与灰色行底。mirror 表示反向。 */
                                        RowLayout {
                                            Layout.fillWidth: true
                                            Layout.preferredHeight: 22
                                            Layout.leftMargin: 6
                                            Layout.rightMargin: 6
                                            spacing: 4
                                            Image {
                                                Layout.alignment: Qt.AlignVCenter
                                                Layout.preferredWidth: 12
                                                Layout.preferredHeight: 12
                                                source: "qrc:/Sidebar/ec-rotate.png"
                                                fillMode: Image.PreserveAspectFit
                                                smooth: true
                                                mirror: true          /* 原图是「下」的方向 */
                                            }
                                            Rectangle {
                                                Layout.fillWidth: true
                                                Layout.preferredHeight: 22
                                                radius: 4
                                                color: "#f5f7f6"
                                                Text {
                                                    anchors.fill: parent
                                                    anchors.leftMargin: 6
                                                    anchors.rightMargin: 6
                                                    verticalAlignment: Text.AlignVCenter
                                                    text: { var _ = keyConfig.ecCwKey; return ecGestureText(0) }
                                                    font.pointSize: 10
                                                    color: "#333"
                                                    elide: Text.ElideRight
                                                }
                                            }
                                        }

                                        /* 10-04: 压上(按压滚动上) —— 仅手势模式(与弹窗 5 行保持一致) */
                                        RowLayout {
                                            Layout.fillWidth: true
                                            Layout.preferredHeight: 22
                                            Layout.leftMargin: 6
                                            Layout.rightMargin: 6
                                            visible: ecPressModeGesture
                                            spacing: 4
                                            Image {
                                                Layout.alignment: Qt.AlignVCenter
                                                Layout.preferredWidth: 12
                                                Layout.preferredHeight: 12
                                                source: "qrc:/Sidebar/ec-press-rotate.png"
                                                fillMode: Image.PreserveAspectFit
                                                smooth: true
                                                mirror: true
                                            }
                                            Rectangle {
                                                Layout.fillWidth: true
                                                Layout.preferredHeight: 22
                                                radius: 4
                                                color: "#f5f7f6"
                                                Text {
                                                    anchors.fill: parent
                                                    anchors.leftMargin: 6
                                                    anchors.rightMargin: 6
                                                    verticalAlignment: Text.AlignVCenter
                                                    text: { var _ = keyConfig.ecCwPressKey; return ecGestureText(3) }
                                                    font.pointSize: 10
                                                    color: "#333"
                                                    elide: Text.ElideRight
                                                }
                                            }
                                        }

                                        /* 按: 常规显示动作(单行); 手势模式显示单击/双击/长按三小卡(双行)
                                           10-05: 「按:」标签换成按压图标(图标落白底, 数值/三格仍带灰底)。 */
                                        /* 常规行 */
                                        RowLayout {
                                            id: ecPressRowNormal
                                            Layout.fillWidth: true
                                            Layout.preferredHeight: 22
                                            Layout.leftMargin: 6
                                            Layout.rightMargin: 6
                                            visible: !ecPressModeGesture
                                            spacing: 4
                                            Image {
                                                Layout.alignment: Qt.AlignVCenter
                                                Layout.preferredWidth: 12
                                                Layout.preferredHeight: 12
                                                source: "qrc:/Sidebar/ec-press.png"
                                                fillMode: Image.PreserveAspectFit
                                                smooth: true
                                            }
                                            Rectangle {
                                                Layout.fillWidth: true
                                                Layout.preferredHeight: 22
                                                radius: 4
                                                color: "#f5f7f6"
                                                Text {
                                                    anchors.fill: parent
                                                    anchors.leftMargin: 6
                                                    anchors.rightMargin: 6
                                                    verticalAlignment: Text.AlignVCenter
                                                    text: { var _ = keyConfig.ecPressKey; return ecGestureText(1) }
                                                    font.pointSize: 10
                                                    color: "#333"
                                                    elide: Text.ElideRight
                                                }
                                            }
                                        }

                                        /* 手势行 —— 三子卡(单击/双击/长按), 每卡双行: 手势名 + 实时动作状态 */
                                        RowLayout {
                                            id: ecPressRowGesture
                                            Layout.fillWidth: true
                                            Layout.preferredHeight: 38
                                            Layout.leftMargin: 6
                                            Layout.rightMargin: 6
                                            visible: ecPressModeGesture
                                            spacing: 4
                                            Image {
                                                Layout.alignment: Qt.AlignVCenter
                                                Layout.preferredWidth: 12
                                                Layout.preferredHeight: 12
                                                source: "qrc:/Sidebar/ec-press.png"
                                                fillMode: Image.PreserveAspectFit
                                                smooth: true
                                            }
                                            Repeater {
                                                model: [
                                                    { label: "单击", g: 0 },
                                                    { label: "双击", g: 1 },
                                                    { label: "长按", g: 2 }
                                                ]
                                                delegate: Rectangle {
                                                    Layout.fillWidth: true
                                                    Layout.fillHeight: true
                                                    radius: 4
                                                    color: "#f5f7f6"
                                                    border.color: "transparent"
                                                    border.width: 0
                                                    ColumnLayout {
                                                        anchors.fill: parent
                                                        anchors.margins: 1
                                                        spacing: 0
                                                        Text {
                                                            Layout.alignment: Qt.AlignHCenter
                                                            text: modelData.label
                                                            font.pointSize: 7
                                                            color: "#999"
                                                        }
                                                        Text {
                                                            Layout.alignment: Qt.AlignHCenter
                                                            text: { var _ = keyConfig.ecPressKey; return ecPressGestureStatusText(modelData.g) }
                                                            font.pointSize: 8
                                                            color: "#333"
                                                            elide: Text.ElideRight
                                                            Layout.maximumWidth: parent.width - 2
                                                        }
                                                    }
                                                }
                                            }
                                        }

                                        /* 12-23: 主卡下行组顺序与弹窗一致：按压滚动下在前、常规滚动下在后（动作内容不变） */
                                        /* 10-04: 压下(按压滚动下) —— 仅手势模式 */
                                        RowLayout {
                                            Layout.fillWidth: true
                                            Layout.preferredHeight: 22
                                            Layout.leftMargin: 6
                                            Layout.rightMargin: 6
                                            visible: ecPressModeGesture
                                            spacing: 4
                                            Image {
                                                Layout.alignment: Qt.AlignVCenter
                                                Layout.preferredWidth: 12
                                                Layout.preferredHeight: 12
                                                source: "qrc:/Sidebar/ec-press-rotate.png"
                                                fillMode: Image.PreserveAspectFit
                                                smooth: true
                                            }
                                            Rectangle {
                                                Layout.fillWidth: true
                                                Layout.preferredHeight: 22
                                                radius: 4
                                                color: "#f5f7f6"
                                                Text {
                                                    anchors.fill: parent
                                                    anchors.leftMargin: 6
                                                    anchors.rightMargin: 6
                                                    verticalAlignment: Text.AlignVCenter
                                                    text: { var _ = keyConfig.ecCcwPressKey; return ecGestureText(4) }
                                                    font.pointSize: 10
                                                    color: "#333"
                                                    elide: Text.ElideRight
                                                }
                                            }
                                        }

                                        /* 下: gesture 2 —— 始终显示动作 */
                                        RowLayout {
                                            Layout.fillWidth: true
                                            Layout.preferredHeight: 22
                                            Layout.leftMargin: 6
                                            Layout.rightMargin: 6
                                            spacing: 4
                                            Image {
                                                Layout.alignment: Qt.AlignVCenter
                                                Layout.preferredWidth: 12
                                                Layout.preferredHeight: 12
                                                source: "qrc:/Sidebar/ec-rotate.png"
                                                fillMode: Image.PreserveAspectFit
                                                smooth: true
                                            }
                                            Rectangle {
                                                Layout.fillWidth: true
                                                Layout.preferredHeight: 22
                                                radius: 4
                                                color: "#f5f7f6"
                                                Text {
                                                    anchors.fill: parent
                                                    anchors.leftMargin: 6
                                                    anchors.rightMargin: 6
                                                    verticalAlignment: Text.AlignVCenter
                                                    text: { var _ = keyConfig.ecCcwKey; return ecGestureText(2) }
                                                    font.pointSize: 10
                                                    color: "#333"
                                                    elide: Text.ElideRight
                                                }
                                            }
                                        }
                                    }

                                    MouseArea {
                                        anchors.fill: parent
                                        hoverEnabled: true
                                        onPressed: {
                                            parent.wasDragged = false
                                            parent.pressCardX = parent.x
                                            parent.pressCardY = parent.y
                                            var _g = mapToGlobal(Qt.point(mouseX, mouseY))
                                            parent.pressGlobalX = _g.x
                                            parent.pressGlobalY = _g.y
                                        }
                                        onPositionChanged: {
                                            if (!pressed) return   /* 09-07 修: 悬停移动不拖动, 仅按住才累加偏移 */
                                            var _g = mapToGlobal(Qt.point(mouseX, mouseY))
                                            var dx = _g.x - parent.pressGlobalX
                                            var dy = _g.y - parent.pressGlobalY
                                            if (Math.abs(dx) > 2 || Math.abs(dy) > 2) {
                                                parent.wasDragged = true
                                                parent.dragOffsetX = Math.max(-parent.defX, Math.min(keyConfigArea.width - parent.width - parent.defX, parent.pressCardX + dx - parent.defX))
                                                parent.dragOffsetY = Math.max(-parent.defY, Math.min(keyConfigArea.height - parent.height - parent.defY, parent.pressCardY + dy - parent.defY))
                                            }
                                        }
                                        cursorShape: pressed ? Qt.ClosedHandCursor : Qt.PointingHandCursor
                                        onClicked: { if (!parent.wasDragged) keyConfigArea.showKeySettings(ecInfoCard.cardIndex) }   /* 09-06 修: 非 delegate 卡片裸 cardIndex 不可见(仅组件根属性可见), 需 id 前缀 */
                                        onEntered: { parent.hovered = true; keyConfigArea.hoveredCardIndex = parent.cardIndex }
                                        onExited: { parent.hovered = false; if (keyConfigArea.hoveredCardIndex === parent.cardIndex) keyConfigArea.hoveredCardIndex = -1 }
                                    }
                                }

                            /* 红线连接层：把可拖动卡片中心与对应设备按键中心用红色虚线连接 */
                            Canvas {
                                id: lineCanvas
                                anchors.fill: parent
                                z: 100
                                enabled: false   /* 只绘制, 不拦截鼠标 */
                                Component.onCompleted: requestPaint()
                                Connections {
                                    target: keySettingsPopup
                                    function onSelectedKeyIndexChanged() { lineCanvas.requestPaint() }
                                }

                                onPaint: {
                                    var ctx = getContext("2d")
                                    ctx.reset()
                                    /* ★ 10-05: 虚线样式对齐网页端(web_config `03-cards.css` 的
                                     * `svg.connectors path { stroke-width:1.5; stroke-dasharray:3 4 }`,
                                     * 且未设 stroke-linecap ⇒ 默认 butt; 常态色=`--conn` #b3b9bf,
                                     * hover=`path.hot` ⇒ accent 色且加粗到 2)。
                                     * 原为 lineWidth 2 / dash[6,4] / lineCap "round" —— 圆头+长间隔
                                     * 与网页端观感差得较远(用户反馈"跟网页端不一样")。
                                     * lineWidth 因 hover 要变，放到循环内按需设置。 */
                                    ctx.setLineDash([3, 4])
                                    ctx.lineCap = "butt"
                                    for (var i = 0; i < keyConfigArea.children.length; ++i) {
                                        var item = keyConfigArea.children[i]
                                        if (!item.objectName || item.objectName.indexOf("card") !== 0 || !item.visible)
                                            continue

                                        var ki = item.cardIndex
                                        var to = keyConfigArea.hotspotCenter(ki)
                                        if (!to) continue

                                        /* hover 的卡片、或鼠标停在设备图对应物理按键上 → 虚线变绿且加粗, 其余浅灰(对齐网页端 path.hot / --conn) */
                                        var isHover = item.hovered || keyConfigArea.hoveredKeyIndex === ki || (ki === keySettingsPopup.selectedKeyIndex)
                                        ctx.lineWidth = isHover ? 2 : 1.5
                                        ctx.strokeStyle = isHover ? "#07c160" : "#b3b9bf"

                                        /* 线从卡片侧边中点出发：
                                         * 如果按键在卡片右侧，用卡片左边缘；否则用右边缘。
                                         * 这样线不会横穿卡片文字。 */
                                        var itemCenterX = item.x + item.width / 2
                                        var fromSideX = (to.x > itemCenterX) ? item.width : 0
                                        var from = item.mapToItem(keyConfigArea, fromSideX, item.height / 2)

                                        /* 三次贝塞尔曲线：红线从卡片侧边水平出发，
                                         * 到设备按键处水平进入，形成参考图里那种平滑 S 形弧线。
                                         * CP1 在卡片侧边水平外扩，CP2 在按键端水平外扩。 */
                                        var dx = to.x - from.x
                                        var horizontalGap = Math.abs(dx)
                                        if (horizontalGap < 1) horizontalGap = 1

                                        var dir = (to.x > from.x) ? 1 : -1
                                        var cpOffset = Math.min(horizontalGap * 0.5, 100)

                                        var cp1x = from.x + dir * cpOffset
                                        var cp1y = from.y
                                        var cp2x = to.x - dir * cpOffset
                                        var cp2y = to.y

                                        ctx.beginPath()
                                        ctx.moveTo(from.x, from.y)
                                        ctx.bezierCurveTo(cp1x, cp1y, cp2x, cp2y, to.x, to.y)
                                        ctx.stroke()
                                        /* 12-25: 虚线相位可能让靠近绿框的一小段正好落在空隙里
                                         * (出现 C3 那种线头离绿框 5~6px 的情况)。在两端各补一小段
                                         * 实线短头，长度与虚线 dash 一致，保证线头始终贴住卡片和绿框。 */
                                        ctx.setLineDash([])
                                        ctx.beginPath()
                                        ctx.moveTo(to.x, to.y)
                                        ctx.lineTo(to.x - dir * 3, to.y)
                                        ctx.moveTo(from.x, from.y)
                                        ctx.lineTo(from.x + dir * 3, from.y)
                                        ctx.stroke()
                                        ctx.setLineDash([3, 4])
                                        /* 10-05: 原此处本会在设备端画一个半径 3 的实心圆点,
                                         * 按用户要求去掉(网页端也没有端点标记)。 */
                                    }
                                }
                            }
                            /* 12-19 卡片位置统一复位（对齐网页端右上角按钮）：
                             * 只要有卡片被用户拖动过（wasDragged）才显示；点一下把所有卡片
                             * 恢复到默认位置并重绘连线。 */
                            Rectangle {
                                id: cardPosResetBtn
                                anchors.top: parent.top
                                anchors.topMargin: 6
                                anchors.right: parent.right
                                anchors.rightMargin: 20
                                z: 120
                                visible: keyConfigArea.hasRead && keyConfigArea.anyCardMoved
                                width: cardResetRow.implicitWidth + 24
                                height: 28
                                radius: 14
                                color: cardResetHover.hovered ? "#e6f5ec" : "#ffffff"
                                border.color: cardResetHover.hovered ? "#07c160" : "#e0e0e0"
                                border.width: 1
                                Row {
                                    id: cardResetRow
                                    anchors.centerIn: parent
                                    spacing: 5
                                    Text {
                                        text: "↺"
                                        font.pointSize: 10
                                        color: cardResetHover.hovered ? "#07c160" : "#999"
                                    }
                                    Text {
                                        text: "恢复卡片位置"
                                        font.pointSize: 9
                                        color: cardResetHover.hovered ? "#07c160" : "#666"
                                    }
                                }
                                MouseArea {
                                    id: cardResetHover
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    cursorShape: Qt.PointingHandCursor
                                    onClicked: keyConfigArea.resetCardPositions()
                                    onEntered: btFlagTip.show(cardPosResetBtn, "把所有卡片恢复到默认位置")
                                    onExited: btFlagTip.hide()
                                }
                            }

                            Popup {
                                id: keySettingsPopup
                                parent: Overlay.overlay

                                property int selectedKeyIndex: -1
                                property int cGestureState: 0   /* 09-07: C 键当前编辑手势 0=单击 1=双击 2=长按 */
                                property int cKeyModeIndex: 0    /* 09-07: C 键模式 0=常规 1=手势 (镜像模式下拉) */
                                /* 09-07: L1/L2/L3(3/5/6)模式 + 当前编辑手势 —— 语义同 C 键 */
                                property int lModeIndex: 0       /* L 键模式 0=常规(直通) 1=手势 */
                                property int lGestureState: 0    /* L 键当前编辑手势 0=单击 1=双击 2=长按 */
                                property real pHue: 0
                                property real pSat: 1
                                property real pVal: 1
                                property color svBaseColor: Qt.hsva(pHue / 360, 1, 1, 1)

                                /* 安全取当前选中键配置对象：未读取/列表为空/尚未同步时返回 null，
                                 * 避免绑定访问 undefined.rgb_enabled 报 TypeError。 */
                                function selectedKeyObj() {
                                    var arr = keyConfig.keyConfigs
                                    var ki = selectedKeyIndex
                                    if (!arr || ki < 0 || ki >= arr.length) return null
                                    var o = arr[ki]
                                    return (o && typeof o === "object") ? o : null
                                }
                                /* 12-28: 弹窗当前编辑的按键对应触摸板卡片索引 0=C1..2=C3,3=L1,4=L2,5=L3,6=EC */
                                function tpCardIndex() {
                                    var ki = selectedKeyIndex
                                    if (ki >= 0 && ki <= 2) return ki
                                    if (ki === 3) return 3
                                    if (ki === 5) return 4
                                    if (ki === 6) return 5
                                    return 6
                                }

                                x: Math.max(12, Math.min(parent.width - width - 12, (parent.width - width) / 2))
                                y: Math.max(40, Math.min(parent.height - height - 12, (parent.height - height) / 2))
                                width: 320
                                height: Math.min(keySettingsColumn.implicitHeight + padding * 2, parent.height - 80)
                                padding: 14
                                modal: true
                                focus: true
                                closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
                                background: Rectangle { radius: 12; color: "white"; border.color: "#e8e8e8"; border.width: 1 }
                                Overlay.modal: Rectangle { color: "#80000000"; radius: 12 }
                                onClosed: {
                                    var ci = keyConfig.captureIndex
                                    var ki = selectedKeyIndex
                                    if (ci === ki) {
                                        keyConfig.cancelCapture()
                                    } else if (ki >= 0 && ki < 3 && ci >= 10 + ki * 3 && ci <= 10 + ki * 3 + 2) {
                                        keyConfig.cancelCapture()   /* 09-07: C 键手势捕获 */
                                    } else if ((ki === 3 || ki === 5 || ki === 6)) {
                                        var li = (ki === 3) ? 0 : (ki === 5) ? 1 : 2
                                        if (ci >= 19 + li * 3 && ci <= 19 + li * 3 + 2)
                                            keyConfig.cancelCapture()   /* 09-07: L 键手势捕获 */
                                    }
                                    if (selectedKeyIndex >= 0 && selectedKeyIndex < 3) keyConfig.clearKeyRgb(selectedKeyIndex)
                                    airModeTip.hide()
                                    selectedKeyIndex = -1
                                }

                                /* 12-21: 当前弹窗正在编辑的动作是否为空中鼠标 —— 决定「空中鼠标触发方式」设置区显示。
                                 * 手势模式下只看【当前选中的单击/双击/长按】动作；该手势是键盘组合/多媒体等
                                 * 其他动作时隐藏，避免把同一键上别的空中鼠标手势配置误带出来。 */
                                function anyAirMouseActive() {
                                    var _ = refreshKeyTick
                                    var ki = selectedKeyIndex
                                    if (ki < 0) return false
                                    if (ki < 3) {
                                        if (cKeyIsRegular(ki)) return cKeyField(ki, 0, "action") === "airmouse"
                                        return cKeyField(ki, cGestureState, "action") === "airmouse"
                                    }
                                    var which = lWhichNow()
                                    if (which < 0) return false
                                    if (lKeyIsRegular(which)) {
                                        var m = lKeyMap(which)
                                        return !!m && m.action === "airmouse"
                                    }
                                    return lGestureField(which, lGestureState, "action") === "airmouse"
                                }
                                /* 12-23: 手势模式当前编辑的是「长按」且长按动作=空中鼠标 → 触发方式固定为按住
                                   (长按到 800ms 激活=按下，松开关闭)，对齐网页端 airMouseHTML(fixedHold) */
                                function airMouseFixedHold() {
                                    var _ = refreshKeyTick
                                    var ki = selectedKeyIndex
                                    if (ki < 0) return false
                                    if (ki < 3) {
                                        if (cKeyIsRegular(ki)) return false
                                        if (cGestureState !== 2) return false
                                        return cKeyField(ki, 2, "action") === "airmouse"
                                    }
                                    var which = lWhichNow()
                                    if (which < 0) return false
                                    if (lKeyIsRegular(which)) return false
                                    if (lGestureState !== 2) return false
                                    return lGestureField(which, 2, "action") === "airmouse"
                                }
                                /* 12-28 对齐网页端 touchpad: tpUsedInTarget / tpCustomSelected
                                 * 触摸板参数：当前模式相关键块里任一动作是 touchpad 就显示（手势模式看全部 3 个手势）。
                                 * 自定义轨迹录制区：仅当前正在编辑的键块明确是「触摸板 + 自定义轨迹(6)」时显示。 */
                                function anyTouchpadActive() {
                                    var _ = refreshKeyTick
                                    var ki = selectedKeyIndex
                                    if (ki < 0) return false
                                    if (ki < 3) {
                                        if (cKeyIsRegular(ki))
                                            return cKeyField(ki, 0, "action") === "touchpad"
                                        return cKeyField(ki, 0, "action") === "touchpad"
                                            || cKeyField(ki, 1, "action") === "touchpad"
                                            || cKeyField(ki, 2, "action") === "touchpad"
                                    }
                                    var which = lWhichNow()
                                    if (which < 0) return false
                                    if (lKeyIsRegular(which)) {
                                        var m = lKeyMap(which)
                                        return !!m && m.action === "touchpad"
                                    }
                                    return lGestureField(which, 0, "action") === "touchpad"
                                        || lGestureField(which, 1, "action") === "touchpad"
                                        || lGestureField(which, 2, "action") === "touchpad"
                                }
                                function tpParamsVisible() {
                                    return keyConfig.hidMode === 1 && anyTouchpadActive()
                                }
                                function tpCustomSelected() {
                                    var _ = refreshKeyTick
                                    var ki = selectedKeyIndex
                                    if (ki < 0) return false
                                    if (ki < 3) {
                                        var g = cKeyIsRegular(ki) ? 0 : cGestureState
                                        return cKeyField(ki, g, "action") === "touchpad"
                                            && (cKeyField(ki, g, "keycode") || 0) === 6
                                    }
                                    var which = lWhichNow()
                                    if (which < 0) return false
                                    if (lKeyIsRegular(which)) {
                                        var m = lKeyMap(which)
                                        return !!m && m.action === "touchpad" && (m.keycode || 0) === 6
                                    }
                                    return lGestureField(which, lGestureState, "action") === "touchpad"
                                        && (lGestureField(which, lGestureState, "keycode") || 0) === 6
                                }
                                function tpCustomSlots() {
                                    if (!tpCustomSelected()) return []
                                    var idx = tpCardIndex()
                                    if (idx < 0 || idx >= 7) return []
                                    return [{ slot: idx, title: "自定义轨迹（按住鼠标绘制）" }]
                                }
                                function tpCardLabel() {
                                    var labels = ["C1", "C2", "C3", "L1", "L2", "L3", "EC"]
                                    var idx = tpCardIndex()
                                    return (idx >= 0 && idx < labels.length) ? labels[idx] : ""
                                }
                                /* 09-07: C 键三手势 —— 打开弹窗/切换手势后把三个下拉同步到当前值 */
                                function syncCKeyCombo() {
                                    var ki = selectedKeyIndex
                                    var g = cGestureState
                                    if (ki < 0 || ki >= 3) return
                                    var av = cKeyActionValue(ki, g)
                                    /* 大类: 鼠标族(含空中鼠标)归"鼠标" */
                                    var cat = (av === "wheel_up" || av === "wheel_down" ||
                                               av === "mouse_left" || av === "mouse_right" ||
                                               av === "mouse_middle" || av === "airmouse") ? "mouse" : av
                                    var tm = cTypeCombo.model
                                    for (var i = 0; i < tm.length; i++) { if (tm[i].v === cat) { cTypeCombo.currentIndex = i; break } }
                                    var mm = cTriggerCombo.model
                                    for (var j = 0; j < mm.length; j++) { if (mm[j].v === av) { cTriggerCombo.currentIndex = j; break } }
                                    var kk = cKeyKeycode(ki, g)
                                    var km = cMmCombo.model
                                    for (var k = 0; k < km.length; k++) { if (km[k].v === kk) { cMmCombo.currentIndex = k; break } }
                                    var tpm = cTpCombo.model
                                    for (var t = 0; t < tpm.length; t++) { if (tpm[t].v === kk) { cTpCombo.currentIndex = t; break } }
                                }
                                /* 09-07: C 键模式下拉与数据同步 —— 模式已随配置【显式落盘】
                                 * (读 c_mode / setKeyMode), 此处仅把下拉镜像到真实模式;
                                 * 打开弹窗/手势编辑/捕获完成都会调用, 保证下拉不漂移。 */
                                function syncCKeyMode() {
                                    var ki = selectedKeyIndex
                                    if (ki < 0 || ki >= 3) return
                                    if (!cModeCombo) return
                                    var regular = cKeyIsRegular(ki)
                                    cKeyModeIndex = regular ? 0 : 1
                                    cModeCombo.currentIndex = cKeyModeIndex
                                    /* 数据回归常规模式时, 若正编辑双击/长按则回落到单击(其卡片已锁定) */
                                    if (regular && cGestureState !== 0) {
                                        cGestureState = 0
                                        syncCKeyCombo()
                                    }
                                }
                                /* ============ 09-07: L1/L2/L3(3/5/6) 模式+三手势 状态函数 ============ */
                                /* 卡片索引 -> which(0=L2 1=L3 2=L1), 供 setLKey* 使用 */
                                function lWhichNow() {
                                    var ki = selectedKeyIndex
                                    if (ki === 3) return 2   /* L1 */
                                    if (ki === 5) return 0   /* L2 */
                                    if (ki === 6) return 1   /* L3 */
                                    return -1
                                }
                                /* 卡片索引 -> L 键序号 li(0=L1 1=L2 2=L3), 捕获索引 = 19+li*3+g */
                                function lLiNow() {
                                    var ki = selectedKeyIndex
                                    if (ki === 3) return 0
                                    if (ki === 5) return 1
                                    if (ki === 6) return 2
                                    return -1
                                }
                                /* L 模式下拉与数据同步 —— 模式已随配置【显式落盘】(l_mode /
                                 * setLKeyMode), 此处仅把下拉镜像到真实模式; 打开弹窗/模式切换/
                                 * 捕获完成都会调用。 */
                                function syncLModeUi() {
                                    var which = lWhichNow()
                                    if (which < 0) return
                                    if (!lModeCombo) return
                                    var regular = lKeyIsRegular(which)
                                    lModeIndex = regular ? 0 : 1
                                    lModeCombo.currentIndex = lModeIndex
                                    if (regular && lGestureState !== 0) {
                                        lGestureState = 0
                                        syncLGCombo()
                                    }
                                }
                                /* L 手势配置行下拉同步到当前手势(lGestureState)的实际配置 */
                                function syncLGCombo() {
                                    var which = lWhichNow()
                                    var g = lGestureState
                                    if (which < 0 || g < 0 || g > 2) return
                                    if (!lGTypeCombo) return
                                    var av = lKeyGestureActionValue(which, g)
                                    var cat = (av === "mouse_left" || av === "mouse_right" ||
                                               av === "mouse_middle" || av === "wheel_up" ||
                                               av === "wheel_down") ? "mouse" : av
                                    lGTypeCombo.model = actionTypeModelWithTouchpad((which === 2) ? lGTypeCombo.lgTypeL1
                                                                                                   : lGTypeCombo.lgTypePlain)
                                    var tm = lGTypeCombo.model
                                    for (var i = 0; i < tm.length; i++) {
                                        if (tm[i].v === cat) { lGTypeCombo.currentIndex = i; break }
                                    }
                                    var mm = lGTriggerCombo.model
                                    for (var j = 0; j < mm.length; j++) {
                                        if (mm[j].v === av) { lGTriggerCombo.currentIndex = j; break }
                                    }
                                    var mk = lGestureField(which, g, "keycode") || 0
                                    var mmm = lGMmCombo.model
                                    for (var k = 0; k < mmm.length; k++) {
                                        if (mmm[k].v === mk) { lGMmCombo.currentIndex = k; break }
                                    }
                                    var tpm = lGTpCombo.model
                                    for (var t = 0; t < tpm.length; t++) {
                                        if (tpm[t].v === mk) { lGTpCombo.currentIndex = t; break }
                                    }
                                }
                                function clamp(v, a, b) { return Math.max(a, Math.min(b, v)); }
                                function rgbToHsv(r, g, b) {
                                    r /= 255; g /= 255; b /= 255;
                                    var max = Math.max(r, g, b), min = Math.min(r, g, b), d = max - min;
                                    var h = 0;
                                    if (d !== 0) {
                                        if (max === r) h = ((g - b) / d) % 6;
                                        else if (max === g) h = (b - r) / d + 2;
                                        else h = (r - g) / d + 4;
                                        h *= 60; if (h < 0) h += 360;
                                    }
                                    var s = (max === 0) ? 0 : d / max;
                                    return { h: h, s: s, v: max };
                                }
                                function hsvToRgb(h, s, v) {
                                    var c = v * s;
                                    var x = c * (1 - Math.abs((h / 60) % 2 - 1));
                                    var m = v - c;
                                    var r = 0, g = 0, b = 0;
                                    if (h < 60) { r = c; g = x; }
                                    else if (h < 120) { r = x; g = c; }
                                    else if (h < 180) { g = c; b = x; }
                                    else if (h < 240) { g = x; b = c; }
                                    else if (h < 300) { r = x; b = c; }
                                    else { r = c; b = x; }
                                    return { r: Math.round((r + m) * 255), g: Math.round((g + m) * 255), b: Math.round((b + m) * 255) };
                                }
                                function toHex2(v) { var s = Math.round(v).toString(16); return s.length < 2 ? "0" + s : s; }
                                function hexText() {
                                    var c = hsvToRgb(pHue, pSat, pVal);
                                    return "#" + toHex2(c.r) + toHex2(c.g) + toHex2(c.b);
                                }
                                function syncFromColor() {
                                    if (selectedKeyIndex < 0 || selectedKeyIndex >= keyConfig.keyConfigs.length) return
                                    var sk = keyConfig.keyConfigs[selectedKeyIndex]
                                    if (!sk) return
                                    var col = sk.rgb_color;
                                    var hsv = rgbToHsv((col >> 16) & 0xFF, (col >> 8) & 0xFF, col & 0xFF);
                                    pHue = hsv.h; pSat = hsv.s; pVal = hsv.v;
                                }
                                function applyColor() {
                                    var c = hsvToRgb(pHue, pSat, pVal);
                                    keyConfig.setKeyRgbColor(selectedKeyIndex, c.r, c.g, c.b);
                                    keyConfig.previewKeyRgb(selectedKeyIndex);
                                }
                                function updateSV(rect, mx, my) {
                                    pSat = clamp(mx / rect.width, 0, 1);
                                    pVal = clamp(1 - my / rect.height, 0, 1);
                                    applyColor();
                                }
                                function updateHue(rect, mx) {
                                    pHue = clamp(mx / rect.width * 360, 0, 360);
                                    applyColor();
                                }

                                /* 12-28 对齐网页端：内容变长后弹窗限高可滚动，避免 960x700 窗口下按钮被裁掉 */
                                Flickable {
                                    id: keyFlick
                                    /* 12-28: 内容变长时弹窗限高，可滚轮/拖动滚动；不显示滚动条 */
                                    width: parent.width
                                    height: keySettingsPopup.height - keySettingsPopup.padding * 2
                                    contentWidth: keySettingsPopup.width - keySettingsPopup.leftPadding - keySettingsPopup.rightPadding
                                    contentHeight: keySettingsColumn.implicitHeight
                                    clip: true
                                    boundsBehavior: Flickable.StopAtBounds
                                    ScrollBar.vertical: ScrollBar { policy: ScrollBar.AlwaysOff }

                                    ColumnLayout {
                                        id: keySettingsColumn
                                        width: keyFlick.contentWidth
                                        spacing: 10

                                    RowLayout {
                                        Layout.fillWidth: true
                                        Text {
                                            text: {
                                                if (keySettingsPopup.selectedKeyIndex < 0) return ""
                                                if (keySettingsPopup.selectedKeyIndex === 3) return "KEY L1"
                                                if (keySettingsPopup.selectedKeyIndex === 5) return "KEY L2"
                                                if (keySettingsPopup.selectedKeyIndex === 6) return "KEY L3"
                                                return "KEY C" + (keySettingsPopup.selectedKeyIndex + 1)
                                            }
                                            font.pointSize: 16; font.bold: true; color: "#222"
                                        }
                                        Item { Layout.fillWidth: true }
                                        Rectangle { width: 28; height: 28; radius: 14; color: "#f0f0f0"
                                            Text { anchors.centerIn: parent; text: "×"; font.pointSize: 16; color: "#222" }
                                            MouseArea { anchors.fill: parent; onClicked: keySettingsPopup.close() }
                                        }
                                    }

                                    /* ===================== 09-07: L1/L2/L3 模式 + 三手势 ===================== */
                                    RowLayout {
                                        Layout.fillWidth: true
                                        visible: keySettingsPopup.selectedKeyIndex === 3 ||
                                                 keySettingsPopup.selectedKeyIndex === 5 ||
                                                 keySettingsPopup.selectedKeyIndex === 6
                                        spacing: 8

                                        Text {
                                            text: "模式"
                                            font.pointSize: 11
                                            font.bold: true
                                            color: "#555"
                                            verticalAlignment: Text.AlignVCenter
                                        }

                                        ComboBox {
                                            id: lModeCombo
                                            Layout.preferredWidth: 116
                                            Layout.preferredHeight: 26
                                            focusPolicy: Qt.NoFocus
                                            font.pointSize: 10
                                            model: [
                                                { label: "常规模式", v: 0 },
                                                { label: "手势模式", v: 1 }
                                            ]
                                            textRole: "label"
                                            onActivated: {
                                                var ki = keySettingsPopup.selectedKeyIndex
                                                if (ki !== 3 && ki !== 5 && ki !== 6) return
                                                var which = keySettingsPopup.lWhichNow()
                                                var v = model[currentIndex].v
                                                /* 模式【显式落盘】—— 选什么就是什么, 固件不再看
                                                 * 手势是否设置(常规模式手势配置存而不用)。
                                                 * 切换【不清空】手势内容: 切回手势模式原样恢复。 */
                                                keyConfig.setLKeyMode(which, v)
                                                keySettingsPopup.lModeIndex = v
                                                if (v === 0) {
                                                    /* 常规模式: 取消该键进行中的手势捕获; 编辑回落单击 */
                                                    var li = keySettingsPopup.lLiNow()
                                                    var ci = keyConfig.captureIndex
                                                    if (li >= 0 && ci >= 19 + li * 3 && ci <= 19 + li * 3 + 2)
                                                        keyConfig.cancelCapture()
                                                    keySettingsPopup.lGestureState = 0
                                                }
                                                refreshKeyTick++
                                                keySettingsPopup.syncLModeUi()
                                                keySettingsPopup.syncLGCombo()
                                            }
                                            background: Rectangle {
                                                implicitHeight: 26
                                                radius: 7
                                                color: "white"
                                                border.color: lModeCombo.hovered || lModeCombo.popup.visible ? "#07c160" : "#d0e0d8"
                                                border.width: 1
                                            }
                                            contentItem: Text {
                                                leftPadding: 8; rightPadding: 20
                                                text: lModeCombo.displayText
                                                font: lModeCombo.font
                                                color: "#333"
                                                verticalAlignment: Text.AlignVCenter
                                                elide: Text.ElideRight
                                            }
                                            indicator: Canvas {
                                                x: lModeCombo.width - width - 8
                                                y: lModeCombo.height / 2 - height / 2
                                                width: 9; height: 5
                                                contextType: "2d"
                                                onPaint: {
                                                    var ctx = getContext("2d")
                                                    ctx.reset()
                                                    ctx.moveTo(0, 0); ctx.lineTo(width, 0); ctx.lineTo(width / 2, height)
                                                    ctx.closePath(); ctx.fillStyle = "#07c160"; ctx.fill()
                                                }
                                            }
                                            popup: Popup {
                                                y: lModeCombo.height + 4
                                                width: lModeCombo.width
                                                padding: 3
                                                implicitHeight: 26 * lModeCombo.model.length + 6
                                                background: Rectangle { radius: 8; color: "white"; border.color: "#e0e0e0"; border.width: 1 }
                                                contentItem: ListView {
                                                    clip: true
                                                    implicitHeight: 26 * lModeCombo.model.length
                                                    model: lModeCombo.delegateModel
                                                    currentIndex: lModeCombo.highlightedIndex
                                                    delegate: ItemDelegate {
                                                        width: ListView.view.width
                                                        height: 26
                                                        highlighted: ListView.isCurrentItem
                                                        hoverEnabled: true
                                                        onClicked: lModeCombo.activated(index)
                                                        contentItem: Text {
                                                            text: lModeCombo.model[index].label
                                                            color: parent.highlighted ? "#07c160" : "#333"
                                                            font: lModeCombo.font
                                                            verticalAlignment: Text.AlignVCenter
                                                            elide: Text.ElideRight
                                                            leftPadding: 6
                                                        }
                                                        background: Rectangle {
                                                            color: parent.highlighted ? "#e6f5ec" : (parent.hovered ? "#f4f9f6" : "transparent")
                                                            radius: 6
                                                        }
                                                    }
                                                }
                                            }
                                        }

                                        Text {
                                            Layout.fillWidth: true
                                            horizontalAlignment: Text.AlignRight
                                            verticalAlignment: Text.AlignVCenter
                                            elide: Text.ElideRight
                                            font.pointSize: 9
                                            color: "#999"
                                            text: keySettingsPopup.lModeIndex === 1 ? "可配置单击/双击/长按" : "按下即发/松开即发"
                                        }
                                    }

                                    /* 09-06: 两级选择(与 EC 编码器弹窗同一设计) ——
                                     * 大类(鼠标/键盘组合/多媒体/无动作) + 鼠标类细分触发。
                                     * L1 细分含"空中鼠标", L2/L3 不含。 */
                                    RowLayout {
                                        spacing: 10
                                        Layout.fillWidth: true
                                        visible: (keySettingsPopup.selectedKeyIndex === 3 ||
                                                  keySettingsPopup.selectedKeyIndex === 5 ||
                                                  keySettingsPopup.selectedKeyIndex === 6) &&
                                                 keySettingsPopup.lModeIndex === 0   /* 09-07: 手势模式隐藏主键动作行(手势区编辑) */
                                        Text { text: "动作"; font.pointSize: 12; font.bold: true; color: "#333" }

                                        /* 大类 */
                                        ComboBox {
                                            id: lTypeCombo
                                            Layout.preferredWidth: 112
                                            Layout.preferredHeight: 30
                                            focusPolicy: Qt.NoFocus
                                            font.pointSize: 10
                                            /* 细分选项集: L1 含空中鼠标 */
                                            property var l1TriggerModel: [
                                                { label: "空中鼠标", v: "airmouse" },
                                                { label: "滚轮上",   v: "wheel_up" },
                                                { label: "滚轮下",   v: "wheel_down" },
                                                { label: "左键",     v: "mouse_left" },
                                                { label: "右键",     v: "mouse_right" },
                                                { label: "中键",     v: "mouse_middle" }
                                            ]
                                            property var cTriggerModel: [
                                                { label: "空中鼠标", v: "airmouse" },
                                                { label: "左键",     v: "mouse_left" },
                                                { label: "右键",     v: "mouse_right" },
                                                { label: "中键",     v: "mouse_middle" },
                                                { label: "滚轮上",   v: "wheel_up" },
                                                { label: "滚轮下",   v: "wheel_down" }
                                            ]
                                            model: actionTypeModelWithTouchpad([
                                                { label: "鼠标",     v: "mouse" },
                                                { label: "键盘", v: "keyboard" },
                                                { label: "多媒体",   v: "multimedia" },
                                                { label: "无动作",   v: "none" }
                                            ])
                                            textRole: "label"
                                            onActivated: {
                                                var ki = keySettingsPopup.selectedKeyIndex
                                                if (ki !== 3 && ki !== 5 && ki !== 6) return
                                                var which = (ki === 3) ? 2 : ki - 5
                                                if (model[currentIndex].v === "mouse") {
                                                    /* 保持鼠标族现值, 否则回默认(L1=空中鼠标, L2/L3=左键) */
                                                    var av = lKeyActionValue(which)
                                                    var isM = (av === "wheel_up" || av === "wheel_down" ||
                                                               av === "mouse_left" || av === "mouse_right" ||
                                                               av === "mouse_middle" || av === "airmouse")
                                                    if (!isM) av = (ki === 3) ? "airmouse" : "mouse_left"
                                                    keyConfig.setLKeyAction(which, av)
                                                    syncLKeyCombo()
                                                } else {
                                                    keyConfig.setLKeyAction(which, model[currentIndex].v)
                                                    if (model[currentIndex].v === "touchpad") syncLKeyCombo()
                                                }
                                                refreshKeyTick++
                                            }
                                            background: Rectangle {
                                                implicitWidth: 112; implicitHeight: 30; radius: 8; color: "white"
                                                border.color: lTypeCombo.hovered || lTypeCombo.popup.visible ? "#07c160" : "#d0e0d8"
                                                border.width: 1
                                            }
                                            contentItem: Text {
                                                leftPadding: 8; rightPadding: 22
                                                text: lTypeCombo.displayText; font: lTypeCombo.font
                                                color: "#333"; verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight
                                            }
                                            indicator: Canvas {
                                                x: lTypeCombo.width - width - 9
                                                y: lTypeCombo.height / 2 - height / 2
                                                width: 9; height: 5
                                                contextType: "2d"
                                                onPaint: {
                                                    var ctx = getContext("2d")
                                                    ctx.reset()
                                                    ctx.moveTo(0, 0); ctx.lineTo(width, 0); ctx.lineTo(width / 2, height)
                                                    ctx.closePath(); ctx.fillStyle = "#07c160"; ctx.fill()
                                                }
                                            }
                                            popup: Popup {
                                                y: lTypeCombo.height + 4
                                                width: lTypeCombo.width
                                                padding: 3
                                                implicitHeight: 30 * lTypeCombo.model.length + 6
                                                background: Rectangle { radius: 8; color: "white"; border.color: "#e0e0e0"; border.width: 1 }
                                                contentItem: ListView {
                                                    clip: true
                                                    implicitHeight: 30 * lTypeCombo.model.length
                                                    model: lTypeCombo.delegateModel
                                                    currentIndex: lTypeCombo.highlightedIndex
                                                    delegate: ItemDelegate {
                                                        width: ListView.view.width
                                                        height: 30
                                                        highlighted: ListView.isCurrentItem
                                                        hoverEnabled: true
                                                        onClicked: lTypeCombo.activated(index)
                                                        contentItem: Text {
                                                            text: lTypeCombo.model[index].label
                                                            color: parent.highlighted ? "#07c160" : "#333"
                                                            font: lTypeCombo.font
                                                            verticalAlignment: Text.AlignVCenter
                                                            elide: Text.ElideRight
                                                            leftPadding: 6
                                                        }
                                                        background: Rectangle {
                                                            color: parent.highlighted ? "#e6f5ec" : (parent.hovered ? "#f4f9f6" : "transparent")
                                                            radius: 6
                                                        }
                                                    }
                                                }
                                            }
                                        }

                                        /* 鼠标类细分触发(仅大类=鼠标时显示) */
                                        ComboBox {
                                            id: lTriggerCombo
                                            Layout.preferredWidth: 112
                                            /* 12-23: 填满动作行剩余宽度，右缘与模式行/完成按钮对齐 */
                                            Layout.fillWidth: true
                                            Layout.preferredHeight: 30
                                            focusPolicy: Qt.NoFocus
                                            font.pointSize: 10
                                            model: lTypeCombo.cTriggerModel   /* 09-07 修: 初始 model 防 popup 读 undefined.length 崩溃 */
                                            visible: lTypeCombo.currentIndex === 0
                                            textRole: "label"
                                            onActivated: {
                                                var ki = keySettingsPopup.selectedKeyIndex
                                                if (ki !== 3 && ki !== 5 && ki !== 6) return
                                                var which = (ki === 3) ? 2 : ki - 5
                                                keyConfig.setLKeyAction(which, model[currentIndex].v)
                                                refreshKeyTick++
                                            }
                                            background: Rectangle {
                                                implicitWidth: 112; implicitHeight: 30; radius: 8; color: "white"
                                                border.color: lTriggerCombo.hovered || lTriggerCombo.popup.visible ? "#07c160" : "#d0e0d8"
                                                border.width: 1
                                            }
                                            contentItem: Text {
                                                leftPadding: 8; rightPadding: 22
                                                text: lTriggerCombo.displayText; font: lTriggerCombo.font
                                                color: "#333"; verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight
                                            }
                                            indicator: Canvas {
                                                x: lTriggerCombo.width - width - 9
                                                y: lTriggerCombo.height / 2 - height / 2
                                                width: 9; height: 5
                                                contextType: "2d"
                                                onPaint: {
                                                    var ctx = getContext("2d")
                                                    ctx.reset()
                                                    ctx.moveTo(0, 0); ctx.lineTo(width, 0); ctx.lineTo(width / 2, height)
                                                    ctx.closePath(); ctx.fillStyle = "#07c160"; ctx.fill()
                                                }
                                            }
                                            popup: Popup {
                                                y: lTriggerCombo.height + 4
                                                width: lTriggerCombo.width
                                                padding: 3
                                                implicitHeight: 30 * lTriggerCombo.model.length + 6
                                                background: Rectangle { radius: 8; color: "white"; border.color: "#e0e0e0"; border.width: 1 }
                                                contentItem: ListView {
                                                    clip: true
                                                    implicitHeight: 30 * lTriggerCombo.model.length
                                                    model: lTriggerCombo.delegateModel
                                                    currentIndex: lTriggerCombo.highlightedIndex
                                                    delegate: ItemDelegate {
                                                        width: ListView.view.width
                                                        height: 30
                                                        highlighted: ListView.isCurrentItem
                                                        hoverEnabled: true
                                                        onClicked: lTriggerCombo.activated(index)
                                                        contentItem: Text {
                                                            text: lTriggerCombo.model[index].label
                                                            color: parent.highlighted ? "#07c160" : "#333"
                                                            font: lTriggerCombo.font
                                                            verticalAlignment: Text.AlignVCenter
                                                            elide: Text.ElideRight
                                                            leftPadding: 6
                                                        }
                                                        background: Rectangle {
                                                            color: parent.highlighted ? "#e6f5ec" : (parent.hovered ? "#f4f9f6" : "transparent")
                                                            radius: 6
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                        /* 触摸板手势细分(仅触摸板模式且大类=触摸板手势时显示) */
                                        ComboBox {
                                            id: lTpCombo
                                            Layout.preferredWidth: 112
                                            Layout.fillWidth: true
                                            Layout.preferredHeight: 30
                                            focusPolicy: Qt.NoFocus
                                            font.pointSize: 10
                                            model: root.tpGestureModel
                                            textRole: "label"
                                            visible: lTypeCombo.currentIndex === 4
                                            onActivated: {
                                                var ki = keySettingsPopup.selectedKeyIndex
                                                if (ki !== 3 && ki !== 5 && ki !== 6) return
                                                keyConfig.setLKeyTouchpad((ki === 3) ? 2 : ki - 5, model[currentIndex].v)
                                                refreshKeyTick++
                                            }
                                            background: Rectangle {
                                                implicitWidth: 112; implicitHeight: 30; radius: 8; color: "white"
                                                border.color: lTpCombo.hovered || lTpCombo.popup.visible ? "#07c160" : "#d0e0d8"
                                                border.width: 1
                                            }
                                            contentItem: Text {
                                                leftPadding: 8; rightPadding: 22
                                                text: lTpCombo.displayText; font: lTpCombo.font
                                                color: "#333"; verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight
                                            }
                                            indicator: Canvas {
                                                x: lTpCombo.width - width - 9
                                                y: lTpCombo.height / 2 - height / 2
                                                width: 9; height: 5
                                                contextType: "2d"
                                                onPaint: {
                                                    var ctx = getContext("2d"); ctx.reset()
                                                    ctx.moveTo(0, 0); ctx.lineTo(width, 0); ctx.lineTo(width / 2, height)
                                                    ctx.closePath(); ctx.fillStyle = "#07c160"; ctx.fill()
                                                }
                                            }
                                            popup: Popup {
                                                y: lTpCombo.height + 4
                                                width: lTpCombo.width
                                                padding: 3
                                                implicitHeight: 30 * lTpCombo.model.length + 6
                                                background: Rectangle { radius: 8; color: "white"; border.color: "#e0e0e0"; border.width: 1 }
                                                contentItem: ListView {
                                                    clip: true
                                                    implicitHeight: 30 * lTpCombo.model.length
                                                    model: lTpCombo.delegateModel
                                                    currentIndex: lTpCombo.highlightedIndex
                                                    delegate: ItemDelegate {
                                                        width: ListView.view.width; height: 30
                                                        highlighted: ListView.isCurrentItem; hoverEnabled: true
                                                        onClicked: lTpCombo.activated(index)
                                                        contentItem: Text {
                                                            text: lTpCombo.model[index].label
                                                            color: parent.highlighted ? "#07c160" : "#333"
                                                            font: lTpCombo.font; verticalAlignment: Text.AlignVCenter
                                                            elide: Text.ElideRight; leftPadding: 6
                                                        }
                                                        background: Rectangle {
                                                            color: parent.highlighted ? "#e6f5ec" : (parent.hovered ? "#f4f9f6" : "transparent")
                                                            radius: 6
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                        /* 09-06: 键盘组合 —— 行内快捷键框(点击开始/取消捕获, 与 EC 行同款) */
                                        Rectangle {
                                            id: lKbBox
                                            Layout.preferredWidth: 112
                                            /* 12-23: 填满动作行剩余宽度（同上） */
                                            Layout.fillWidth: true
                                            Layout.preferredHeight: 30
                                            visible: lTypeCombo.currentIndex === 1
                                            radius: 8
                                            color: keyConfig.captureIndex === keySettingsPopup.selectedKeyIndex ? "#e6f5ec" : "white"
                                            border.color: keyConfig.captureIndex === keySettingsPopup.selectedKeyIndex ? "#07c160" : "#d0e0d8"
                                            border.width: 1

                                            Text {
                                                anchors.centerIn: parent
                                                width: parent.width - 12
                                                text: {
                                                    var _ = refreshKeyTick
                                                    if (keyConfig.captureIndex === keySettingsPopup.selectedKeyIndex) return "捕获中…"
                                                    var m = lKeyMap(keySettingsPopup.selectedKeyIndex === 3 ? 2 : keySettingsPopup.selectedKeyIndex - 5)
                                                    if (m.action !== "keyboard") return "未设置"
                                                    var t = formatShortcut(m.modifier, m.keycode)
                                                    return t.length > 0 ? t : "未设置"
                                                }
                                                font.pointSize: 10
                                                color: keyConfig.captureIndex === keySettingsPopup.selectedKeyIndex ? "#07c160" : "#333"
                                                horizontalAlignment: Text.AlignHCenter
                                                elide: Text.ElideRight
                                            }
                                            MouseArea {
                                                anchors.fill: parent
                                                onClicked: {
                                                    if (keyConfig.captureIndex === keySettingsPopup.selectedKeyIndex) keyConfig.cancelCapture()
                                                    else keyConfig.startCapture(keySettingsPopup.selectedKeyIndex)
                                                }
                                            }
                                        }

                                        /* 09-06: 多媒体 —— 细分下拉选择具体多媒体键码 */
                                        ComboBox {
                                            id: lMmCombo
                                            Layout.preferredWidth: 112
                                            /* 12-23: 填满动作行剩余宽度（同上） */
                                            Layout.fillWidth: true
                                            Layout.preferredHeight: 30
                                            focusPolicy: Qt.NoFocus
                                            font.pointSize: 10
                                            visible: lTypeCombo.currentIndex === 2
                                            model: ecSettingsPopup.mmModel
                                            textRole: "label"
                                            onActivated: {
                                                var ki = keySettingsPopup.selectedKeyIndex
                                                if (ki !== 3 && ki !== 5 && ki !== 6) return
                                                keyConfig.setLKeyMultimedia((ki === 3) ? 2 : ki - 5, model[currentIndex].v)
                                                refreshKeyTick++
                                            }
                                            background: Rectangle {
                                                implicitWidth: 112; implicitHeight: 30; radius: 8; color: "white"
                                                border.color: lMmCombo.hovered || lMmCombo.popup.visible ? "#07c160" : "#d0e0d8"
                                                border.width: 1
                                            }
                                            contentItem: Text {
                                                leftPadding: 8; rightPadding: 22
                                                text: lMmCombo.displayText; font: lMmCombo.font
                                                color: "#333"; verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight
                                            }
                                                indicator: Canvas {
                                                    x: lMmCombo.width - width - 9
                                                    y: lMmCombo.height / 2 - height / 2
                                                    width: 9; height: 5
                                                    contextType: "2d"
                                                    onPaint: {
                                                        var ctx = getContext("2d")
                                                        ctx.reset()
                                                        ctx.moveTo(0, 0); ctx.lineTo(width, 0); ctx.lineTo(width / 2, height)
                                                        ctx.closePath(); ctx.fillStyle = "#07c160"; ctx.fill()
                                                    }
                                                }
                                                popup: Popup {
                                                    y: lMmCombo.height + 4
                                                    width: lMmCombo.width
                                                    padding: 3
                                                    implicitHeight: 30 * lMmCombo.model.length + 6
                                                    background: Rectangle { radius: 8; color: "white"; border.color: "#e0e0e0"; border.width: 1 }
                                                    contentItem: ListView {
                                                        clip: true
                                                        implicitHeight: 30 * lMmCombo.model.length
                                                        model: lMmCombo.delegateModel
                                                        currentIndex: lMmCombo.highlightedIndex
                                                        delegate: ItemDelegate {
                                                            width: ListView.view.width
                                                            height: 30
                                                            highlighted: ListView.isCurrentItem
                                                            hoverEnabled: true
                                                            onClicked: lMmCombo.activated(index)
                                                            contentItem: Text {
                                                                text: lMmCombo.model[index].label
                                                                color: parent.highlighted ? "#07c160" : "#333"
                                                                font: lMmCombo.font
                                                                verticalAlignment: Text.AlignVCenter
                                                                elide: Text.ElideRight
                                                                leftPadding: 6
                                                            }
                                                            background: Rectangle {
                                                                color: parent.highlighted ? "#e6f5ec" : (parent.hovered ? "#f4f9f6" : "transparent")
                                                                radius: 6
                                                            }
                                                        }
                                                    }
                                                }
                                                }


                                        /* 12-23: 去掉行尾弹性占位 —— 由右侧细分下拉填满整行，右边线与上方提示/下方按钮对齐 */
                                    }

                                    
                                    /* ---- 09-07: L 键三手势卡片盒(仅"手势模式"显示; 常规模式
                                     * 隐藏整个盒 —— 单击即主键直通, 无手势语义) ---- */
                                    Rectangle {
                                        Layout.fillWidth: true; height: 104; radius: 8; color: "#f7f7f7"
                                        visible: (keySettingsPopup.selectedKeyIndex === 3 ||
                                                  keySettingsPopup.selectedKeyIndex === 5 ||
                                                  keySettingsPopup.selectedKeyIndex === 6) &&
                                                 keySettingsPopup.lModeIndex === 1
                                        ColumnLayout {
                                            anchors.fill: parent; anchors.margins: 10
                                            spacing: 4
                                            RowLayout {
                                                spacing: 8
                                                Layout.fillWidth: true
                                                property var gestureDefs: [
                                                    { title: "单击", g: 0 },
                                                    { title: "双击", g: 1 },
                                                    { title: "长按", g: 2 }
                                                ]
                                                Repeater {
                                                    model: parent.gestureDefs
                                                    delegate: Rectangle {
                                                        Layout.fillWidth: true
                                                        height: 52
                                                        radius: 6
                                                        color: keySettingsPopup.lGestureState === modelData.g ? "#e6f5ec" : "white"
                                                        border.color: keySettingsPopup.lGestureState === modelData.g ? "#07c160" : "#d5e0da"
                                                        border.width: 1
                                                        ColumnLayout {
                                                            anchors.fill: parent; anchors.margins: 4
                                                            spacing: 2
                                                            Text {
                                                                text: modelData.title
                                                                font.pointSize: 10; font.bold: true
                                                                color: keySettingsPopup.lGestureState === modelData.g ? "#07c160" : "#666"
                                                                Layout.alignment: Qt.AlignHCenter
                                                            }
                                                            Text {
                                                                text: {
                                                                    var _ = refreshKeyTick
                                                                    var which = keySettingsPopup.lWhichNow()
                                                                    return lKeyGestureStatusText(which, modelData.g)
                                                                }
                                                                font.pointSize: 8
                                                                color: "#333"
                                                                Layout.fillWidth: true
                                                                horizontalAlignment: Text.AlignHCenter
                                                                elide: Text.ElideRight
                                                            }
                                                        }
                                                        MouseArea {
                                                            anchors.fill: parent
                                                            onClicked: {
                                                                keySettingsPopup.lGestureState = modelData.g
                                                                keySettingsPopup.syncLGCombo()
                                                            }
                                                        }
                                                    }
                                                }
                                            }
                                            Text {
                                                Layout.fillWidth: true
                                                font.pointSize: 8
                                                color: "#aaa"
                                                elide: Text.ElideRight
                                                text: "点卡片选手势 · 单击/双击(窗 300ms)/长按(800ms)"
                                            }
                                        }
                                    }

                                    /* ---- 09-07: L 手势配置行(动作大类 + 鼠标细分/组合键/多媒体 + 捕获) ---- */
                                    RowLayout {
                                        Layout.fillWidth: true
                                        visible: (keySettingsPopup.selectedKeyIndex === 3 ||
                                                  keySettingsPopup.selectedKeyIndex === 5 ||
                                                  keySettingsPopup.selectedKeyIndex === 6) &&
                                                 keySettingsPopup.lModeIndex === 1
                                        spacing: 6

                                        ComboBox {
                                            id: lGTypeCombo
                                            /* 大类选项: 12-21 起 L1/L2/L3 均含"空中鼠标" */
                                            property var lgTypeL1: [
                                                { label: "鼠标", v: "mouse" },
                                                { label: "键盘", v: "keyboard" },
                                                { label: "多媒体", v: "multimedia" },
                                                { label: "无动作", v: "none" },
                                                { label: "空中鼠标", v: "airmouse" }
                                            ]
                                            property var lgTypePlain: [
                                                { label: "鼠标", v: "mouse" },
                                                { label: "键盘", v: "keyboard" },
                                                { label: "多媒体", v: "multimedia" },
                                                { label: "无动作", v: "none" },
                                                { label: "空中鼠标", v: "airmouse" }
                                            ]
                                            Layout.preferredWidth: 100
                                            Layout.preferredHeight: 30
                                            focusPolicy: Qt.NoFocus
                                            font.pointSize: 10
                                            model: lgTypePlain
                                            textRole: "label"
                                            onActivated: {
                                                var which = keySettingsPopup.lWhichNow()
                                                var g = keySettingsPopup.lGestureState
                                                var v = model[currentIndex].v
                                                if (v === "mouse") {
                                                    /* 保持鼠标族现值(键码 1..6), 否则默认左键 */
                                                    var cur = lKeyGestureActionValue(which, g)
                                                    var curIsMouse = (cur === "mouse_left" || cur === "mouse_right" ||
                                                                      cur === "mouse_middle" || cur === "wheel_up" ||
                                                                      cur === "wheel_down")
                                                    keyConfig.setLKeyGestureAction(which, g, "mouse")
                                                    if (curIsMouse) {
                                                        var kc = cur === "mouse_left" ? 1 : cur === "mouse_right" ? 2
                                                                : cur === "mouse_middle" ? 4 : cur === "wheel_up" ? 5 : 6
                                                        keyConfig.setLKeyGestureKeycode(which, g, kc)
                                                    }
                                                } else {
                                                    keyConfig.setLKeyGestureAction(which, g, v)
                                                }
                                                refreshKeyTick++
                                                keySettingsPopup.syncLGCombo()
                                            }
                                            background: Rectangle {
                                                implicitHeight: 30
                                                radius: 8
                                                color: "white"
                                                border.color: lGTypeCombo.hovered || lGTypeCombo.popup.visible ? "#07c160" : "#d0e0d8"
                                                border.width: 1
                                            }
                                            contentItem: Text {
                                                leftPadding: 8; rightPadding: 22
                                                text: lGTypeCombo.displayText; font: lGTypeCombo.font
                                                color: "#333"; verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight
                                            }
                                            indicator: Canvas {
                                                x: lGTypeCombo.width - width - 9
                                                y: lGTypeCombo.height / 2 - height / 2
                                                width: 9; height: 5
                                                contextType: "2d"
                                                onPaint: {
                                                    var ctx = getContext("2d")
                                                    ctx.reset()
                                                    ctx.moveTo(0, 0); ctx.lineTo(width, 0); ctx.lineTo(width / 2, height)
                                                    ctx.closePath(); ctx.fillStyle = "#07c160"; ctx.fill()
                                                }
                                            }
                                            popup: Popup {
                                                y: lGTypeCombo.height + 4
                                                width: lGTypeCombo.width
                                                padding: 3
                                                implicitHeight: Math.min(30 * lGTypeCombo.model.length + 6, 240)
                                                background: Rectangle { radius: 8; color: "white"; border.color: "#e0e0e0"; border.width: 1 }
                                                contentItem: ListView {
                                                    clip: true
                                                    implicitHeight: Math.min(30 * lGTypeCombo.model.length, 234)
                                                    model: lGTypeCombo.delegateModel
                                                    currentIndex: lGTypeCombo.highlightedIndex
                                                    delegate: ItemDelegate {
                                                        width: ListView.view.width
                                                        height: 30
                                                        highlighted: ListView.isCurrentItem
                                                        hoverEnabled: true
                                                        onClicked: lGTypeCombo.activated(index)
                                                        contentItem: Text {
                                                            text: lGTypeCombo.model[index].label
                                                            color: parent.highlighted ? "#07c160" : "#333"
                                                            font: lGTypeCombo.font
                                                            verticalAlignment: Text.AlignVCenter
                                                            elide: Text.ElideRight
                                                            leftPadding: 6
                                                        }
                                                        background: Rectangle {
                                                            color: parent.highlighted ? "#e6f5ec" : (parent.hovered ? "#f4f9f6" : "transparent")
                                                            radius: 6
                                                        }
                                                    }
                                                }
                                            }
                                        }

                                        /* 鼠标细分(左/右/中/滚轮上下) */
                                        ComboBox {
                                            id: lGTriggerCombo
                                            Layout.preferredWidth: 100
                                            Layout.preferredHeight: 30
                                            focusPolicy: Qt.NoFocus
                                            font.pointSize: 10
                                            model: lTypeCombo.cTriggerModel
                                            visible: lGTypeCombo.currentIndex === 0
                                            textRole: "label"
                                            onActivated: {
                                                var which = keySettingsPopup.lWhichNow()
                                                var g = keySettingsPopup.lGestureState
                                                var v = model[currentIndex].v
                                                if (v === "airmouse") {
                                                    keyConfig.setLKeyGestureAction(which, g, "airmouse")
                                                } else {
                                                    var kc = v === "mouse_left" ? 1 : v === "mouse_right" ? 2
                                                            : v === "mouse_middle" ? 4 : v === "wheel_up" ? 5 : 6
                                                    keyConfig.setLKeyGestureKeycode(which, g, kc)
                                                }
                                                refreshKeyTick++
                                                keySettingsPopup.syncLGCombo()
                                            }
                                            background: Rectangle {
                                                implicitHeight: 30
                                                radius: 8
                                                color: "white"
                                                border.color: lGTriggerCombo.hovered || lGTriggerCombo.popup.visible ? "#07c160" : "#d0e0d8"
                                                border.width: 1
                                            }
                                            contentItem: Text {
                                                leftPadding: 8; rightPadding: 22
                                                text: lGTriggerCombo.displayText; font: lGTriggerCombo.font
                                                color: "#333"; verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight
                                            }
                                            indicator: Canvas {
                                                x: lGTriggerCombo.width - width - 9
                                                y: lGTriggerCombo.height / 2 - height / 2
                                                width: 9; height: 5
                                                contextType: "2d"
                                                onPaint: {
                                                    var ctx = getContext("2d")
                                                    ctx.reset()
                                                    ctx.moveTo(0, 0); ctx.lineTo(width, 0); ctx.lineTo(width / 2, height)
                                                    ctx.closePath(); ctx.fillStyle = "#07c160"; ctx.fill()
                                                }
                                            }
                                            popup: Popup {
                                                y: lGTriggerCombo.height + 4
                                                width: lGTriggerCombo.width
                                                padding: 3
                                                implicitHeight: Math.min(30 * lGTriggerCombo.model.length + 6, 240)
                                                background: Rectangle { radius: 8; color: "white"; border.color: "#e0e0e0"; border.width: 1 }
                                                contentItem: ListView {
                                                    clip: true
                                                    implicitHeight: Math.min(30 * lGTriggerCombo.model.length, 234)
                                                    model: lGTriggerCombo.delegateModel
                                                    currentIndex: lGTriggerCombo.highlightedIndex
                                                    delegate: ItemDelegate {
                                                        width: ListView.view.width
                                                        height: 30
                                                        highlighted: ListView.isCurrentItem
                                                        hoverEnabled: true
                                                        onClicked: lGTriggerCombo.activated(index)
                                                        contentItem: Text {
                                                            text: lGTriggerCombo.model[index].label
                                                            color: parent.highlighted ? "#07c160" : "#333"
                                                            font: lGTriggerCombo.font
                                                            verticalAlignment: Text.AlignVCenter
                                                            elide: Text.ElideRight
                                                            leftPadding: 6
                                                        }
                                                        background: Rectangle {
                                                            color: parent.highlighted ? "#e6f5ec" : (parent.hovered ? "#f4f9f6" : "transparent")
                                                            radius: 6
                                                        }
                                                    }
                                                }
                                            }
                                        }

                                        /* 触摸板手势细分(仅大类=触摸板手势时显示) */
                                        ComboBox {
                                            id: lGTpCombo
                                            Layout.preferredWidth: 100
                                            Layout.preferredHeight: 30
                                            focusPolicy: Qt.NoFocus
                                            font.pointSize: 10
                                            model: root.tpGestureModel
                                            textRole: "label"
                                            visible: lGTypeCombo.currentIndex === 5
                                            onActivated: {
                                                var which = keySettingsPopup.lWhichNow()
                                                var g = keySettingsPopup.lGestureState
                                                keyConfig.setLKeyGestureAction(which, g, "touchpad")
                                                keyConfig.setLKeyGestureKeycode(which, g, model[currentIndex].v)
                                                refreshKeyTick++
                                                keySettingsPopup.syncLGCombo()
                                            }
                                            background: Rectangle {
                                                implicitHeight: 30; radius: 8; color: "white"
                                                border.color: lGTpCombo.hovered || lGTpCombo.popup.visible ? "#07c160" : "#d0e0d8"
                                                border.width: 1
                                            }
                                            contentItem: Text {
                                                leftPadding: 8; rightPadding: 22
                                                text: lGTpCombo.displayText; font: lGTpCombo.font
                                                color: "#333"; verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight
                                            }
                                            indicator: Canvas {
                                                x: lGTpCombo.width - width - 9
                                                y: lGTpCombo.height / 2 - height / 2
                                                width: 9; height: 5
                                                contextType: "2d"
                                                onPaint: {
                                                    var ctx = getContext("2d"); ctx.reset()
                                                    ctx.moveTo(0, 0); ctx.lineTo(width, 0); ctx.lineTo(width / 2, height)
                                                    ctx.closePath(); ctx.fillStyle = "#07c160"; ctx.fill()
                                                }
                                            }
                                            popup: Popup {
                                                y: lGTpCombo.height + 4
                                                width: lGTpCombo.width
                                                padding: 3
                                                implicitHeight: 30 * lGTpCombo.model.length + 6
                                                background: Rectangle { radius: 8; color: "white"; border.color: "#e0e0e0"; border.width: 1 }
                                                contentItem: ListView {
                                                    clip: true
                                                    implicitHeight: 30 * lGTpCombo.model.length
                                                    model: lGTpCombo.delegateModel
                                                    currentIndex: lGTpCombo.highlightedIndex
                                                    delegate: ItemDelegate {
                                                        width: ListView.view.width; height: 30
                                                        highlighted: ListView.isCurrentItem; hoverEnabled: true
                                                        onClicked: lGTpCombo.activated(index)
                                                        contentItem: Text {
                                                            text: lGTpCombo.model[index].label
                                                            color: parent.highlighted ? "#07c160" : "#333"
                                                            font: lGTpCombo.font; verticalAlignment: Text.AlignVCenter
                                                            elide: Text.ElideRight; leftPadding: 6
                                                        }
                                                        background: Rectangle {
                                                            color: parent.highlighted ? "#e6f5ec" : (parent.hovered ? "#f4f9f6" : "transparent")
                                                            radius: 6
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                        /* 键盘组合: 点击框进入捕获(与 EC 弹窗同款), 捕获中边框变绿+显示"捕获中…" */
                                        Rectangle {
                                            id: lGKbBox
                                            Layout.fillWidth: true
                                            Layout.preferredHeight: 30
                                            radius: 8
                                            color: "white"
                                            property bool hovered: false
                                            property int capTarget: {
                                                var li = keySettingsPopup.lLiNow()
                                                var g = keySettingsPopup.lGestureState
                                                return 19 + li * 3 + g
                                            }
                                            border.color: (keyConfig.captureIndex === lGKbBox.capTarget || lGKbBox.hovered) ? "#07c160" : "#d0e0d8"
                                            border.width: 1
                                            visible: lGTypeCombo.currentIndex === 1
                                            Text {
                                                anchors.fill: parent
                                                anchors.leftMargin: 6
                                                anchors.rightMargin: 6
                                                verticalAlignment: Text.AlignVCenter
                                                horizontalAlignment: Text.AlignHCenter
                                                elide: Text.ElideMiddle
                                                font.pointSize: 10
                                                color: keyConfig.captureIndex === lGKbBox.capTarget ? "#07c160" : "#333"
                                                text: {
                                                    var _ = refreshKeyTick
                                                    if (keyConfig.captureIndex === lGKbBox.capTarget) return "捕获中…"
                                                    var which = keySettingsPopup.lWhichNow()
                                                    var g = keySettingsPopup.lGestureState
                                                    return lKeyGestureStatusText(which, g)
                                                }
                                            }
                                            MouseArea {
                                                anchors.fill: parent
                                                hoverEnabled: true
                                                onEntered: lGKbBox.hovered = true
                                                onExited: lGKbBox.hovered = false
                                                onClicked: {
                                                    var which = keySettingsPopup.lWhichNow()
                                                    var g = keySettingsPopup.lGestureState
                                                    if (keyConfig.captureIndex === lGKbBox.capTarget) keyConfig.cancelCapture()
                                                    else keyConfig.startLKeyGestureCapture(which, g)
                                                }
                                            }
                                        }

                                        /* 多媒体细分 */
                                        ComboBox {
                                            id: lGMmCombo
                                            Layout.preferredWidth: 100
                                            Layout.preferredHeight: 30
                                            focusPolicy: Qt.NoFocus
                                            font.pointSize: 10
                                            model: ecSettingsPopup.mmModel
                                            textRole: "label"
                                            visible: lGTypeCombo.currentIndex === 2
                                            onActivated: {
                                                var which = keySettingsPopup.lWhichNow()
                                                var g = keySettingsPopup.lGestureState
                                                keyConfig.setLKeyGestureAction(which, g, "multimedia")
                                                keyConfig.setLKeyGestureKeycode(which, g, model[currentIndex].v)
                                                refreshKeyTick++
                                                keySettingsPopup.syncLGCombo()
                                            }
                                            background: Rectangle {
                                                implicitHeight: 30
                                                radius: 8
                                                color: "white"
                                                border.color: lGMmCombo.hovered || lGMmCombo.popup.visible ? "#07c160" : "#d0e0d8"
                                                border.width: 1
                                            }
                                            contentItem: Text {
                                                leftPadding: 8; rightPadding: 22
                                                text: lGMmCombo.displayText; font: lGMmCombo.font
                                                color: "#333"; verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight
                                            }
                                            indicator: Canvas {
                                                x: lGMmCombo.width - width - 9
                                                y: lGMmCombo.height / 2 - height / 2
                                                width: 9; height: 5
                                                contextType: "2d"
                                                onPaint: {
                                                    var ctx = getContext("2d")
                                                    ctx.reset()
                                                    ctx.moveTo(0, 0); ctx.lineTo(width, 0); ctx.lineTo(width / 2, height)
                                                    ctx.closePath(); ctx.fillStyle = "#07c160"; ctx.fill()
                                                }
                                            }
                                            popup: Popup {
                                                y: lGMmCombo.height + 4
                                                width: lGMmCombo.width
                                                padding: 3
                                                implicitHeight: Math.min(30 * lGMmCombo.model.length + 6, 240)
                                                background: Rectangle { radius: 8; color: "white"; border.color: "#e0e0e0"; border.width: 1 }
                                                contentItem: ListView {
                                                    clip: true
                                                    implicitHeight: Math.min(30 * lGMmCombo.model.length, 234)
                                                    model: lGMmCombo.delegateModel
                                                    currentIndex: lGMmCombo.highlightedIndex
                                                    delegate: ItemDelegate {
                                                        width: ListView.view.width
                                                        height: 30
                                                        highlighted: ListView.isCurrentItem
                                                        hoverEnabled: true
                                                        onClicked: lGMmCombo.activated(index)
                                                        contentItem: Text {
                                                            text: lGMmCombo.model[index].label
                                                            color: parent.highlighted ? "#07c160" : "#333"
                                                            font: lGMmCombo.font
                                                            verticalAlignment: Text.AlignVCenter
                                                            elide: Text.ElideRight
                                                            leftPadding: 6
                                                        }
                                                        background: Rectangle {
                                                            color: parent.highlighted ? "#e6f5ec" : (parent.hovered ? "#f4f9f6" : "transparent")
                                                            radius: 6
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                        /* 空中鼠标(L1)提示 */
                                        Text {
                                            visible: lGTypeCombo.currentIndex === 4
                                            font.pointSize: 9
                                            color: "#07c160"
                                            text: "触发一次即切换空中鼠标开关"
                                        }
                                    }

                                    

                                            /* ---- C 键模式行 ---- */
                                            RowLayout {
                                                Layout.fillWidth: true
                                                visible: keySettingsPopup.selectedKeyIndex >= 0 && keySettingsPopup.selectedKeyIndex < 3
                                                spacing: 8

                                                Text {
                                                    text: "模式"
                                                    font.pointSize: 11
                                                    font.bold: true
                                                    color: "#555"
                                                    verticalAlignment: Text.AlignVCenter
                                                }

                                                ComboBox {
                                                    id: cModeCombo
                                                    Layout.preferredWidth: 116
                                                    Layout.preferredHeight: 26
                                                    focusPolicy: Qt.NoFocus
                                                    font.pointSize: 10
                                                    model: [
                                                        { label: "常规模式", v: 0 },
                                                        { label: "手势模式", v: 1 }
                                                    ]
                                                    textRole: "label"
                                                    onActivated: {
                                                        var ki = keySettingsPopup.selectedKeyIndex
                                                        if (ki < 0 || ki >= 3) return
                                                        var v = model[currentIndex].v
                                                        /* 09-07: 模式【显式落盘】—— 选什么就是什么, 固件不再
                                                         * 看双击/长按是否设置(常规模式下手势配置存而不用)。
                                                         * 因此切换【不清空】双击/长按内容: 切回手势模式原样恢复。 */
                                                        keyConfig.setKeyMode(ki, v)
                                                        keySettingsPopup.cKeyModeIndex = v
                                                        if (v === 0) {
                                                            /* 常规模式: 取消进行中的双击/长按捕获;
                                                             * 若正编辑双击/长按则回落到单击(其卡片已锁定) */
                                                            if (keyConfig.captureIndex === 10 + ki * 3 + 1 ||
                                                                keyConfig.captureIndex === 10 + ki * 3 + 2)
                                                                keyConfig.cancelCapture()
                                                            keySettingsPopup.cGestureState = 0
                                                        }
                                                        refreshKeyTick++
                                                        keySettingsPopup.syncCKeyCombo()
                                                        keySettingsPopup.syncCKeyMode()
                                                    }
                                                    background: Rectangle {
                                                        implicitHeight: 26
                                                        radius: 7
                                                        color: "white"
                                                        border.color: cModeCombo.hovered || cModeCombo.popup.visible ? "#07c160" : "#d0e0d8"
                                                        border.width: 1
                                                    }
                                                    contentItem: Text {
                                                        leftPadding: 8; rightPadding: 20
                                                        text: cModeCombo.displayText
                                                        font: cModeCombo.font
                                                        color: "#333"
                                                        verticalAlignment: Text.AlignVCenter
                                                        elide: Text.ElideRight
                                                    }
                                                    indicator: Canvas {
                                                        x: cModeCombo.width - width - 8
                                                        y: cModeCombo.height / 2 - height / 2
                                                        width: 9; height: 5
                                                        contextType: "2d"
                                                        onPaint: {
                                                            var ctx = getContext("2d")
                                                            ctx.reset()
                                                            ctx.moveTo(0, 0); ctx.lineTo(width, 0); ctx.lineTo(width / 2, height)
                                                            ctx.closePath(); ctx.fillStyle = "#07c160"; ctx.fill()
                                                        }
                                                    }
                                                    popup: Popup {
                                                        y: cModeCombo.height + 4
                                                        width: cModeCombo.width
                                                        padding: 3
                                                        implicitHeight: 26 * cModeCombo.model.length + 6
                                                        background: Rectangle { radius: 8; color: "white"; border.color: "#e0e0e0"; border.width: 1 }
                                                        contentItem: ListView {
                                                            clip: true
                                                            implicitHeight: 26 * cModeCombo.model.length
                                                            model: cModeCombo.delegateModel
                                                            currentIndex: cModeCombo.highlightedIndex
                                                            delegate: ItemDelegate {
                                                                width: ListView.view.width
                                                                height: 26
                                                                highlighted: ListView.isCurrentItem
                                                                hoverEnabled: true
                                                                onClicked: cModeCombo.activated(index)
                                                                contentItem: Text {
                                                                    text: cModeCombo.model[index].label
                                                                    color: parent.highlighted ? "#07c160" : "#333"
                                                                    font: cModeCombo.font
                                                                    verticalAlignment: Text.AlignVCenter
                                                                    elide: Text.ElideRight
                                                                    leftPadding: 6
                                                                }
                                                                background: Rectangle {
                                                                    color: parent.highlighted ? "#e6f5ec" : (parent.hovered ? "#f4f9f6" : "transparent")
                                                                    radius: 6
                                                                }
                                                            }
                                                        }
                                                    }
                                                }

                                                Text {
                                                    Layout.fillWidth: true
                                                    horizontalAlignment: Text.AlignRight
                                                    verticalAlignment: Text.AlignVCenter
                                                    elide: Text.ElideRight
                                                    font.pointSize: 9
                                                    color: "#999"
                                                    text: keySettingsPopup.cKeyModeIndex === 1 ? "可配置单击/双击/长按" : "按下即发 / 松开即发"
                                                }
                                            }
                                                                        Rectangle {
                                        Layout.fillWidth: true; height: 80; radius: 8; color: "#f7f7f7"
                                        /* 09-07: C 键三手势(单击/双击/长按) —— 卡片盒仅"手势模式"显示;
                                         * "常规模式"不显示单击/双击/长按(单击即直通), 只显示下方配置行。
                                         * 手势位 g=0/1/2; 捕获索引 = 10 + ki*3 + g(C++ kCKeyGestureBase)。
                                         * 09-07: 模式行已外提到 keySettingsColumn 中(在盒子之上), 本盒仅装卡片。 */
                                        visible: keySettingsPopup.selectedKeyIndex >= 0 &&
                                                 keySettingsPopup.selectedKeyIndex < 3 &&
                                                 keySettingsPopup.cKeyModeIndex === 1
                                        ColumnLayout {
                                            anchors.fill: parent; anchors.margins: 12
                                            spacing: 8


                                            /* 三列手势卡片 */
                                            RowLayout {
                                                spacing: 8
                                                Layout.fillWidth: true
                                                property var gestureDefs: [
                                                    { title: "单击", g: 0 },
                                                    { title: "双击", g: 1 },
                                                    { title: "长按", g: 2 }
                                                ]
                                                Repeater {
                                                    model: parent.gestureDefs
                                                    delegate: Rectangle {
                                                        Layout.fillWidth: true
                                                        height: 52
                                                        radius: 6
                                                        /* 常规模式下双击/长按锁定(置灰), 单击始终可编辑 */
                                                        property bool cGestureLocked: keySettingsPopup.cKeyModeIndex === 0 && modelData.g !== 0
                                                        color: {
                                                            if (cGestureLocked) return "#f2f4f3"
                                                            return keySettingsPopup.cGestureState === modelData.g ? "#e6f5ec" : "white"
                                                        }
                                                        border.color: {
                                                            if (cGestureLocked) return "#e3e8e5"
                                                            return keySettingsPopup.cGestureState === modelData.g ? "#07c160" : "#d5e0da"
                                                        }
                                                        border.width: 1
                                                        ColumnLayout {
                                                            anchors.fill: parent
                                                            anchors.margins: 6
                                                            spacing: 2
                                                            Text {
                                                                text: modelData.title
                                                                font.pointSize: 10
                                                                font.bold: true
                                                                color: cGestureLocked ? "#aaa" : (keySettingsPopup.cGestureState === modelData.g ? "#07c160" : "#666")
                                                                Layout.alignment: Qt.AlignHCenter
                                                            }
                                                            Text {
                                                                text: {
                                                                    var _ = refreshKeyTick
                                                                    if (cGestureLocked) return "点击启用"
                                                                    return cKeyStatusText(keySettingsPopup.selectedKeyIndex, modelData.g)
                                                                }
                                                                font.pointSize: 9
                                                                color: cGestureLocked ? "#bbb" : "#333"
                                                                Layout.fillWidth: true
                                                                horizontalAlignment: Text.AlignHCenter
                                                                elide: Text.ElideRight
                                                            }
                                                        }
                                                        MouseArea {
                                                            anchors.fill: parent
                                                            onClicked: {
                                                                /* 常规模式点双击/长按 → 自动切入手势模式(显式落盘)
                                                                 * 并编辑该手势; 切回后用户仍需"写入"才下发到设备 */
                                                                if (keySettingsPopup.cKeyModeIndex === 0 && modelData.g !== 0) {
                                                                    keyConfig.setKeyMode(keySettingsPopup.selectedKeyIndex, 1)
                                                                    keySettingsPopup.cKeyModeIndex = 1
                                                                    cModeCombo.currentIndex = 1
                                                                }
                                                                keySettingsPopup.cGestureState = modelData.g
                                                                keySettingsPopup.syncCKeyCombo()
                                                            }
                                                        }
                                                    }
                                                }
                                            }

                                        }
                                    }
                                    /* 配置行: 动作大类 + 触发细分/组合键/多媒体 + 捕获按钮 */
                                    RowLayout {
                                        Layout.fillWidth: true
                                        visible: keySettingsPopup.selectedKeyIndex >= 0 && keySettingsPopup.selectedKeyIndex < 3
                                        spacing: 6

                                        /* 动作大类 */
                                        ComboBox {
                                            id: cTypeCombo
                                            Layout.preferredWidth: 100
                                            Layout.preferredHeight: 30
                                            focusPolicy: Qt.NoFocus
                                            font.pointSize: 10
                                            model: lTypeCombo.model
                                            textRole: "label"
                                            onActivated: {
                                                var ki = keySettingsPopup.selectedKeyIndex
                                                var g = keySettingsPopup.cGestureState
                                                var v = model[currentIndex].v
                                                if (v === "mouse") {
                                                    /* C 键 action 字段存【大类】(mouse/keyboard/multimedia/none),
                                                     * 细分(左/右/中/滚轮)走独立 keycode —— 不能把细分值
                                                     * 写进 action(否则 cKeyActionValue 派生为 none, 下拉弹回
                                                     * "无动作", 见 09-07 修复)。保持鼠标族现值, 否则默认左键。 */
                                                    var cur = cKeyActionValue(ki, g)
                                                    var curIsMouse = (cur === "mouse_left" || cur === "mouse_right" || cur === "mouse_middle" || cur === "wheel_up" || cur === "wheel_down")
                                                    var mkc = 1
                                                    if (curIsMouse) {
                                                        if (cur === "mouse_right") mkc = 2
                                                        else if (cur === "mouse_middle") mkc = 4
                                                        else if (cur === "wheel_up") mkc = 5
                                                        else if (cur === "wheel_down") mkc = 6
                                                    }
                                                    keyConfig.setKeyAction(ki, g, "mouse")
                                                    keyConfig.setKeyKeycode(ki, g, mkc)
                                                } else {
                                                    keyConfig.setKeyAction(ki, g, v)
                                                }
                                                refreshKeyTick++
                                                keySettingsPopup.syncCKeyCombo()
                                                keySettingsPopup.syncCKeyMode()
                                            }
                                            background: Rectangle {
                                                implicitHeight: 30
                                                radius: 8
                                                color: "white"
                                                border.color: cTypeCombo.hovered || cTypeCombo.popup.visible ? "#07c160" : "#d0e0d8"
                                                border.width: 1
                                            }
                                            contentItem: Text {
                                                leftPadding: 8
                                                rightPadding: 22
                                                text: cTypeCombo.displayText
                                                font: cTypeCombo.font
                                                color: "#333"
                                                verticalAlignment: Text.AlignVCenter
                                                elide: Text.ElideRight
                                            }
                                            indicator: Canvas {
                                                x: cTypeCombo.width - width - 9
                                                y: cTypeCombo.height / 2 - height / 2
                                                width: 9; height: 5
                                                contextType: "2d"
                                                onPaint: {
                                                    var ctx = getContext("2d")
                                                    ctx.reset()
                                                    ctx.moveTo(0, 0); ctx.lineTo(width, 0); ctx.lineTo(width / 2, height)
                                                    ctx.closePath(); ctx.fillStyle = "#07c160"; ctx.fill()
                                                }
                                            }
                                            popup: Popup {
                                                y: cTypeCombo.height + 4
                                                width: cTypeCombo.width
                                                padding: 3
                                                implicitHeight: Math.min(30 * cTypeCombo.model.length + 6, 240)
                                                background: Rectangle { radius: 8; color: "white"; border.color: "#e0e0e0"; border.width: 1 }
                                                contentItem: ListView {
                                                    clip: true
                                                    implicitHeight: Math.min(30 * cTypeCombo.model.length, 234)
                                                    model: cTypeCombo.delegateModel
                                                    currentIndex: cTypeCombo.highlightedIndex
                                                    delegate: ItemDelegate {
                                                        width: ListView.view.width
                                                        height: 30
                                                        highlighted: ListView.isCurrentItem
                                                        hoverEnabled: true
                                                        onClicked: cTypeCombo.activated(index)
                                                        contentItem: Text {
                                                            text: cTypeCombo.model[index].label
                                                            color: parent.highlighted ? "#07c160" : "#333"
                                                            font: cTypeCombo.font
                                                            verticalAlignment: Text.AlignVCenter
                                                            elide: Text.ElideRight
                                                            leftPadding: 6
                                                        }
                                                        background: Rectangle {
                                                            color: parent.highlighted ? "#e6f5ec" : (parent.hovered ? "#f4f9f6" : "transparent")
                                                            radius: 6
                                                        }
                                                    }
                                                }
                                            }
                                        }

                                        /* 鼠标细分触发 */
                                        ComboBox {
                                            id: cTriggerCombo
                                            Layout.preferredWidth: 100
                                            Layout.preferredHeight: 30
                                            focusPolicy: Qt.NoFocus
                                            font.pointSize: 10
                                            model: lTypeCombo.cTriggerModel
                                            textRole: "label"
                                            visible: cTypeCombo.currentIndex === 0
                                            onActivated: {
                                                var ki = keySettingsPopup.selectedKeyIndex
                                                var g = keySettingsPopup.cGestureState
                                                var v = model[currentIndex].v
                                                if (v === "airmouse") {
                                                    keyConfig.setKeyAction(ki, g, "airmouse")
                                                } else {
                                                    var kc = v === "mouse_left" ? 1 : v === "mouse_right" ? 2 : v === "mouse_middle" ? 4 : v === "wheel_up" ? 5 : 6
                                                    keyConfig.setKeyAction(ki, g, "mouse")
                                                    keyConfig.setKeyKeycode(ki, g, kc)
                                                }
                                                refreshKeyTick++
                                                keySettingsPopup.syncCKeyMode()
                                            }
                                            background: Rectangle {
                                                implicitHeight: 30
                                                radius: 8
                                                color: "white"
                                                border.color: cTriggerCombo.hovered || cTriggerCombo.popup.visible ? "#07c160" : "#d0e0d8"
                                                border.width: 1
                                            }
                                            contentItem: Text {
                                                leftPadding: 8
                                                rightPadding: 22
                                                text: cTriggerCombo.displayText
                                                font: cTriggerCombo.font
                                                color: "#333"
                                                verticalAlignment: Text.AlignVCenter
                                                elide: Text.ElideRight
                                            }
                                            indicator: Canvas {
                                                x: cTriggerCombo.width - width - 9
                                                y: cTriggerCombo.height / 2 - height / 2
                                                width: 9; height: 5
                                                contextType: "2d"
                                                onPaint: {
                                                    var ctx = getContext("2d")
                                                    ctx.reset()
                                                    ctx.moveTo(0, 0); ctx.lineTo(width, 0); ctx.lineTo(width / 2, height)
                                                    ctx.closePath(); ctx.fillStyle = "#07c160"; ctx.fill()
                                                }
                                            }
                                            popup: Popup {
                                                y: cTriggerCombo.height + 4
                                                width: cTriggerCombo.width
                                                padding: 3
                                                implicitHeight: Math.min(30 * cTriggerCombo.model.length + 6, 240)
                                                background: Rectangle { radius: 8; color: "white"; border.color: "#e0e0e0"; border.width: 1 }
                                                contentItem: ListView {
                                                    clip: true
                                                    implicitHeight: Math.min(30 * cTriggerCombo.model.length, 234)
                                                    model: cTriggerCombo.delegateModel
                                                    currentIndex: cTriggerCombo.highlightedIndex
                                                    delegate: ItemDelegate {
                                                        width: ListView.view.width
                                                        height: 30
                                                        highlighted: ListView.isCurrentItem
                                                        hoverEnabled: true
                                                        onClicked: cTriggerCombo.activated(index)
                                                        contentItem: Text {
                                                            text: cTriggerCombo.model[index].label
                                                            color: parent.highlighted ? "#07c160" : "#333"
                                                            font: cTriggerCombo.font
                                                            verticalAlignment: Text.AlignVCenter
                                                            elide: Text.ElideRight
                                                            leftPadding: 6
                                                        }
                                                        background: Rectangle {
                                                            color: parent.highlighted ? "#e6f5ec" : (parent.hovered ? "#f4f9f6" : "transparent")
                                                            radius: 6
                                                        }
                                                    }
                                                }
                                            }
                                        }

                                        /* 触摸板手势细分(仅大类=触摸板手势时显示) */
                                        ComboBox {
                                            id: cTpCombo
                                            Layout.preferredWidth: 100
                                            Layout.preferredHeight: 30
                                            focusPolicy: Qt.NoFocus
                                            font.pointSize: 10
                                            model: root.tpGestureModel
                                            textRole: "label"
                                            visible: cTypeCombo.currentIndex === 4
                                            onActivated: {
                                                var ki = keySettingsPopup.selectedKeyIndex
                                                var g = keySettingsPopup.cGestureState
                                                keyConfig.setKeyAction(ki, g, "touchpad")
                                                keyConfig.setKeyKeycode(ki, g, model[currentIndex].v)
                                                refreshKeyTick++
                                                keySettingsPopup.syncCKeyCombo()
                                            }
                                            background: Rectangle {
                                                implicitHeight: 30; radius: 8; color: "white"
                                                border.color: cTpCombo.hovered || cTpCombo.popup.visible ? "#07c160" : "#d0e0d8"
                                                border.width: 1
                                            }
                                            contentItem: Text {
                                                leftPadding: 8; rightPadding: 22
                                                text: cTpCombo.displayText; font: cTpCombo.font
                                                color: "#333"; verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight
                                            }
                                            indicator: Canvas {
                                                x: cTpCombo.width - width - 9
                                                y: cTpCombo.height / 2 - height / 2
                                                width: 9; height: 5
                                                contextType: "2d"
                                                onPaint: {
                                                    var ctx = getContext("2d"); ctx.reset()
                                                    ctx.moveTo(0, 0); ctx.lineTo(width, 0); ctx.lineTo(width / 2, height)
                                                    ctx.closePath(); ctx.fillStyle = "#07c160"; ctx.fill()
                                                }
                                            }
                                            popup: Popup {
                                                y: cTpCombo.height + 4
                                                width: cTpCombo.width
                                                padding: 3
                                                implicitHeight: 30 * cTpCombo.model.length + 6
                                                background: Rectangle { radius: 8; color: "white"; border.color: "#e0e0e0"; border.width: 1 }
                                                contentItem: ListView {
                                                    clip: true
                                                    implicitHeight: 30 * cTpCombo.model.length
                                                    model: cTpCombo.delegateModel
                                                    currentIndex: cTpCombo.highlightedIndex
                                                    delegate: ItemDelegate {
                                                        width: ListView.view.width; height: 30
                                                        highlighted: ListView.isCurrentItem; hoverEnabled: true
                                                        onClicked: cTpCombo.activated(index)
                                                        contentItem: Text {
                                                            text: cTpCombo.model[index].label
                                                            color: parent.highlighted ? "#07c160" : "#333"
                                                            font: cTpCombo.font; verticalAlignment: Text.AlignVCenter
                                                            elide: Text.ElideRight; leftPadding: 6
                                                        }
                                                        background: Rectangle {
                                                            color: parent.highlighted ? "#e6f5ec" : (parent.hovered ? "#f4f9f6" : "transparent")
                                                            radius: 6
                                                        }
                                                    }
                                                }
                                            }
                                        }

                                        /* 键盘组合: 点击框进入捕获(与 EC/L 弹窗同款), 捕获中/悬停边框变绿 */
                                        Rectangle {
                                            id: cKbBox
                                            Layout.fillWidth: true
                                            Layout.preferredHeight: 30
                                            radius: 8
                                            color: "white"
                                            property bool hovered: false
                                            property int capTarget: 10 + keySettingsPopup.selectedKeyIndex * 3 + keySettingsPopup.cGestureState
                                            border.color: (keyConfig.captureIndex === cKbBox.capTarget || cKbBox.hovered) ? "#07c160" : "#d0e0d8"
                                            border.width: 1
                                            visible: cTypeCombo.currentIndex === 1
                                            Text {
                                                anchors.fill: parent
                                                anchors.leftMargin: 6
                                                anchors.rightMargin: 6
                                                verticalAlignment: Text.AlignVCenter
                                                horizontalAlignment: Text.AlignHCenter
                                                elide: Text.ElideMiddle
                                                font.pointSize: 10
                                                color: keyConfig.captureIndex === cKbBox.capTarget ? "#07c160" : "#333"
                                                text: {
                                                    var _ = refreshKeyTick
                                                    if (keyConfig.captureIndex === cKbBox.capTarget) return "捕获中…"
                                                    return cKeyStatusText(keySettingsPopup.selectedKeyIndex, keySettingsPopup.cGestureState)
                                                }
                                            }
                                            MouseArea {
                                                anchors.fill: parent
                                                hoverEnabled: true
                                                onEntered: cKbBox.hovered = true
                                                onExited: cKbBox.hovered = false
                                                onClicked: {
                                                    if (keyConfig.captureIndex === cKbBox.capTarget) keyConfig.cancelCapture()
                                                    else keyConfig.startCapture(keySettingsPopup.selectedKeyIndex, keySettingsPopup.cGestureState)
                                                }
                                            }
                                        }

                                        /* 多媒体细分 */
                                        ComboBox {
                                            id: cMmCombo
                                            Layout.preferredWidth: 100
                                            Layout.preferredHeight: 30
                                            focusPolicy: Qt.NoFocus
                                            font.pointSize: 10
                                            model: ecSettingsPopup.mmModel
                                            textRole: "label"
                                            visible: cTypeCombo.currentIndex === 2
                                            onActivated: {
                                                var ki = keySettingsPopup.selectedKeyIndex
                                                var g = keySettingsPopup.cGestureState
                                                keyConfig.setKeyAction(ki, g, "multimedia")
                                                keyConfig.setKeyKeycode(ki, g, model[currentIndex].v)
                                                refreshKeyTick++
                                                keySettingsPopup.syncCKeyMode()
                                            }
                                            background: Rectangle {
                                                implicitHeight: 30
                                                radius: 8
                                                color: "white"
                                                border.color: cMmCombo.hovered || cMmCombo.popup.visible ? "#07c160" : "#d0e0d8"
                                                border.width: 1
                                            }
                                            contentItem: Text {
                                                leftPadding: 8
                                                rightPadding: 22
                                                text: cMmCombo.displayText
                                                font: cMmCombo.font
                                                color: "#333"
                                                verticalAlignment: Text.AlignVCenter
                                                elide: Text.ElideRight
                                            }
                                            indicator: Canvas {
                                                x: cMmCombo.width - width - 9
                                                y: cMmCombo.height / 2 - height / 2
                                                width: 9; height: 5
                                                contextType: "2d"
                                                onPaint: {
                                                    var ctx = getContext("2d")
                                                    ctx.reset()
                                                    ctx.moveTo(0, 0); ctx.lineTo(width, 0); ctx.lineTo(width / 2, height)
                                                    ctx.closePath(); ctx.fillStyle = "#07c160"; ctx.fill()
                                                }
                                            }
                                            popup: Popup {
                                                y: cMmCombo.height + 4
                                                width: cMmCombo.width
                                                padding: 3
                                                implicitHeight: Math.min(30 * cMmCombo.model.length + 6, 240)
                                                background: Rectangle { radius: 8; color: "white"; border.color: "#e0e0e0"; border.width: 1 }
                                                contentItem: ListView {
                                                    clip: true
                                                    implicitHeight: Math.min(30 * cMmCombo.model.length, 234)
                                                    model: cMmCombo.delegateModel
                                                    currentIndex: cMmCombo.highlightedIndex
                                                    delegate: ItemDelegate {
                                                        width: ListView.view.width
                                                        height: 30
                                                        highlighted: ListView.isCurrentItem
                                                        hoverEnabled: true
                                                        onClicked: cMmCombo.activated(index)
                                                        contentItem: Text {
                                                            text: cMmCombo.model[index].label
                                                            color: parent.highlighted ? "#07c160" : "#333"
                                                            font: cMmCombo.font
                                                            verticalAlignment: Text.AlignVCenter
                                                            elide: Text.ElideRight
                                                            leftPadding: 6
                                                        }
                                                        background: Rectangle {
                                                            color: parent.highlighted ? "#e6f5ec" : (parent.hovered ? "#f4f9f6" : "transparent")
                                                            radius: 6
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }

                                    
                                    /* 09-06: L 键键盘组合的操作步骤引导(仅常规模式; 手势模式另有引导) */
                                    Text {
                                        Layout.fillWidth: true
                                        visible: (keySettingsPopup.selectedKeyIndex === 3 ||
                                                  keySettingsPopup.selectedKeyIndex === 5 ||
                                                  keySettingsPopup.selectedKeyIndex === 6) &&
                                                 keySettingsPopup.lModeIndex === 0
                                        wrapMode: Text.WordWrap
                                        font.pointSize: 10
                                        text: {
                                            var _ = refreshKeyTick
                                            var ki = keySettingsPopup.selectedKeyIndex
                                            if (ki !== 3 && ki !== 5 && ki !== 6) return ""
                                            if (lTypeCombo.currentIndex !== 1 && lTypeCombo.currentIndex !== 2) return ""
                                            if (keyConfig.captureIndex === ki)
                                                return "正在捕获：请在键盘上按下想设置的组合键（纯修饰键如仅 "
                                                       + (isMacOS ? "Command" : "Ctrl") + " 也可）"
                                            var m = lKeyMap(ki === 3 ? 2 : ki - 5)
                                            if (m.action === "multimedia") {
                                                var n = mmCodeName(m.keycode)
                                                if (n === "?") return "已选多媒体：请点击右侧下拉选择具体键码 → 点击上方\"写入\"保存"
                                                return "已选多媒体键：" + n + " · 点击上方\"写入\"按钮保存到当前蓝牙槽位"
                                            }
                                            if (m.action !== "keyboard") return ""
                                            var t = formatShortcut(m.modifier, m.keycode)
                                            if (t.length === 0)
                                                return "设置步骤：① 点击右侧\"未设置\"框 → ② 按下想设置的组合键 → ③ 点击上方\"写入\"保存到当前蓝牙槽位"
                                            return "已设置 " + t + " · 点击上方\"写入\"按钮保存到当前蓝牙槽位"
                                        }
                                        color: {
                                            var ki = keySettingsPopup.selectedKeyIndex
                                            if (keyConfig.captureIndex === ki) return "#07c160"
                                            var m = (ki === 3 || ki === 5 || ki === 6) ? lKeyMap(ki === 3 ? 2 : ki - 5) : null
                                            if (m && m.action === "keyboard" && formatShortcut(m.modifier, m.keycode).length === 0) return "#f56c6c"
                                            return "#999"
                                        }
                                    }

                                    ColumnLayout {
                                        spacing: 10
                                        Layout.fillWidth: true
                                        visible: keySettingsPopup.selectedKeyIndex >= 0 && keySettingsPopup.selectedKeyIndex < 3

                                        RowLayout { spacing: 10
                                            Text { text: "RGB 底光"; font.pointSize: 12; font.bold: true; color: "#333" }
                                            Rectangle { width: 22; height: 22; radius: 4; color: (keySettingsPopup.selectedKeyObj() && keySettingsPopup.selectedKeyObj().rgb_enabled) ? Qt.hsva(keySettingsPopup.pHue / 360, keySettingsPopup.pSat, keySettingsPopup.pVal, 1) : "#222222" }
                                            Item { Layout.fillWidth: true }
                                            Rectangle { width: 50; height: 26; radius: 13
                                                color: (keySettingsPopup.selectedKeyObj() && keySettingsPopup.selectedKeyObj().rgb_enabled) ? "#07c160" : "#ccc"
                                                Text { anchors.centerIn: parent; text: (keySettingsPopup.selectedKeyObj() && keySettingsPopup.selectedKeyObj().rgb_enabled) ? "开" : "关"; font.pointSize: 10; color: "white" }
                                                MouseArea { anchors.fill: parent; onClicked: { var k = keySettingsPopup.selectedKeyObj(); if (!k) return; var on = !k.rgb_enabled; keyConfig.setKeyRgbEnabled(keySettingsPopup.selectedKeyIndex, on); keyConfig.previewKeyRgb(keySettingsPopup.selectedKeyIndex) } }
                                            }
                                        }

                                        RowLayout { spacing: 8
                                            Repeater {
                                                model: [
                                                    {"c": 0xFF3B30}, {"c": 0xFF9500}, {"c": 0xFFCC00}, {"c": 0x34C759},
                                                    {"c": 0x00C7BE}, {"c": 0x007AFF}, {"c": 0x5856D6}, {"c": 0xFFFFFF}
                                                ]
                                                delegate: Rectangle { width: 26; height: 26; radius: 13
                                                    color: Qt.rgba((modelData.c >> 16 & 0xFF) / 255, (modelData.c >> 8 & 0xFF) / 255, (modelData.c & 0xFF) / 255, 1)
                                                    border.color: (keySettingsPopup.selectedKeyObj() && keySettingsPopup.selectedKeyObj().rgb_color === modelData.c) ? "#333" : "transparent"
                                                    border.width: 2
                                                    MouseArea { anchors.fill: parent; onClicked: { if (!keySettingsPopup.selectedKeyObj()) return; var c = modelData.c; keyConfig.setKeyRgbColor(keySettingsPopup.selectedKeyIndex, (c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF); keyConfig.previewKeyRgb(keySettingsPopup.selectedKeyIndex); keySettingsPopup.syncFromColor() } }
                                                }
                                            }
                                        }

                                        ColumnLayout { spacing: 8; Layout.fillWidth: true
                                            Rectangle { id: popupSvRect; Layout.fillWidth: true; height: 70; radius: 10; clip: true
                                                Rectangle { anchors.fill: parent; radius: popupSvRect.radius
                                                    gradient: Gradient { orientation: Gradient.Horizontal
                                                        GradientStop { position: 0; color: "#ffffff" }
                                                        GradientStop { position: 1; color: keySettingsPopup.svBaseColor }
                                                    }
                                                }
                                                Rectangle { anchors.fill: parent; radius: popupSvRect.radius
                                                    gradient: Gradient { orientation: Gradient.Vertical
                                                        GradientStop { position: 0; color: "#00000000" }
                                                        GradientStop { position: 1; color: "#ff000000" }
                                                    }
                                                }
                                                Rectangle { width: 14; height: 14; radius: 7; color: "transparent"; border.color: "white"; border.width: 2
                                                    x: keySettingsPopup.pSat * popupSvRect.width - 7; y: (1 - keySettingsPopup.pVal) * popupSvRect.height - 7 }
                                                MouseArea { anchors.fill: parent
                                                    onPressed: keySettingsPopup.updateSV(popupSvRect, mouseX, mouseY)
                                                    onPositionChanged: { if (pressed) keySettingsPopup.updateSV(popupSvRect, mouseX, mouseY) }
                                                }
                                            }
                                            Rectangle { id: popupHueRect; Layout.fillWidth: true; height: 16; radius: 8
                                                gradient: Gradient { orientation: Gradient.Horizontal
                                                    GradientStop { position: 0.0;    color: "#ff0000" }
                                                    GradientStop { position: 0.1667; color: "#ffff00" }
                                                    GradientStop { position: 0.3333; color: "#00ff00" }
                                                    GradientStop { position: 0.5;    color: "#00ffff" }
                                                    GradientStop { position: 0.6667; color: "#0000ff" }
                                                    GradientStop { position: 0.8333; color: "#ff00ff" }
                                                    GradientStop { position: 1.0;    color: "#ff0000" }
                                                }
                                                Rectangle { width: 4; height: popupHueRect.height; radius: 2; color: "transparent"; border.color: "white"; border.width: 2
                                                    x: (keySettingsPopup.pHue / 360) * popupHueRect.width - 2 }
                                                MouseArea { anchors.fill: parent
                                                    onPressed: keySettingsPopup.updateHue(popupHueRect, mouseX)
                                                    onPositionChanged: { if (pressed) keySettingsPopup.updateHue(popupHueRect, mouseX) }
                                                }
                                            }
                                            RowLayout { spacing: 8
                                                Rectangle { width: 22; height: 22; radius: 4; color: Qt.hsva(keySettingsPopup.pHue / 360, keySettingsPopup.pSat, keySettingsPopup.pVal, 1) }
                                                Text { text: keySettingsPopup.hexText(); font.pointSize: 11; color: "#666" }
                                            }
                                        }

                                        RowLayout { spacing: 6
                                            Text { text: "亮度"; font.pointSize: 11; color: "#888"; Layout.preferredWidth: 36 }
                                            /* ★ 12-19: 量程与固件上限(30%)对齐 —— 超过上限的段
                                             * 会被固件一律压到上限，属无效区间。与灯效测试滑块保持一致。
                                             * 未选中键时的占位值取默认亮度(15%)，不取上限。 */
                                            Slider { id: popupBrs; from: 0; to: keyConfig.ledBrightnessHardwareCap()
                                                value: (keySettingsPopup.selectedKeyObj() && keySettingsPopup.selectedKeyObj().rgb_brightness !== undefined) ? keySettingsPopup.selectedKeyObj().rgb_brightness : keyConfig.ledBrightnessDefault(); Layout.fillWidth: true
                                                onMoved: { if (keySettingsPopup.selectedKeyIndex < 0) return; keyConfig.setKeyRgbBrightness(keySettingsPopup.selectedKeyIndex, value); keyConfig.previewKeyRgb(keySettingsPopup.selectedKeyIndex) }
                                                onPressedChanged: { if (keySettingsPopup.selectedKeyIndex >= 0 && !pressed) keyConfig.previewKeyRgb(keySettingsPopup.selectedKeyIndex) }
                                                background: Rectangle {
                                                    id: brsBg
                                                    implicitWidth: 200
                                                    implicitHeight: 10
                                                    width: popupBrs.width
                                                    height: implicitHeight
                                                    radius: 5
                                                    color: "#e0e0e0"
                                                    Rectangle {
                                                        width: popupBrs.visualPosition * parent.width
                                                        height: parent.height
                                                        radius: 5
                                                        color: Qt.hsva(keySettingsPopup.pHue / 360, keySettingsPopup.pSat, keySettingsPopup.pVal, 1)
                                                    }
                                                }
                                                handle: Rectangle {
                                                    x: popupBrs.visualPosition * (popupBrs.width - width)
                                                    anchors.verticalCenter: brsBg.verticalCenter
                                                    implicitWidth: 18
                                                    implicitHeight: 18
                                                    radius: 9
                                                    color: "white"
                                                    border.color: Qt.hsva(keySettingsPopup.pHue / 360, keySettingsPopup.pSat, keySettingsPopup.pVal, 1)
                                                    border.width: 3
                                                }
                                            }
                                            Text { text: (keySettingsPopup.selectedKeyObj() && keySettingsPopup.selectedKeyObj().rgb_brightness !== undefined) ? (keySettingsPopup.selectedKeyObj().rgb_brightness + "%") : (keyConfig.ledBrightnessDefault() + "%"); font.pointSize: 11; color: "#666"; Layout.preferredWidth: 36; horizontalAlignment: Text.AlignRight }
                                        }
                                    }

                                    /* 空中鼠标触发方式(全局设置): 当前 C/L 键的常规键或手势选中
                                     * "空中鼠标"时显示(L1/L2/L3、C1/C2/C3 统一); 改选其他动作后隐藏 */
                                    ColumnLayout {
                                        spacing: 12
                                        Layout.fillWidth: true
                                        visible: keySettingsPopup.anyAirMouseActive()

                                        Text { text: "空中鼠标触发方式"; font.pointSize: 12; font.bold: true; color: "#333" }
                                        /* 12-23: 手势长按空中鼠标 → 固定为按住语义，仅显示单个固定项（对齐网页端） */
                                        Rectangle {
                                            visible: keySettingsPopup.airMouseFixedHold()
                                            Layout.fillWidth: true; height: 32; radius: 6
                                            color: "#e6f5ec"; border.color: "#07c160"; border.width: 1
                                            Text { anchors.centerIn: parent; text: "按住移动（长按激活）"; font.pointSize: 11; color: "#07c160" }
                                            MouseArea { anchors.fill: parent; hoverEnabled: true
                                                onEntered: airModeTip.show(parent, "长按触发：长按到 800ms 激活，按住移动，松开即停")
                                                onExited: airModeTip.hide() }
                                        }
                                        RowLayout { spacing: 8
                                            visible: !keySettingsPopup.airMouseFixedHold()
                                            Rectangle { Layout.fillWidth: true; height: 32; radius: 6
                                                color: keyConfig.airMouseMode === 0 ? "#e6f5ec" : "#f2f3f5"
                                                border.color: keyConfig.airMouseMode === 0 ? "#07c160" : "transparent"; border.width: 1
                                                Text { anchors.centerIn: parent; text: "单击切换"; font.pointSize: 11; color: keyConfig.airMouseMode === 0 ? "#07c160" : "#666" }
                                                MouseArea { anchors.fill: parent; hoverEnabled: true; onClicked: keyConfig.setAirMouseMode(0)
                                                    onEntered: airModeTip.show(parent, "单击切换：按一下开始/停止")
                                                    onExited: airModeTip.hide() }
                                            }
                                            Rectangle { Layout.fillWidth: true; height: 32; radius: 6
                                                color: keyConfig.airMouseMode === 1 ? "#e6f5ec" : "#f2f3f5"
                                                border.color: keyConfig.airMouseMode === 1 ? "#07c160" : "transparent"; border.width: 1
                                                Text { anchors.centerIn: parent; text: "按住移动"; font.pointSize: 11; color: keyConfig.airMouseMode === 1 ? "#07c160" : "#666" }
                                                MouseArea { anchors.fill: parent; hoverEnabled: true; onClicked: keyConfig.setAirMouseMode(1)
                                                    onEntered: airModeTip.show(parent, "按住移动：按住移动，松开即停")
                                                    onExited: airModeTip.hide() }
                                            }
                                            Rectangle { Layout.fillWidth: true; height: 32; radius: 6
                                                color: keyConfig.airMouseMode === 2 ? "#e6f5ec" : "#f2f3f5"
                                                border.color: keyConfig.airMouseMode === 2 ? "#07c160" : "transparent"; border.width: 1
                                                Text { anchors.centerIn: parent; text: "短按/长按"; font.pointSize: 11; color: keyConfig.airMouseMode === 2 ? "#07c160" : "#666" }
                                                MouseArea { anchors.fill: parent; hoverEnabled: true; onClicked: keyConfig.setAirMouseMode(2)
                                                    onEntered: airModeTip.show(parent, "短按/长按：按下开始；短按保持，再短按关闭；长按持续按住，松开结束")
                                                    onExited: airModeTip.hide() }
                                            }
                                        }
                                        /* 12-21: 触发方式说明改为悬停气泡(悬停各按钮才显示对应说明, 不再常驻占位) */
                                        Rectangle {
                                            id: airModeTip
                                            parent: Overlay.overlay
                                            visible: false
                                            z: 3000
                                            width: Math.min(airModeTipText.implicitWidth + 20, 230)
                                            height: airModeTipText.implicitHeight + 16
                                            radius: 8
                                            color: "#ffffff"
                                            border.color: "#e0e0e0"
                                            border.width: 1
                                            function show(btn, msg) {
                                                airModeTipText.text = msg
                                                var ov = Overlay.overlay
                                                if (!ov || !btn) return
                                                var r = btn.mapToItem(ov, 0, 0)
                                                if (!r) return
                                                var left = r.x + (btn.width - width) / 2
                                                left = Math.max(8, Math.min(ov.width - 8 - width, left))
                                                var top = r.y + btn.height + 6
                                                if (top + height > ov.height - 8) top = r.y - height - 6
                                                x = Math.round(left)
                                                y = Math.round(top)
                                                visible = true
                                            }
                                            function hide() { visible = false }
                                            Text {
                                                id: airModeTipText
                                                x: 10; y: 8
                                                width: Math.min(implicitWidth, 210)
                                                color: "#333"
                                                font.pixelSize: 12
                                                lineHeight: 1.55
                                                wrapMode: Text.WordWrap
                                            }
                                        }

                                        Text { text: "灵敏度"; font.pointSize: 12; font.bold: true; color: "#333" }
                                        RowLayout { spacing: 8
                                            Rectangle { Layout.fillWidth: true; height: 32; radius: 6
                                                color: keyConfig.airMouseSpeed === 0 ? "#e6f5ec" : "#f2f3f5"
                                                border.color: keyConfig.airMouseSpeed === 0 ? "#07c160" : "transparent"; border.width: 1
                                                Text { anchors.centerIn: parent; text: "慢"; font.pointSize: 11; color: keyConfig.airMouseSpeed === 0 ? "#07c160" : "#666" }
                                                MouseArea { anchors.fill: parent; onClicked: keyConfig.setAirMouseSpeed(0) }
                                            }
                                            Rectangle { Layout.fillWidth: true; height: 32; radius: 6
                                                color: keyConfig.airMouseSpeed === 1 ? "#e6f5ec" : "#f2f3f5"
                                                border.color: keyConfig.airMouseSpeed === 1 ? "#07c160" : "transparent"; border.width: 1
                                                Text { anchors.centerIn: parent; text: "中"; font.pointSize: 11; color: keyConfig.airMouseSpeed === 1 ? "#07c160" : "#666" }
                                                MouseArea { anchors.fill: parent; onClicked: keyConfig.setAirMouseSpeed(1) }
                                            }
                                            Rectangle { Layout.fillWidth: true; height: 32; radius: 6
                                                color: keyConfig.airMouseSpeed === 2 ? "#e6f5ec" : "#f2f3f5"
                                                border.color: keyConfig.airMouseSpeed === 2 ? "#07c160" : "transparent"; border.width: 1
                                                Text { anchors.centerIn: parent; text: "快"; font.pointSize: 11; color: keyConfig.airMouseSpeed === 2 ? "#07c160" : "#666" }
                                                MouseArea { anchors.fill: parent; onClicked: keyConfig.setAirMouseSpeed(2) }
                                            }
                                        }
                                    }

                                    /* 12-28 对齐网页端：触摸板参数（每卡独立）+ 自定义轨迹录制/清除/回放 */
                                    TpTouchpadSection {
                                        Layout.fillWidth: true
                                        visible: keySettingsPopup.tpParamsVisible()
                                        card: keySettingsPopup.tpCardIndex()
                                        cardLabel: keySettingsPopup.tpCardLabel()
                                        customSlots: keySettingsPopup.tpCustomSlots()
                                    }

                                    RowLayout { spacing: 8
                                        Item { Layout.fillWidth: true }
                                        Rectangle { width: 84; height: 32; radius: 16; color: "#07c160"
                                            Text { anchors.centerIn: parent; text: "完成"; font.pointSize: 12; color: "white" }
                                            MouseArea { anchors.fill: parent; onClicked: keySettingsPopup.close() }
                                        }
                                    }
                                    }
                                }
                            }

                            /* 09-03: 摇一摇设置弹窗(独立卡片点击弹出)。
                             * 快捷键类型 = 键盘组合键(捕获)或"无"; 支持纯修饰键组合。
                             * ⚠️ QML 只读绑定 keyConfig.shake* 属性, 禁止反向赋值(断绑定)。 */
                            Popup {
                                id: shakeSettingsPopup
                                parent: Overlay.overlay
                                x: Math.max(12, Math.min(parent.width - width - 12, (parent.width - width) / 2))
                                y: Math.max(40, Math.min(parent.height - height - 12, (parent.height - height) / 2))
                                width: 340
                                padding: 14
                                modal: true
                                focus: true
                                closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
                                background: Rectangle { radius: 12; color: "white"; border.color: "#e8e8e8"; border.width: 1 }
                                Overlay.modal: Rectangle { color: "#80000000"; radius: 12 }
                                onClosed: {
                                    if (keyConfig.captureIndex === -2) keyConfig.cancelCapture()
                                }

                                ColumnLayout {
                                    width: parent.width
                                    spacing: 12

                                    RowLayout {
                                        Layout.fillWidth: true
                                        Text {
                                            text: "摇一摇设置"
                                            font.pointSize: 16; font.bold: true; color: "#222"
                                        }
                                        Item { Layout.fillWidth: true }
                                        Rectangle { width: 28; height: 28; radius: 14; color: "#f0f0f0"
                                            Text { anchors.centerIn: parent; text: "×"; font.pointSize: 16; color: "#222" }
                                            MouseArea { anchors.fill: parent; onClicked: shakeSettingsPopup.close() }
                                        }
                                    }

                                    Text {
                                        text: "快速晃动设备即可触发一次指定快捷键，例如翻页 / 切换静音 / 呼出工具。"
                                        font.pointSize: 10; color: "#999"
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                    }

                                    /* 启用开关 */
                                    RowLayout { spacing: 10; Layout.fillWidth: true
                                        Text { text: "启用摇一摇"; font.pointSize: 12; font.bold: true; color: "#333" }
                                        Item { Layout.fillWidth: true }
                                        Rectangle {
                                            width: 50; height: 26; radius: 13
                                            color: keyConfig.shakeEnabled === 1 ? "#07c160" : "#ccc"
                                            Text { anchors.centerIn: parent
                                                text: keyConfig.shakeEnabled === 1 ? "开" : "关"
                                                font.pointSize: 10; color: "white" }
                                            MouseArea { anchors.fill: parent
                                                onClicked: keyConfig.setShakeEnabled(keyConfig.shakeEnabled === 1 ? 0 : 1) }
                                        }
                                    }

                                    /* 灵敏度 */
                                    Text { text: "灵敏度"; font.pointSize: 12; font.bold: true; color: "#333" }
                                    RowLayout { spacing: 8
                                        Rectangle { Layout.fillWidth: true; height: 32; radius: 6
                                            color: keyConfig.shakeSens === 0 ? "#e6f5ec" : "#f2f3f5"
                                            border.color: keyConfig.shakeSens === 0 ? "#07c160" : "transparent"; border.width: 1
                                            Text { anchors.centerIn: parent; text: "轻"; font.pointSize: 11; color: keyConfig.shakeSens === 0 ? "#07c160" : "#666" }
                                            MouseArea { anchors.fill: parent; onClicked: keyConfig.setShakeSens(0) }
                                        }
                                        Rectangle { Layout.fillWidth: true; height: 32; radius: 6
                                            color: keyConfig.shakeSens === 1 ? "#e6f5ec" : "#f2f3f5"
                                            border.color: keyConfig.shakeSens === 1 ? "#07c160" : "transparent"; border.width: 1
                                            Text { anchors.centerIn: parent; text: "中"; font.pointSize: 11; color: keyConfig.shakeSens === 1 ? "#07c160" : "#666" }
                                            MouseArea { anchors.fill: parent; onClicked: keyConfig.setShakeSens(1) }
                                        }
                                        Rectangle { Layout.fillWidth: true; height: 32; radius: 6
                                            color: keyConfig.shakeSens === 2 ? "#e6f5ec" : "#f2f3f5"
                                            border.color: keyConfig.shakeSens === 2 ? "#07c160" : "transparent"; border.width: 1
                                            Text { anchors.centerIn: parent; text: "强"; font.pointSize: 11; color: keyConfig.shakeSens === 2 ? "#07c160" : "#666" }
                                            MouseArea { anchors.fill: parent; onClicked: keyConfig.setShakeSens(2) }
                                        }
                                    }
                                    Text { text: "轻：轻微晃动即触发，易误触\n中：常规晃动触发\n强：明显甩动才触发，最不易误触"
                                        font.pointSize: 10; color: "#999"; Layout.fillWidth: true; wrapMode: Text.WordWrap }

                                    /* 触发快捷键: 点击框进入捕获(与 C/L/EC 弹窗同款), 捕获中/悬停边框变绿 */
                                    Rectangle {
                                        id: shakeKbBox
                                        Layout.fillWidth: true
                                        height: 52
                                        radius: 8
                                        color: "white"
                                        property bool hovered: false
                                        border.color: (keyConfig.captureIndex === -2 || shakeKbBox.hovered) ? "#07c160" : "#d0e0d8"
                                        border.width: 1
                                        RowLayout {
                                            anchors.fill: parent; anchors.margins: 10; spacing: 8
                                            Text { text: "触发快捷键："; font.pointSize: 11; color: "#666" }
                                            Text {
                                                Layout.fillWidth: true
                                                text: keyConfig.captureIndex === -2 ? "捕获中…" : shakeShortcutText()
                                                font.pointSize: 11; font.bold: true
                                                color: keyConfig.captureIndex === -2 ? "#07c160" : "#333"
                                                elide: Text.ElideRight
                                            }
                                        }
                                        MouseArea {
                                            anchors.fill: parent
                                            hoverEnabled: true
                                            onEntered: shakeKbBox.hovered = true
                                            onExited: shakeKbBox.hovered = false
                                            onClicked: {
                                                if (keyConfig.captureIndex === -2) keyConfig.cancelCapture()
                                                else keyConfig.startShakeCapture()
                                            }
                                        }
                                    }
                                    RowLayout { spacing: 8
                                        Rectangle { width: 62; height: 30; radius: 15
                                            color: "#f0f0f0"
                                            border.color: "#d0d0d0"; border.width: 1
                                            Text { anchors.centerIn: parent; text: "清除"; font.pointSize: 11; color: "#666" }
                                            MouseArea { anchors.fill: parent; onClicked: keyConfig.clearShakeKey() }
                                        }
                                        Item { Layout.fillWidth: true }
                                        Rectangle { width: 84; height: 32; radius: 16; color: "#07c160"
                                            Text { anchors.centerIn: parent; text: "完成"; font.pointSize: 12; color: "white" }
                                            MouseArea { anchors.fill: parent; onClicked: shakeSettingsPopup.close() }
                                        }
                                    }
                                    Text {
                                        text: keyConfig.captureIndex === -2
                                              ? "捕获中：请在键盘上按下想触发的组合键（纯修饰键也可，如仅 "
                                                + (isMacOS ? "Command+Option" : "Ctrl+Alt") + "）"
                                              : "设置完成后请点击上方“写入”按钮保存到当前蓝牙槽位"
                                        font.pointSize: 10; color: "#f56c6c"
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                    }
                                }
                            }
                        }

                        /* 09-05: EC 编码器设置弹窗(三手势各自可选动作) */
                        Popup {
                            id: ecSettingsPopup
                            parent: Overlay.overlay

                            x: Math.max(12, Math.min(parent.width - width - 12, (parent.width - width) / 2))
                            y: Math.max(40, Math.min(parent.height - height - 12, (parent.height - height) / 2))
                            width: 380
                            padding: 14
                            modal: true
                            focus: true
                            closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
                            background: Rectangle { radius: 12; color: "white"; border.color: "#e8e8e8"; border.width: 1 }
                            Overlay.modal: Rectangle { color: "#80000000"; radius: 12 }
                            onClosed: {
                                var ci = keyConfig.captureIndex
                                /* 09-07: 主键 7..9 + 按下三手势 28..30 */
                                if ((ci >= 7 && ci <= 9) || (ci >= 28 && ci <= 32)) keyConfig.cancelCapture()
                                airModeTip.hide()
                            }
                            /* 12-28 对齐网页端 touchpad: EC 任一有效键块是触摸板就显示参数区；
                             * 自定义轨迹仅当当前编辑的「按下」目标(常规 ec_press / 手势 tap/dbl/lng)是触摸板+自定义(6)。 */
                            function anyTouchpadActive() {
                                var _ = refreshKeyTick
                                var rot = [0, 2, 3, 4]
                                for (var i = 0; i < rot.length; i++) {
                                    var rm = ecGestureMap(rot[i])
                                    if (rm && rm.action === "touchpad") return true
                                }
                                if (ecPressMode === 1) {
                                    for (var g = 0; g < 3; g++) {
                                        if (ecPressField(g, "action") === "touchpad") return true
                                    }
                                } else {
                                    var pm = keyConfig.ecPressKey
                                    if (pm && pm.action === "touchpad") return true
                                }
                                return false
                            }
                            function tpParamsVisible() {
                                return keyConfig.hidMode === 1 && anyTouchpadActive()
                            }
                            function tpCustomSelected() {
                                return ecCustomSlots().length > 0
                            }
                            /* 12-28: EC 当前生效块里每个选了「触摸板手势·自定义轨迹(6)」的块
                             * 各有一个独立录制框（profile slot 7..14，参数仍共用 6=EC 卡）。 */
                            function ecCustomSlots() {
                                var _ = refreshKeyTick
                                var list = []
                                function addBlock(block, slot, label) {
                                    if (block && block.action === "touchpad" && (block.keycode || 0) === 6)
                                        list.push({ slot: slot, title: "自定义轨迹（" + label + "）" })
                                }
                                function addPress(g, slot, label) {
                                    if (ecPressField(g, "action") === "touchpad"
                                        && (ecPressField(g, "keycode") || 0) === 6)
                                        list.push({ slot: slot, title: "自定义轨迹（" + label + "）" })
                                }
                                if (ecPressMode === 1) {
                                    addBlock(ecGestureMap(0), 7, ecRowLabel(0))       /* 常规滚动上 */
                                    addBlock(ecGestureMap(3), 8, ecRowLabel(3))       /* 按压滚动上 */
                                    addPress(0, 12, "按下·单击")
                                    addPress(1, 13, "按下·双击")
                                    addPress(2, 14, "按下·长按")
                                    addBlock(ecGestureMap(4), 10, ecRowLabel(4))      /* 按压滚动下 */
                                    addBlock(ecGestureMap(2), 11, ecRowLabel(2))      /* 常规滚动下 */
                                } else {
                                    addBlock(ecGestureMap(0), 7, ecRowLabel(0))       /* 旋转 上 */
                                    addBlock(keyConfig.ecPressKey, 9, ecRowLabel(1))  /* 按下 */
                                    addBlock(ecGestureMap(2), 11, ecRowLabel(2))      /* 旋转 下 */
                                }
                                return list
                            }

                            /* 09-06: 两级选择 —— 动作大类 + 鼠标类细分触发
                             * (示意图风格: 动作类型下拉 + 具体触发下拉 + 键盘捕获设置) */
                            property var typeModel: [
                                { label: "鼠标",     v: "mouse" },
                                { label: "键盘", v: "keyboard" },
                                { label: "多媒体",   v: "multimedia" },
                                { label: "无动作",   v: "none" }
                            ]
                            property var mouseTriggerModel: [
                                { label: "空中鼠标", v: "airmouse" },
                                { label: "滚轮上", v: "wheel_up" },
                                { label: "滚轮下", v: "wheel_down" },
                                { label: "左键",   v: "mouse_left" },
                                { label: "右键",   v: "mouse_right" },
                                { label: "中键",   v: "mouse_middle" }
                            ]
                            property var mmModel: [
                                { label: "音量+", v: 0xE9 },
                                { label: "音量-", v: 0xEA },
                                { label: "静音",   v: 0xE2 },
                                { label: "播放/暂停", v: 0xCD },
                                { label: "停止",   v: 0xB7 },
                                { label: "上一曲", v: 0xB6 },
                                { label: "下一曲", v: 0xB5 }
                            ]

                            /* 09-07: EC 按下 模式+三手势 UI 状态(数据层待对接) —— alias 到根, 与按键卡共享 */
                            property alias ecPressMode: root.ecPressMode
                            property alias ecPressGesture: root.ecPressGesture

                            ColumnLayout {
                                width: parent.width
                                spacing: 10

                                RowLayout {
                                    Layout.fillWidth: true
                                    Text { text: "EC 编码器"; font.pointSize: 16; font.bold: true; color: "#222" }
                                    Item { Layout.fillWidth: true }
                                    /* 10-05: 「模式」从「按下」行移到标题行(用户要求, 与网页端一致) ——
                                     * 下拉本体就是原来那个 ecPressModeCombo, 原样搬过来(去掉 visible 限制)。 */
                                    Text { text: "模式"; font.pointSize: 11; color: "#666"; Layout.alignment: Qt.AlignVCenter }
                                    ComboBox {
                                        id: ecPressModeCombo
                                        Layout.preferredWidth: 96
                                        Layout.preferredHeight: 26
                                        Layout.alignment: Qt.AlignVCenter
                                        focusPolicy: Qt.NoFocus
                                        font.pointSize: 10
                                        model: [
                                            { label: "常规模式", v: 0 },
                                            { label: "手势模式", v: 1 }
                                        ]
                                        textRole: "label"
                                        currentIndex: ecSettingsPopup.ecPressMode
                                        onActivated: {
                                            var v = model[currentIndex].v
                                            /* 09-07: 模式【显式落盘】(ec_mode) —— 手势配置存而不用,
                                             * 切换不清空: 切回手势模式原样恢复。 */
                                            keyConfig.setEcPressKeyMode(v)
                                            ecSettingsPopup.ecPressMode = v
                                            if (v === 0) {
                                                /* 常规模式: 取消按下三手势进行中的捕获(28..30), 以及
                                                 * 按压滚动两行(31/32 —— 该两行随即隐藏); 编辑回落单击 */
                                                var ci = keyConfig.captureIndex
                                                if ((ci >= 28 && ci <= 30) || ci === 31 || ci === 32)
                                                    keyConfig.cancelCapture()
                                                ecSettingsPopup.ecPressGesture = 0
                                            }
                                            refreshKeyTick++
                                            syncEcCombos()
                                        }
                                        background: Rectangle {
                                            implicitWidth: 96; implicitHeight: 26
                                            radius: 6; color: "white"
                                            border.color: ecPressModeCombo.hovered || ecPressModeCombo.popup.visible ? "#07c160" : "#d0e0d8"
                                            border.width: 1
                                        }
                                        contentItem: Text {
                                            leftPadding: 8; rightPadding: 18
                                            text: ecPressModeCombo.displayText
                                            font: ecPressModeCombo.font; color: "#333"
                                            verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight
                                        }
                                        indicator: Canvas {
                                            x: ecPressModeCombo.width - width - 8
                                            y: ecPressModeCombo.height / 2 - height / 2
                                            width: 8; height: 5; contextType: "2d"
                                            onPaint: {
                                                var ctx = getContext("2d"); ctx.reset()
                                                ctx.moveTo(0, 0); ctx.lineTo(width, 0); ctx.lineTo(width / 2, height)
                                                ctx.closePath(); ctx.fillStyle = "#07c160"; ctx.fill()
                                            }
                                        }
                                        popup: Popup {
                                            y: ecPressModeCombo.height + 4
                                            x: 0
                                            width: ecPressModeCombo.width
                                            padding: 3
                                            implicitHeight: 26 * ecPressModeCombo.model.length + 6
                                            background: Rectangle { radius: 6; color: "white"; border.color: "#e0e0e0"; border.width: 1 }
                                            contentItem: ListView {
                                                clip: true
                                                implicitHeight: 26 * ecPressModeCombo.model.length
                                                model: ecPressModeCombo.delegateModel
                                                currentIndex: ecPressModeCombo.highlightedIndex
                                                delegate: ItemDelegate {
                                                    width: ListView.view.width
                                                    height: 26
                                                    highlighted: ListView.isCurrentItem
                                                    hoverEnabled: true
                                                    onClicked: ecPressModeCombo.activated(index)
                                                    contentItem: Text {
                                                        text: ecPressModeCombo.model[index].label
                                                        color: parent.highlighted ? "#07c160" : "#333"
                                                        font: ecPressModeCombo.font
                                                        verticalAlignment: Text.AlignVCenter
                                                        elide: Text.ElideRight
                                                        leftPadding: 8
                                                    }
                                                    background: Rectangle {
                                                        color: parent.highlighted ? "#e6f5ec" : (parent.hovered ? "#f4f9f6" : "transparent")
                                                        radius: 5
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    Rectangle { width: 28; height: 28; radius: 14; color: "#f0f0f0"
                                        Text { anchors.centerIn: parent; text: "×"; font.pointSize: 16; color: "#222" }
                                        MouseArea { anchors.fill: parent; onClicked: ecSettingsPopup.close() }
                                    }
                                }

ScrollView {
    id: ecScroll
    Layout.fillWidth: true
    Layout.preferredHeight: Math.min(ecRowsCol.implicitHeight + 12, 500)
    contentWidth: availableWidth
    contentHeight: ecRowsCol.implicitHeight
    clip: true
    ScrollBar.vertical: ScrollBar { policy: ScrollBar.AlwaysOff }

    ColumnLayout {
        id: ecRowsCol
        width: ecScroll.availableWidth
        spacing: 0   /* 10-04: 行间距改由每行 Layout.topMargin 控制, 以支持手势模式的分组面板 */
                                    Repeater {
                                        id: ecRowRepeater
                                        /* 10-04: 行模型固定 5 条。手势模式显示"常规滚动上 / 按压滚动上 /
                                         * 按下 / 常规滚动下 / 按压滚动下"(参考图); 常规模式隐藏 3/4 两行
                                         * (ColumnLayout 自动跳过不可见项), 仍是原"旋转上 / 按下 / 旋转下"
                                         * 三行、原样式, 完全不受影响。
                                         * grp = 分组号: 手势模式下同组相邻行合并成一块圆角面板
                                         * (0=上组 1=按下 2=下组)。
                                         * ⚠️ label 仅作标注; 行标题实际由 ecRowLabel(g) 按模式计算。 */
                                        /* 12-23: 下行组顺序按用户要求调换为「按压滚动下」在前、「常规滚动下」在后 */
                                        model: [
                                            { label: "旋转 上",    g: 0, cap: 7,  grp: 0 },
                                            { label: "按压滚动上", g: 3, cap: 31, grp: 0 },
                                            { label: "按下",       g: 1, cap: 8,  grp: 1 },
                                            { label: "按压滚动下", g: 4, cap: 32, grp: 2 },
                                            { label: "旋转 下",    g: 2, cap: 9,  grp: 2 }
                                        ]
                                        delegate: ColumnLayout {
                                            id: ecRow
                                            width: parent.width
                                            spacing: 6

                                            property int gesture: modelData.g
                                            property int captureIdx: modelData.cap
                                            /* 10-04: 按压滚动上/下 两行仅手势模式显示 —— 常规模式保持
                                             * 原"旋转上/按下/旋转下"三行 UI 与样式完全不变。 */
                                            property bool scrollPressRow: gesture === 3 || gesture === 4
                                            visible: scrollPressRow ? (ecSettingsPopup.ecPressMode === 1) : true
                                            /* 10-04: 手势模式下面板分组(参考图: 上行组 / 按下 / 下行组)。
                                             * grpTop=组首(保留上圆角) grpBottom=组尾(保留下圆角),
                                             * 组内相接边圆角归零 -> 视觉合并为一块。 */
                                            property bool ecPanelMerge: ecSettingsPopup.ecPressMode === 1
                                            /* 12-23: 下行组顺序调换后同步调整组首/组尾：上组 g0→g3，按下 g1，下组 g4→g2 */
                                            property bool grpTop: !ecPanelMerge || gesture === 0 || gesture === 1 || gesture === 4
                                            property bool grpBottom: !ecPanelMerge || gesture === 3 || gesture === 1 || gesture === 2
                                            /* 组间距: ecRowsCol.spacing 置 0, 由跨组行的 topMargin 提供 8px */
                                            Layout.topMargin: (index > 0 &&
                                                               modelData.grp !== ecRowRepeater.model[index - 1].grp) ? 8 : 0
                                            /* 09-07: 当前行编辑目标是否为"EC 按下手势块"(单击/双击/长按 之一)。
                                             * 仅按下行(gesture===1)且处于手势模式时成立 —— 动作行/捕获/多媒体
                                             * 全部路由到 ecPressGesture 对应的 tap_/dbl_/lng_ 独立字段;
                                             * 否则照旧编辑 ec_cw/ec_press/ec_ccw 主键。 */
                                            property bool editingEcGesture: gesture === 1 && ecPressModeGesture
                                            /* 当前编辑目标语义值(action+keycode -> mouse_left/wheel_up/airmouse...) */
                                            function ecCurActionValue() {
                                                if (editingEcGesture)
                                                    return ecPressGestureActionValue(ecSettingsPopup.ecPressGesture)
                                                return ecActionValue(gesture)
                                            }
                                            /* 当前编辑目标键盘 keycode */
                                            function ecCurKeycode() {
                                                if (editingEcGesture)
                                                    return ecPressField(ecSettingsPopup.ecPressGesture, "keycode") || 0
                                                var m = ecGestureMap(gesture)
                                                return m ? (m.keycode || 0) : 0
                                            }

                                            /* 12-23: 手势模式「长按=空中鼠标」→ 同上固定为按住语义 */
                                                        property bool ecAirFixedHold: editingEcGesture && ecSettingsPopup.ecPressGesture === 2 && ecCurActionValue() === "airmouse"
                                                        /* 09-06: 两级选择 —— 动作大类下拉 + 鼠标细分触发同步 */
                                            function syncCombo() {
                                                var av = ecCurActionValue()
                                                var cat = (av === "wheel_up" || av === "wheel_down" || av === "mouse_left" || av === "mouse_right" || av === "mouse_middle" || av === "airmouse") ? "mouse" : av
                                                var tm = ecTypeCombo.model
                                                for (var i = 0; i < tm.length; i++) {
                                                    if (tm[i].v === cat) { ecTypeCombo.currentIndex = i; break }
                                                }
                                                var mm = ecTriggerCombo.model
                                                for (var j = 0; j < mm.length; j++) {
                                                    if (mm[j].v === av) { ecTriggerCombo.currentIndex = j; break }
                                                }
                                                var mk = ecCurKeycode()
                                                var mmm = ecMmCombo.model
                                                for (var k = 0; k < mmm.length; k++) {
                                                    if (mmm[k].v === mk) { ecMmCombo.currentIndex = k; break }
                                                }
                                                var tpm = ecTpCombo.model
                                                for (var t = 0; t < tpm.length; t++) {
                                                    if (tpm[t].v === mk) { ecTpCombo.currentIndex = t; break }
                                                }
                                            }

                                            /* 09-06: 分组背景矩形 —— 三手势各自成块区分
                                             * 10-04: 手势模式下同组相邻行合并(组内相接边不圆角) */
                                            Rectangle {
                                                Layout.fillWidth: true
                                                /* 10-05: 「按下」行原本写死 196/102 —— 那是按"含模式下拉"的内容算的。
                                                 * 模式下拉已移到标题行 ⇒ 改按**内容实测**定高, 否则会多出约 50px 空白
                                                 * (用户反馈"间距太宽")。非「按下」行仍用 46。 */
                                                Layout.preferredHeight: gesture === 1 ? (ecPressRowInner.implicitHeight + 20) : 46
                                                topLeftRadius: grpTop ? 8 : 0
                                                topRightRadius: grpTop ? 8 : 0
                                                bottomLeftRadius: grpBottom ? 8 : 0
                                                bottomRightRadius: grpBottom ? 8 : 0
                                                color: "#f4f7f5"
                                                border.color: "#e3eae5"
                                                border.width: 1

                                                ColumnLayout {
                                                    id: ecPressRowInner   /* 10-05: 外层 Rectangle 按本布局的 implicitHeight 定高 */
                                                    anchors.fill: parent
                                                    anchors.margins: 10
                                                    spacing: 8

                                                    /* 10-05: 「模式」已移到标题行(用户要求); 本行只剩分组标题。 */
                                                    RowLayout {
                                                        visible: gesture === 1
                                                        Layout.fillWidth: true
                                                        spacing: 6
                                                        Text { text: "按下"; font.pointSize: 13; font.bold: true; color: "#333" }
                                                    }

                                                    /* 09-07: 按下手势 模式=手势时 显示单击/双击/长按 三卡片(图2样式: 高 56 双行) */
                                                    RowLayout {
                                                        visible: gesture === 1 && ecSettingsPopup.ecPressMode === 1
                                                        Layout.fillWidth: true
                                                        spacing: 6
                                                        Repeater {
                                                            model: [
                                                                { label: "单击", g: 0 },
                                                                { label: "双击", g: 1 },
                                                                { label: "长按", g: 2 }
                                                            ]
                                                            delegate: Rectangle {
                                                                Layout.fillWidth: true
                                                                height: 56
                                                                radius: 8
                                                                color: ecSettingsPopup.ecPressGesture === modelData.g ? "#e6f5ec" : "#f7f9f8"
                                                                border.color: ecSettingsPopup.ecPressGesture === modelData.g ? "#07c160" : "#e3eae5"
                                                                border.width: 1
                                                                ColumnLayout {
                                                                    anchors.fill: parent
                                                                    anchors.margins: 4
                                                                    spacing: 0
                                                                    Text {
                                                                        Layout.alignment: Qt.AlignHCenter
                                                                        text: modelData.label
                                                                        font.pointSize: 12
                                                                        font.bold: ecSettingsPopup.ecPressGesture === modelData.g
                                                                        color: ecSettingsPopup.ecPressGesture === modelData.g ? "#07c160" : "#444"
                                                                    }
                                                                    Text {
                                                                        Layout.alignment: Qt.AlignHCenter
                                                                        Layout.topMargin: 2
                                                                        text: {
                                                                            var _ = refreshKeyTick
                                                                            return ecPressGestureStatusText(modelData.g)
                                                                        }
                                                                        font.pointSize: 10
                                                                        color: ecSettingsPopup.ecPressGesture === modelData.g ? "#07c160" : "#999"
                                                                        Layout.fillWidth: true
                                                                        horizontalAlignment: Text.AlignHCenter
                                                                        elide: Text.ElideRight
                                                                    }
                                                                }
                                                                MouseArea {
                                                                    anchors.fill: parent
                                                                    onClicked: {
                                                                        ecSettingsPopup.ecPressGesture = modelData.g
                                                                        /* 编辑目标切到该手势, 动作行下拉同步到它的实际配置 */
                                                                        syncEcCombos()
                                                                    }
                                                                }
                                                            }
                                                        }
                                                    }


                                                    /* 09-07: 动作行 */
                                                    RowLayout {
                                                        Layout.fillWidth: true
                                                        Text {
                                                            text: gesture === 1 ? (editingEcGesture ? ["单击", "双击", "长按"][ecSettingsPopup.ecPressGesture] : "动作") : ecRowLabel(gesture)
                                                            font.pointSize: gesture === 1 ? 13 : 12
                                                            font.bold: true
                                                            color: "#333"
                                                            /* 10-04: 手势模式行标题较长("常规滚动上"/"按压滚动上"), 加宽标签列 */
                                                            Layout.preferredWidth: gesture === 1 ? 50 : (ecSettingsPopup.ecPressMode === 1 ? 66 : 46)
                                                        }
                                                Item { Layout.fillWidth: true }   /* 09-06: 控件组右对齐 */

                                                /* 动作大类: 鼠标 / 键盘组合 / 多媒体 / 无动作 */
                                                ComboBox {
                                                    id: ecTypeCombo
                                                    Layout.preferredWidth: 112
                                                    Layout.preferredHeight: 30
                                                    Layout.alignment: Qt.AlignVCenter
                                                    focusPolicy: Qt.NoFocus
                                                    font.pointSize: 10
                                                    model: actionTypeModelWithTouchpad(ecSettingsPopup.typeModel)
                                                    textRole: "label"
                                                    onActivated: {
                                                        var v = model[currentIndex].v
                                                        /* 09-07: 手势模式按下行 -> 编辑目标是 ecPressGesture 手势块 */
                                                        var eg = editingEcGesture ? ecSettingsPopup.ecPressGesture : -1
                                                        if (v === "mouse") {
                                                            var cur = ecCurActionValue()
                                                            var curIsMouse = (cur === "wheel_up" || cur === "wheel_down" || cur === "mouse_left" || cur === "mouse_right" || cur === "mouse_middle")
                                                            if (eg >= 0) {
                                                                keyConfig.setEcPressGestureAction(eg, "mouse")
                                                                if (curIsMouse) keyConfig.setEcPressGestureKeycode(eg, ecMouseKc(cur))
                                                            } else {
                                                                keyConfig.setEcKeyAction(gesture, curIsMouse ? cur : "mouse_left")
                                                            }
                                                            /* 同步触发细分下拉到当前 mouse 值 */
                                                            var mm = ecTriggerCombo.model
                                                            var av2 = ecCurActionValue()
                                                            for (var j = 0; j < mm.length; j++) {
                                                                if (mm[j].v === av2) { ecTriggerCombo.currentIndex = j; break }
                                                            }
                                                        } else if (v === "keyboard") {
                                                            if (eg >= 0) keyConfig.setEcPressGestureAction(eg, "keyboard")
                                                            else keyConfig.setEcKeyAction(gesture, "keyboard")
                                                            refreshKeyTick++
                                                        } else if (v === "multimedia") {
                                                            var mmm = ecMmCombo.model
                                                            var mk2 = ecCurKeycode()
                                                            var found = -1
                                                            for (var l = 0; l < mmm.length; l++) {
                                                                if (mmm[l].v === mk2) { found = l; break }
                                                            }
                                                            if (found < 0) found = 0
                                                            ecMmCombo.currentIndex = found
                                                            if (eg >= 0) keyConfig.setEcPressGestureMultimedia(eg, mmm[found].v)
                                                            else keyConfig.setEcKeyMultimedia(gesture, mmm[found].v)
                                                            refreshKeyTick++
                                                        } else {
                                                            if (eg >= 0) keyConfig.setEcPressGestureAction(eg, v)
                                                            else keyConfig.setEcKeyAction(gesture, v)
                                                            if (v === "touchpad") syncEcCombos()
                                                        }
                                                        refreshKeyTick++
                                                    }

                                                /* 样式与 sleepMinCombo / lKeyActionCombo 同一设计语言 */
                                                background: Rectangle {
                                                    implicitWidth: 150
                                                    implicitHeight: 30
                                                    radius: 8
                                                    color: "white"
                                                    border.color: ecTypeCombo.hovered || ecTypeCombo.popup.visible ? "#07c160" : "#d0e0d8"
                                                    border.width: 1
                                                }
                                                contentItem: Text {
                                                    leftPadding: 8
                                                    rightPadding: 22
                                                    text: ecTypeCombo.displayText
                                                    font: ecTypeCombo.font
                                                    color: "#333"
                                                    verticalAlignment: Text.AlignVCenter
                                                    elide: Text.ElideRight
                                                }
                                                indicator: Canvas {
                                                    x: ecTypeCombo.width - width - 9
                                                    y: ecTypeCombo.height / 2 - height / 2
                                                    width: 9; height: 5
                                                    contextType: "2d"
                                                    onPaint: {
                                                        var ctx = getContext("2d")
                                                        ctx.reset()
                                                        ctx.moveTo(0, 0)
                                                        ctx.lineTo(width, 0)
                                                        ctx.lineTo(width / 2, height)
                                                        ctx.closePath()
                                                        ctx.fillStyle = "#07c160"
                                                        ctx.fill()
                                                    }
                                                }
                                                popup: Popup {
                                                    y: ecTypeCombo.height + 4
                                                    width: ecTypeCombo.width
                                                    padding: 3
                                                    implicitHeight: 30 * ecTypeCombo.model.length + 6
                                                    background: Rectangle { radius: 8; color: "white"; border.color: "#e0e0e0"; border.width: 1 }
                                                    contentItem: ListView {
                                                        clip: true
                                                        implicitHeight: 30 * ecTypeCombo.model.length
                                                        model: ecTypeCombo.delegateModel
                                                        currentIndex: ecTypeCombo.highlightedIndex
                                                        delegate: ItemDelegate {
                                                            width: ListView.view.width
                                                            height: 30
                                                            highlighted: ListView.isCurrentItem
                                                            hoverEnabled: true
                                                            onClicked: ecTypeCombo.activated(index)
                                                            contentItem: Text {
                                                                text: ecTypeCombo.model[index].label
                                                                color: parent.highlighted ? "#07c160" : "#333"
                                                                font: ecTypeCombo.font
                                                                verticalAlignment: Text.AlignVCenter
                                                                elide: Text.ElideRight
                                                                leftPadding: 6
                                                            }
                                                            background: Rectangle {
                                                                color: parent.highlighted ? "#e6f5ec" : (parent.hovered ? "#f4f9f6" : "transparent")
                                                                radius: 6
                                                            }
                                                        }
                                                    }
                                                }
                                            }

                                            /* 09-06: 具体触发区 —— 鼠标大类显示细分下拉; 键盘组合显示当前快捷键 */
                                            Item {
                                                Layout.preferredWidth: 112
                                                Layout.preferredHeight: 30
                                                Layout.alignment: Qt.AlignVCenter

                                                ComboBox {
                                                    id: ecTriggerCombo
                                                    anchors.fill: parent
                                                    focusPolicy: Qt.NoFocus
                                                    font.pointSize: 10
                                                    model: ecSettingsPopup.mouseTriggerModel
                                                    textRole: "label"
                                                    visible: ecTypeCombo.currentIndex === 0
                                                    onActivated: {
                                                        var v = model[currentIndex].v
                                                        var eg = editingEcGesture ? ecSettingsPopup.ecPressGesture : -1
                                                        if (eg >= 0) {
                                                            /* 手势块: 空中鼠标是独立 action; 其余细分走 mouse+keycode */
                                                            if (v === "airmouse")
                                                                keyConfig.setEcPressGestureAction(eg, "airmouse")
                                                            else {
                                                                keyConfig.setEcPressGestureAction(eg, "mouse")
                                                                keyConfig.setEcPressGestureKeycode(eg, ecMouseKc(v))
                                                            }
                                                        } else {
                                                            keyConfig.setEcKeyAction(gesture, v)
                                                        }
                                                        refreshKeyTick++
                                                    }
                                                    background: Rectangle {
                                                        implicitHeight: 30
                                                        radius: 8
                                                        color: "white"
                                                        border.color: ecTriggerCombo.hovered || ecTriggerCombo.popup.visible ? "#07c160" : "#d0e0d8"
                                                        border.width: 1
                                                    }
                                                    contentItem: Text {
                                                        leftPadding: 8
                                                        rightPadding: 22
                                                        text: ecTriggerCombo.displayText
                                                        font: ecTriggerCombo.font
                                                        color: "#333"
                                                        verticalAlignment: Text.AlignVCenter
                                                        elide: Text.ElideRight
                                                    }
                                                    indicator: Canvas {
                                                        x: ecTriggerCombo.width - width - 9
                                                        y: ecTriggerCombo.height / 2 - height / 2
                                                        width: 9; height: 5
                                                        contextType: "2d"
                                                        onPaint: {
                                                            var ctx = getContext("2d")
                                                            ctx.reset()
                                                            ctx.moveTo(0, 0)
                                                            ctx.lineTo(width, 0)
                                                            ctx.lineTo(width / 2, height)
                                                            ctx.closePath()
                                                            ctx.fillStyle = "#07c160"
                                                            ctx.fill()
                                                        }
                                                    }
                                                    popup: Popup {
                                                        y: ecTriggerCombo.height + 4
                                                        width: ecTriggerCombo.width
                                                        padding: 3
                                                        implicitHeight: 30 * ecTriggerCombo.model.length + 6
                                                        background: Rectangle { radius: 8; color: "white"; border.color: "#e0e0e0"; border.width: 1 }
                                                        contentItem: ListView {
                                                            clip: true
                                                            implicitHeight: 30 * ecTriggerCombo.model.length
                                                            model: ecTriggerCombo.delegateModel
                                                            currentIndex: ecTriggerCombo.highlightedIndex
                                                            delegate: ItemDelegate {
                                                                width: ListView.view.width
                                                                height: 30
                                                                highlighted: ListView.isCurrentItem
                                                                hoverEnabled: true
                                                                onClicked: ecTriggerCombo.activated(index)
                                                                contentItem: Text {
                                                                    text: ecTriggerCombo.model[index].label
                                                                    color: parent.highlighted ? "#07c160" : "#333"
                                                                    font: ecTriggerCombo.font
                                                                    verticalAlignment: Text.AlignVCenter
                                                                    elide: Text.ElideRight
                                                                    leftPadding: 6
                                                                }
                                                                background: Rectangle {
                                                                    color: parent.highlighted ? "#e6f5ec" : (parent.hovered ? "#f4f9f6" : "transparent")
                                                                    radius: 6
                                                                }
                                                            }
                                                        }
                                                    }
                                                }

                                                /* 触摸板手势: 下拉选择具体手势 */
                                                ComboBox {
                                                    id: ecTpCombo
                                                    anchors.fill: parent
                                                    focusPolicy: Qt.NoFocus
                                                    font.pointSize: 10
                                                    model: root.tpGestureModel
                                                    textRole: "label"
                                                    visible: ecTypeCombo.currentIndex === 4
                                                    onActivated: {
                                                        var eg = editingEcGesture ? ecSettingsPopup.ecPressGesture : -1
                                                        if (eg >= 0) {
                                                            keyConfig.setEcPressGestureAction(eg, "touchpad")
                                                            keyConfig.setEcPressGestureKeycode(eg, model[currentIndex].v)
                                                        } else {
                                                            keyConfig.setEcKeyTouchpad(gesture, model[currentIndex].v)
                                                        }
                                                        refreshKeyTick++
                                                    }
                                                    background: Rectangle {
                                                        implicitHeight: 30; radius: 8; color: "white"
                                                        border.color: ecTpCombo.hovered || ecTpCombo.popup.visible ? "#07c160" : "#d0e0d8"
                                                        border.width: 1
                                                    }
                                                    contentItem: Text {
                                                        leftPadding: 8; rightPadding: 22
                                                        text: ecTpCombo.displayText; font: ecTpCombo.font
                                                        color: "#333"; verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight
                                                    }
                                                    indicator: Canvas {
                                                        x: ecTpCombo.width - width - 9
                                                        y: ecTpCombo.height / 2 - height / 2
                                                        width: 9; height: 5; contextType: "2d"
                                                        onPaint: {
                                                            var ctx = getContext("2d"); ctx.reset()
                                                            ctx.moveTo(0, 0); ctx.lineTo(width, 0); ctx.lineTo(width / 2, height)
                                                            ctx.closePath(); ctx.fillStyle = "#07c160"; ctx.fill()
                                                        }
                                                    }
                                                    popup: Popup {
                                                        y: ecTpCombo.height + 4
                                                        width: ecTpCombo.width
                                                        padding: 3
                                                        implicitHeight: 30 * ecTpCombo.model.length + 6
                                                        background: Rectangle { radius: 8; color: "white"; border.color: "#e0e0e0"; border.width: 1 }
                                                        contentItem: ListView {
                                                            clip: true
                                                            implicitHeight: 30 * ecTpCombo.model.length
                                                            model: ecTpCombo.delegateModel
                                                            currentIndex: ecTpCombo.highlightedIndex
                                                            delegate: ItemDelegate {
                                                                width: ListView.view.width; height: 30
                                                                highlighted: ListView.isCurrentItem; hoverEnabled: true
                                                                onClicked: ecTpCombo.activated(index)
                                                                contentItem: Text {
                                                                    text: ecTpCombo.model[index].label
                                                                    color: parent.highlighted ? "#07c160" : "#333"
                                                                    font: ecTpCombo.font; verticalAlignment: Text.AlignVCenter
                                                                    elide: Text.ElideRight; leftPadding: 6
                                                                }
                                                                background: Rectangle {
                                                                    color: parent.highlighted ? "#e6f5ec" : (parent.hovered ? "#f4f9f6" : "transparent")
                                                                    radius: 6
                                                                }
                                                            }
                                                        }
                                                    }
                                                }

                                                /* 多媒体: 下拉选择具体多媒体键 */
                                                ComboBox {
                                                    id: ecMmCombo
                                                    anchors.fill: parent
                                                    focusPolicy: Qt.NoFocus
                                                    font.pointSize: 10
                                                    model: ecSettingsPopup.mmModel
                                                    textRole: "label"
                                                    visible: ecTypeCombo.currentIndex === 2
                                                    onActivated: {
                                                        var eg = editingEcGesture ? ecSettingsPopup.ecPressGesture : -1
                                                        if (eg >= 0)
                                                            keyConfig.setEcPressGestureMultimedia(eg, model[currentIndex].v)
                                                        else
                                                            keyConfig.setEcKeyMultimedia(gesture, model[currentIndex].v)
                                                        refreshKeyTick++
                                                    }
                                                    background: Rectangle {
                                                        implicitHeight: 30
                                                        radius: 8
                                                        color: "white"
                                                        border.color: ecMmCombo.hovered || ecMmCombo.popup.visible ? "#07c160" : "#d0e0d8"
                                                        border.width: 1
                                                    }
                                                    contentItem: Text {
                                                        leftPadding: 8
                                                        rightPadding: 22
                                                        text: ecMmCombo.displayText
                                                        font: ecMmCombo.font
                                                        color: "#333"
                                                        verticalAlignment: Text.AlignVCenter
                                                        elide: Text.ElideRight
                                                    }
                                                    indicator: Canvas {
                                                        x: ecMmCombo.width - width - 9
                                                        y: ecMmCombo.height / 2 - height / 2
                                                        width: 9; height: 5
                                                        contextType: "2d"
                                                        onPaint: {
                                                            var ctx = getContext("2d")
                                                            ctx.reset()
                                                            ctx.moveTo(0, 0)
                                                            ctx.lineTo(width, 0)
                                                            ctx.lineTo(width / 2, height)
                                                            ctx.closePath()
                                                            ctx.fillStyle = "#07c160"
                                                            ctx.fill()
                                                        }
                                                    }
                                                    popup: Popup {
                                                        y: ecMmCombo.height + 4
                                                        width: ecMmCombo.width
                                                        padding: 3
                                                        implicitHeight: Math.min(30 * ecMmCombo.model.length + 6, 300)
                                                        background: Rectangle { radius: 8; color: "white"; border.color: "#e0e0e0"; border.width: 1 }
                                                        contentItem: ListView {
                                                            clip: true
                                                            implicitHeight: Math.min(30 * ecMmCombo.model.length, 294)
                                                            model: ecMmCombo.delegateModel
                                                            currentIndex: ecMmCombo.highlightedIndex
                                                            delegate: ItemDelegate {
                                                                width: ListView.view.width
                                                                height: 30
                                                                highlighted: ListView.isCurrentItem
                                                                hoverEnabled: true
                                                                onClicked: ecMmCombo.activated(index)
                                                                contentItem: Text {
                                                                    text: ecMmCombo.model[index].label
                                                                    color: parent.highlighted ? "#07c160" : "#333"
                                                                    font: ecMmCombo.font
                                                                    verticalAlignment: Text.AlignVCenter
                                                                    elide: Text.ElideRight
                                                                    leftPadding: 6
                                                                }
                                                                background: Rectangle {
                                                                    color: parent.highlighted ? "#e6f5ec" : (parent.hovered ? "#f4f9f6" : "transparent")
                                                                    radius: 6
                                                                }
                                                            }
                                                        }
                                                    }
                                                }

                                                /* 键盘组合: 点框进入捕获; 捕获中时边框变绿, 文本显示"捕获中…" */
                                                Rectangle {
                                                    id: ecKbBox
                                                    anchors.fill: parent
                                                    visible: ecTypeCombo.currentIndex === 1
                                                    radius: 8
                                                    color: "white"
                                                    property bool hovered: false
                                                    /* 09-07: 手势模式按下行 -> 捕获目标 = 28+ecPressGesture(startEcPressGestureCapture) */
                                                    property int ecCapNow: editingEcGesture ? (28 + ecSettingsPopup.ecPressGesture) : captureIdx
                                                    border.color: (keyConfig.captureIndex === ecKbBox.ecCapNow || ecKbBox.hovered) ? "#07c160" : "#d0e0d8"
                                                    border.width: 1
                                                    Text {
                                                        anchors.verticalCenter: parent.verticalCenter
                                                        leftPadding: 8
                                                        rightPadding: 8
                                                        text: {
                                                            var _ = refreshKeyTick
                                                            if (keyConfig.captureIndex === ecKbBox.ecCapNow) return "捕获中…"
                                                            var mod = 0, kc = 0
                                                            if (editingEcGesture) {
                                                                mod = ecPressField(ecSettingsPopup.ecPressGesture, "modifier") || 0
                                                                kc = ecPressField(ecSettingsPopup.ecPressGesture, "keycode") || 0
                                                            } else {
                                                                var m = ecGestureMap(gesture)
                                                                mod = m ? (m.modifier || 0) : 0
                                                                kc = m ? (m.keycode || 0) : 0
                                                            }
                                                            var t = formatShortcut(mod, kc)
                                                            return t.length > 0 ? t : "未设置"
                                                        }
                                                        font.pointSize: 10
                                                        color: "#333"
                                                        elide: Text.ElideRight
                                                    }
                                                    MouseArea {
                                                        anchors.fill: parent
                                                        hoverEnabled: true
                                                        onEntered: ecKbBox.hovered = true
                                                        onExited: ecKbBox.hovered = false
                                                        onClicked: {
                                                            if (keyConfig.captureIndex === ecKbBox.ecCapNow) {
                                                                keyConfig.cancelCapture()
                                                            } else if (editingEcGesture) {
                                                                keyConfig.startEcPressGestureCapture(ecSettingsPopup.ecPressGesture)
                                                            } else {
                                                                keyConfig.startCapture(captureIdx)
                                                            }
                                                        }
                                                    }
                                                }
                                            }
                                                                                                }   /* 动作行 RowLayout 收尾 */
                                                }   /* 内嵌 ColumnLayout 收尾(09-06) */
                                            }
                                                /* 09-06: 选中"空中鼠标"时的行内设置(全局配置, 与 KEY L1 共用同一份) */
                                            ColumnLayout {
                                                visible: ecCurActionValue() === "airmouse"
                                                Layout.fillWidth: true
                                                spacing: 8

                                                Text { text: "空中鼠标(移动触发方式)"; font.pointSize: 11; font.bold: true; color: "#333"; Layout.leftMargin: 4 }

                                                Text { text: "触发方式"; font.pointSize: 11; color: "#666"; Layout.leftMargin: 4 }
                                                Rectangle {
                                                    visible: parent.parent.ecAirFixedHold
                                                    Layout.fillWidth: true; height: 32; radius: 6
                                                    color: "#e6f5ec"; border.color: "#07c160"; border.width: 1
                                                    Text { anchors.centerIn: parent; text: "按住移动（长按激活）"; font.pointSize: 11; color: "#07c160" }
                                                    MouseArea { anchors.fill: parent; hoverEnabled: true
                                                        onEntered: airModeTip.show(parent, "长按触发：长按到 800ms 激活，按住移动，松开即停")
                                                        onExited: airModeTip.hide() }
                                                }
                                                RowLayout { spacing: 8; Layout.fillWidth: true
                                                    visible: !parent.parent.ecAirFixedHold
                    
                                                    Rectangle { Layout.fillWidth: true; height: 32; radius: 6
                                                        color: keyConfig.airMouseMode === 0 ? "#e6f5ec" : "#f2f3f5"
                                                        border.color: keyConfig.airMouseMode === 0 ? "#07c160" : "transparent"; border.width: 1
                                                        Text { anchors.centerIn: parent; text: "单击切换"; font.pointSize: 11; color: keyConfig.airMouseMode === 0 ? "#07c160" : "#666" }
                                                        MouseArea { anchors.fill: parent; hoverEnabled: true; onClicked: keyConfig.setAirMouseMode(0)
                                                            onEntered: airModeTip.show(parent, "单击切换：按一下开始/停止")
                                                            onExited: airModeTip.hide() }
                                                    }
                                                    Rectangle { Layout.fillWidth: true; height: 32; radius: 6
                                                        color: keyConfig.airMouseMode === 1 ? "#e6f5ec" : "#f2f3f5"
                                                        border.color: keyConfig.airMouseMode === 1 ? "#07c160" : "transparent"; border.width: 1
                                                        Text { anchors.centerIn: parent; text: "按住移动"; font.pointSize: 11; color: keyConfig.airMouseMode === 1 ? "#07c160" : "#666" }
                                                        MouseArea { anchors.fill: parent; hoverEnabled: true; onClicked: keyConfig.setAirMouseMode(1)
                                                            onEntered: airModeTip.show(parent, "按住移动：按住移动，松开即停")
                                                            onExited: airModeTip.hide() }
                                                    }
                                                    Rectangle { Layout.fillWidth: true; height: 32; radius: 6
                                                        color: keyConfig.airMouseMode === 2 ? "#e6f5ec" : "#f2f3f5"
                                                        border.color: keyConfig.airMouseMode === 2 ? "#07c160" : "transparent"; border.width: 1
                                                        Text { anchors.centerIn: parent; text: "短按/长按"; font.pointSize: 11; color: keyConfig.airMouseMode === 2 ? "#07c160" : "#666" }
                                                        MouseArea { anchors.fill: parent; hoverEnabled: true; onClicked: keyConfig.setAirMouseMode(2)
                                                            onEntered: airModeTip.show(parent, "短按/长按：按下开始；短按保持，再短按关闭；长按持续按住，松开结束")
                                                            onExited: airModeTip.hide() }
                                                    }
                                                }
                                                /* 12-21: 触发方式说明悬停气泡 —— 与 C/L 弹窗共用同一个 airModeTip, 避免出现两个气泡 */

                                                Text { text: "灵敏度"; font.pointSize: 11; color: "#666"; Layout.leftMargin: 4 }
                                                RowLayout { spacing: 8; Layout.fillWidth: true
                                                    Rectangle { Layout.fillWidth: true; height: 32; radius: 6
                                                        color: keyConfig.airMouseSpeed === 0 ? "#e6f5ec" : "#f2f3f5"
                                                        border.color: keyConfig.airMouseSpeed === 0 ? "#07c160" : "transparent"; border.width: 1
                                                        Text { anchors.centerIn: parent; text: "慢"; font.pointSize: 11; color: keyConfig.airMouseSpeed === 0 ? "#07c160" : "#666" }
                                                        MouseArea { anchors.fill: parent; onClicked: keyConfig.setAirMouseSpeed(0) }
                                                    }
                                                    Rectangle { Layout.fillWidth: true; height: 32; radius: 6
                                                        color: keyConfig.airMouseSpeed === 1 ? "#e6f5ec" : "#f2f3f5"
                                                        border.color: keyConfig.airMouseSpeed === 1 ? "#07c160" : "transparent"; border.width: 1
                                                        Text { anchors.centerIn: parent; text: "中"; font.pointSize: 11; color: keyConfig.airMouseSpeed === 1 ? "#07c160" : "#666" }
                                                        MouseArea { anchors.fill: parent; onClicked: keyConfig.setAirMouseSpeed(1) }
                                                    }
                                                    Rectangle { Layout.fillWidth: true; height: 32; radius: 6
                                                        color: keyConfig.airMouseSpeed === 2 ? "#e6f5ec" : "#f2f3f5"
                                                        border.color: keyConfig.airMouseSpeed === 2 ? "#07c160" : "transparent"; border.width: 1
                                                        Text { anchors.centerIn: parent; text: "快"; font.pointSize: 11; color: keyConfig.airMouseSpeed === 2 ? "#07c160" : "#666" }
                                                        MouseArea { anchors.fill: parent; onClicked: keyConfig.setAirMouseSpeed(2) }
                                                    }
                                                }
                                            }}
                                                                    }

                                    /* 12-28 对齐网页端：EC 触摸板参数 + 自定义轨迹 */
                                    TpTouchpadSection {
                                        Layout.fillWidth: true
                                        Layout.topMargin: 10
                                        visible: ecSettingsPopup.tpParamsVisible()
                                        card: 6
                                        cardLabel: "EC"
                                        customSlots: ecSettingsPopup.ecCustomSlots()
                                    }
                                }

                                }



                                                                Text {
                                                                    text: "设置完成后请点击上方“写入”按钮保存到当前蓝牙槽位"
                                                                    font.pointSize: 10; color: "#999"
                                                                    Layout.fillWidth: true
                                                                    wrapMode: Text.WordWrap
                                                                }
                                                            }
                                                        }

                                                        /* Status */
                                                        Rectangle {
                                                            id: statusBar
                                                            Layout.fillWidth: true
                                                            /* 12-06: 高度随文字自适应。原来固定 32px + 单行居中，
                                                             * 而升级失败的提示现在有 70 多字（含安全模式说明），
                                                             * 单行会被裁掉/溢出。改成按 Text 的实际需要撑高。 */
                                                            implicitHeight: cfgStatusMsg.length > 0 ? Math.max(32, statusText.implicitHeight + 12) : 0
                                                            height: implicitHeight
                                                            color: "white"
                                                            visible: cfgStatusMsg.length > 0 ? 1 : 0
                                                            Rectangle { anchors.top: parent.top; width: parent.width; height: 1; color: "#e8e8e8" }
                                                            /* 08-27: 失败信息红色显示(原固定绿色, 失败也被当成成功提示) */
                                                            Text {
                                                                id: statusText
                                                                anchors.left: parent.left
                                                                anchors.right: parent.right
                                                                anchors.verticalCenter: parent.verticalCenter
                                                                anchors.leftMargin: 10
                                                                anchors.rightMargin: 10
                                                                text: cfgStatusMsg
                                                                wrapMode: Text.WordWrap
                                                                font.pointSize: 11
                                                                color: cfgStatusError ? "#f56c6c" : "#07c160"
                                                            }
                                                        }

                                                    }

                                                    /* Light Monitor Tab (removed) */

                                                    /* Status Tab - WorkBuddy 运行状态 */
                                                    ScrollView {
                                                        Layout.fillWidth: true
                                                        Layout.fillHeight: true
                                                        ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
                                                        ScrollBar.vertical.policy: ScrollBar.AlwaysOff
                                                        contentWidth: availableWidth

                                                        ColumnLayout {
                                                            id: statusCol
                                                            width: parent.width - 32
                                                            x: 16
                                                            spacing: 16

                                                            /* 12-23: 连接状态卡移除（右上角 Header 已有连接状态/版本/电量，避免重复） */

                                                            /* 12-20 对齐网页端：原「USB 音频模式」开关面板已移走 —— 开关并进顶部操作条的「模式」单选下拉
                                                                 （第 4 项「USB 麦克风」，设备级 0x08，立即生效）；本页不再单独放开关，0x08 的读取/写入仍见 KeyConfigManager。 */

                                                            /* WorkBuddy 运行状态面板 */
                                                            Rectangle {
                                                                Layout.fillWidth: true
                                                                Layout.preferredHeight: wbCol.implicitHeight + 28
                                                                color: "white"; radius: 8
                                                                Rectangle { anchors.fill: parent; anchors.margins: -2; color: "#20e0e0e0"; radius: parent.radius + 2; z: -1 }
                                                                Rectangle { anchors.fill: parent; anchors.margins: -4; color: "#0ce0e0e0"; radius: parent.radius + 4; z: -1 }
                                                                ColumnLayout {
                                                                    id: wbCol
                                                                    anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                                                                    anchors.margins: 14; spacing: 8
                                                                    /* 12-23: 紧凑布局 —— 标题行合并联动开关、状态与当前任务合并一行 */
                                                                    RowLayout { spacing: 10
                                                                        Text { text: "WorkBuddy 运行状态"; font.pointSize: 13; font.bold: true; color: "#333" }
                                                                        Item { Layout.fillWidth: true }
                                                                        Text { text: "联动 VibeKey-F3 灯"; font.pointSize: 11; color: "#888" }
                                                                        Rectangle {
                                                                            width: 44; height: 22; radius: 11
                                                                            color: workbuddyMonitor.deviceLinked ? "#07c160" : "#ccc"
                                                                            Text { anchors.centerIn: parent; text: workbuddyMonitor.deviceLinked ? "开" : "关"; font.pointSize: 9; color: "white" }
                                                                            MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: workbuddyMonitor.setDeviceLinked(!workbuddyMonitor.deviceLinked) }
                                                                        }
                                                                    }

                                                                    RowLayout { spacing: 14
                                                                        Rectangle {
                                                                            id: wbLight
                                                                            Layout.preferredWidth: 40; Layout.preferredHeight: 40; radius: 20
                                                                            property real breathe: 1
                                                                            property real blink: 1
                                                                            opacity: {
                                                if (workbuddyMonitor.status === "await" || workbuddyMonitor.status === "alert") return blink
                                                if (workbuddyMonitor.active) return breathe
                                                return 1
                                            }
                                            color: {
                                                switch (workbuddyMonitor.status) {
                                                    case "busy": return "#f56c6c"
                                                    case "error": return "#f56c6c"
                                                    case "alert": return "#f5222d"
                                                    case "await": return "#faad14"
                                                    case "idle": return "#07c160"
                                                    default: return "#e8e8e8"
                                                }
                                            }
                                            SequentialAnimation on breathe {
                                                loops: Animation.Infinite
                                                running: workbuddyMonitor.active
                                                         && workbuddyMonitor.status !== "await"
                                                         && workbuddyMonitor.status !== "alert"
                                                NumberAnimation { from: 1.0; to: 0.45; duration: 700 }
                                                NumberAnimation { from: 0.45; to: 1.0; duration: 700 }
                                            }
                                            SequentialAnimation on blink {
                                                loops: Animation.Infinite
                                                running: workbuddyMonitor.status === "await"
                                                         || workbuddyMonitor.status === "alert"
                                                NumberAnimation { from: 1.0; to: 0.15; duration: 350 }
                                                NumberAnimation { from: 0.15; to: 1.0; duration: 350 }
                                            }
                                        }
                                                                            ColumnLayout { spacing: 1
                                                                            Text {
                                                                                text: {
                                                                                    switch (workbuddyMonitor.status) {
                                                                                        case "busy": return "工作中"
                                                                                        case "error": return "出错"
                                                                                        case "alert": return "等待高风险确认"
                                                                                        case "await": return "等待审批/输入"
                                                                                        case "idle": return "空闲"
                                                                                        default: return "未知"
                                                                                    }
                                                                                }
                                                                                font.pointSize: 14; font.bold: true
                                                                                color: workbuddyMonitor.status === "alert" ? "#f5222d"
                                                                                     : (workbuddyMonitor.status === "await" ? "#faad14" : "#333")
                                                                            }
                                                                            Text {
                                                                                text: workbuddyMonitor.status === "alert" ? "WorkBuddy 正在等待你确认高风险操作"
                                                                                     : (workbuddyMonitor.status === "await" ? "WorkBuddy 正在等待你的选择"
                                                                                     : (workbuddyMonitor.active ? "WorkBuddy 正在运行任务" : "当前无运行任务"))
                                                                                font.pointSize: 10; color: "#999"
                                                                            }
                                                                        }
                                        Item { Layout.fillWidth: true }
                                        /* 12-23: 当前任务并入状态行右侧，省掉一整行高度 */
                                        RowLayout { spacing: 6
                                            Text { text: "当前任务"; font.pointSize: 11; color: "#999" }
                                            Text {
                                                Layout.preferredWidth: Math.min(implicitWidth, 240)
                                                maximumLineCount: 1; elide: Text.ElideRight
                                                text: workbuddyMonitor.taskName ? workbuddyMonitor.taskName : "—"
                                                font.pointSize: 11; color: "#333"
                                            }
                                        }
                                    }

/* ★ 12-19 新增：按状态配置联动灯（简化版：每个状态最多选一盏目标灯）
                                       状态(idle/busy/await/alert/error) 各选一个目标灯：不配置 / LED / C1 / C2 / C3；
                                       选中后配置该灯的变化：亮起 / 熄灭 / 切换(进入该状态时翻转一次)；
                                       亮起/切换可配颜色与亮度（LED 选黄/绿/红/蓝，C1..C3 选颜色 + 1~30% 亮度）。
                                       未配置的状态、未选中的灯保持现有联动行为。配置由 workbuddyMonitor 持久化。 */
                                    Rectangle {
                                        id: linkCfgPanel
                                        Layout.fillWidth: true
                                        Layout.preferredHeight: linkCfgCol.implicitHeight + 16
                                        color: "#fafafa"; radius: 6
                                        border.color: "#ececec"; border.width: 1

                                        property bool expanded: false
                                        property var statusList: [
                                            { key: "idle",  label: "空闲",         legacy: "现有：绿灯常亮" },
                                            { key: "busy",  label: "忙碌",         legacy: "现有：黄灯常亮" },
                                            { key: "await", label: "等待审批/输入", legacy: "现有：黄灯闪烁" },
                                            { key: "alert", label: "高风险确认",   legacy: "现有：红灯闪烁" },
                                            { key: "error", label: "出错",         legacy: "现有：红灯常亮" }
                                        ]
                                        readonly property var targetList: [
                                            { key: "",    label: "默认", width: 52 },
                                            { key: "LED", label: "LED",   width: 40 },
                                            { key: "C1",  label: "C1",    width: 36 },
                                            { key: "C2",  label: "C2",    width: 36 },
                                            { key: "C3",  label: "C3",    width: 36 }
                                        ]
                                        readonly property var actionList: [
                                            { key: "on",     label: "亮起" },
                                            { key: "off",    label: "熄灭" },
                                            { key: "toggle", label: "切换" }
                                        ]
                                        readonly property var colorPresets: [0xFF0000, 0x00FF00, 0x0000FF, 0xFFFF00,
                                                                             0xFF00FF, 0x00FFFF, 0xFFFFFF, 0xFF8000]
                                        readonly property var ledColors: [
                                            { state: 1, label: "黄", color: "#FFAA00" },
                                            { state: 2, label: "绿", color: "#00C853" },
                                            { state: 3, label: "红", color: "#FF0000" },
                                            { state: 4, label: "蓝", color: "#0080FF" }
                                        ]
                                        readonly property int hwCap: keyConfig.ledBrightnessHardwareCap()
                                        readonly property int hwMin: 1

                                        function cfgOf(st) {
                                            var list = workbuddyMonitor.linkConfigs
                                            for (var i = 0; i < list.length; ++i) {
                                                if (list[i].status === st) return list[i]
                                            }
                                            return null
                                        }
                                        function lightOf(st) { var c = cfgOf(st); return c ? c.light : "" }
                                        function actionOf(st) { var c = cfgOf(st); return c ? c.action : "inherit" }
                                        function colorOf(st, lt) {
                                            var c = cfgOf(st)
                                            if (c && c.light === lt && lt !== "LED" && lt !== "") return c.color
                                            return workbuddyMonitor.linkRgbDefaultColor(lt)
                                        }
                                        function briOf(st) {
                                            var c = cfgOf(st)
                                            if (c && c.light !== "LED" && c.light !== "" && c.brightness > 0) return c.brightness
                                            return keyConfig.ledBrightnessDefault()
                                        }
                                        function ledStateOf(st) {
                                            var c = cfgOf(st)
                                            if (c && c.light === "LED" && c.ledState >= 1) return c.ledState
                                            return workbuddyMonitor.linkLedDefaultState(st)
                                        }
                                        function hexOf(v) { return "#" + ("000000" + (v & 0xFFFFFF).toString(16)).slice(-6).toUpperCase() }

                                        ColumnLayout {
                                            id: linkCfgCol
                                            anchors.fill: parent
                                            anchors.margins: 8
                                            spacing: 6

                                            RowLayout { spacing: 8
                                                Text { text: "按状态配置联动灯"; font.pointSize: 12; font.bold: true; color: "#333" }
                                                Text {
                                                    text: workbuddyMonitor.linkConfiguredCount > 0
                                                          ? ("已配置 " + workbuddyMonitor.linkConfiguredCount + " 个状态")
                                                          : "默认"
                                                    font.pointSize: 10; color: "#999"
                                                }
                                                Item { Layout.fillWidth: true }
                                                Rectangle {
                                                    width: 64; height: 24; radius: 12
                                                    color: linkCfgPanel.expanded ? "#e6f5ec" : "#f0f0f0"
                                                    border.color: linkCfgPanel.expanded ? "#07c160" : "transparent"; border.width: 1
                                                    Text { anchors.centerIn: parent; text: linkCfgPanel.expanded ? "收起" : "展开配置"
                                                           font.pointSize: 10; color: linkCfgPanel.expanded ? "#07c160" : "#666" }
                                                    MouseArea { anchors.fill: parent; onClicked: linkCfgPanel.expanded = !linkCfgPanel.expanded }
                                                }
                                                Rectangle {
                                                    visible: workbuddyMonitor.linkConfiguredCount > 0
                                                    width: 60; height: 24; radius: 12; color: "#f0f0f0"
                                                    Text { anchors.centerIn: parent; text: "全部默认"; font.pointSize: 10; color: "#666" }
                                                    MouseArea { anchors.fill: parent; onClicked: workbuddyMonitor.resetLinkConfigs() }
                                                }
                                            }

                                            ColumnLayout {
                                                visible: linkCfgPanel.expanded
                                                Layout.fillWidth: true
                                                spacing: 8

                                                /* 说明文案默认不显示：仅展开配置后显示 */
                                                Text {
                                                    Layout.fillWidth: true; wrapMode: Text.WordWrap
                                                    font.pointSize: 10; color: "#999"
                                                    text: "每个状态最多选择一盏目标灯（LED / C1 / C2 / C3），并设置亮起、熄灭或切换；"
                                                          + "默认状态和未选中的灯保持现有联动行为。"
                                                          + (workbuddyMonitor.deviceLinked ? "" : "当前联动开关已关闭，配置暂不生效。")
                                                }

                                                Repeater {
                                                    model: linkCfgPanel.statusList
                                                    delegate: Rectangle {
                                                        id: statusCfgBox
                                                        Layout.fillWidth: true
                                                        Layout.preferredHeight: statusCfgCol.implicitHeight + 16
                                                        radius: 6; color: "white"; border.color: "#ececec"; border.width: 1
                                                        property string stKey: modelData.key
                                                        property string stLabel: modelData.label
                                                        property string stLegacy: modelData.legacy
                                                        property string curLight: linkCfgPanel.lightOf(stKey)
                                                        property string curAction: linkCfgPanel.actionOf(stKey)

                                                        ColumnLayout {
                                                            id: statusCfgCol
                                                            anchors.fill: parent
                                                            anchors.margins: 8
                                                            spacing: 6

                                                            RowLayout { spacing: 6
                                                                Text { text: statusCfgBox.stLabel; font.pointSize: 11; font.bold: true; color: "#333" }
                                                                Text { text: statusCfgBox.stLegacy; font.pointSize: 9; color: "#aaa" }
                                                                Item { Layout.fillWidth: true }
                                                                Rectangle {
                                                                    visible: statusCfgBox.curLight !== ""
                                                                    width: 54; height: 20; radius: 10; color: "#f5f5f5"
                                                                    Text { anchors.centerIn: parent; text: "恢复默认"; font.pointSize: 9; color: "#888" }
                                                                    MouseArea { anchors.fill: parent
                                                                        onClicked: workbuddyMonitor.clearLinkStatus(statusCfgBox.stKey) }
                                                                }
                                                            }

                                                            /* 目标灯（单选） + 灯光变化（选中灯后显示） */
                                                            RowLayout { spacing: 4
                                                                Text { text: "目标灯"; font.pointSize: 10; color: "#999" }
                                                                Repeater {
                                                                    model: linkCfgPanel.targetList
                                                                    delegate: Rectangle {
                                                                        width: modelData.width; height: 22; radius: 11
                                                                        color: statusCfgBox.curLight === modelData.key ? "#e6f5ec" : "#f2f3f5"
                                                                        border.color: statusCfgBox.curLight === modelData.key ? "#07c160" : "transparent"
                                                                        border.width: 1
                                                                        Text { anchors.centerIn: parent; text: modelData.label; font.pointSize: 9
                                                                               color: statusCfgBox.curLight === modelData.key ? "#07c160" : "#666" }
                                                                        MouseArea { anchors.fill: parent
                                                                            onClicked: workbuddyMonitor.setLinkTarget(statusCfgBox.stKey, modelData.key) }
                                                                    }
                                                                }
                                                                Item { visible: statusCfgBox.curLight !== ""; width: 8 }
                                                                Text { visible: statusCfgBox.curLight !== ""; text: "变化"; font.pointSize: 10; color: "#999" }
                                                                Repeater {
                                                                    model: linkCfgPanel.actionList
                                                                    delegate: Rectangle {
                                                                        visible: statusCfgBox.curLight !== ""
                                                                        width: 40; height: 22; radius: 11
                                                                        color: statusCfgBox.curAction === modelData.key ? "#e6f5ec" : "#f2f3f5"
                                                                        border.color: statusCfgBox.curAction === modelData.key ? "#07c160" : "transparent"
                                                                        border.width: 1
                                                                        Text { anchors.centerIn: parent; text: modelData.label; font.pointSize: 9
                                                                               color: statusCfgBox.curAction === modelData.key ? "#07c160" : "#666" }
                                                                        MouseArea { anchors.fill: parent
                                                                            onClicked: workbuddyMonitor.setLinkAction(statusCfgBox.stKey, modelData.key) }
                                                                    }
                                                                }
                                                                Item { Layout.fillWidth: true }
                                                            }

                                                            /* LED 颜色（目标灯=LED 且 亮起/切换） */
                                                            RowLayout {
                                                                visible: statusCfgBox.curLight === "LED"
                                                                         && (statusCfgBox.curAction === "on" || statusCfgBox.curAction === "toggle")
                                                                spacing: 4
                                                                Text { text: "颜色"; font.pointSize: 10; color: "#999" }
                                                                Repeater {
                                                                    model: linkCfgPanel.ledColors
                                                                    delegate: Rectangle {
                                                                        property bool selected: linkCfgPanel.ledStateOf(statusCfgBox.stKey) === modelData.state
                                                                        width: 34; height: 20; radius: 10
                                                                        color: selected ? "#e6f5ec" : "transparent"
                                                                        border.color: modelData.color; border.width: 1
                                                                        Text { anchors.centerIn: parent; text: modelData.label; font.pointSize: 9; color: modelData.color }
                                                                        MouseArea { anchors.fill: parent
                                                                            onClicked: workbuddyMonitor.setLinkLedState(statusCfgBox.stKey, modelData.state) }
                                                                    }
                                                                }
                                                                Item { Layout.fillWidth: true }
                                                            }

                                                            /* C1/C2/C3 颜色 + 亮度（目标灯为 C 灯 且 亮起/切换） */
                                                            RowLayout {
                                                                visible: statusCfgBox.curLight !== "" && statusCfgBox.curLight !== "LED"
                                                                         && (statusCfgBox.curAction === "on" || statusCfgBox.curAction === "toggle")
                                                                spacing: 4
                                                                Text { text: "颜色"; font.pointSize: 10; color: "#999" }
                                                                Row {
                                                                    spacing: 3
                                                                    Repeater {
                                                                        model: linkCfgPanel.colorPresets
                                                                        delegate: Rectangle {
                                                                            property int curColor: linkCfgPanel.colorOf(statusCfgBox.stKey, statusCfgBox.curLight)
                                                                            width: 16; height: 16; radius: 3
                                                                            color: Qt.rgba(((modelData >> 16) & 0xFF) / 255,
                                                                                           ((modelData >> 8) & 0xFF) / 255,
                                                                                           (modelData & 0xFF) / 255, 1)
                                                                            border.color: curColor === modelData ? "#333"
                                                                                          : ((modelData === 0xFFFFFF) ? "#bdbdbd" : "#dcdcdc")
                                                                            border.width: curColor === modelData ? 2 : 1
                                                                            MouseArea { anchors.fill: parent
                                                                                onClicked: workbuddyMonitor.setLinkColor(statusCfgBox.stKey, modelData) }
                                                                        }
                                                                    }
                                                                }
                                                                Text { text: linkCfgPanel.hexOf(linkCfgPanel.colorOf(statusCfgBox.stKey, statusCfgBox.curLight))
                                                                       font.pointSize: 9; color: "#888"; Layout.preferredWidth: 52 }
                                                                Slider {
                                                                    id: linkBriSlider
                                                                    from: linkCfgPanel.hwMin
                                                                    to: linkCfgPanel.hwCap > 0 ? linkCfgPanel.hwCap : 30
                                                                    stepSize: 1
                                                                    value: linkCfgPanel.briOf(statusCfgBox.stKey)
                                                                    Layout.fillWidth: true
                                                                    onMoved: workbuddyMonitor.setLinkBrightness(statusCfgBox.stKey, value)
                                                                    background: Rectangle {
                                                                        implicitHeight: 6; radius: 3; color: "#e0e0e0"
                                                                        width: linkBriSlider.width; height: implicitHeight
                                                                        Rectangle { width: linkBriSlider.visualPosition * parent.width
                                                                                   height: parent.height; radius: 3; color: "#f56c6c" }
                                                                    }
                                                                    handle: Rectangle {
                                                                        x: linkBriSlider.visualPosition * (linkBriSlider.width - width)
                                                                        y: (linkBriSlider.height - height) / 2
                                                                        width: 12; height: 12; radius: 6
                                                                        color: linkBriSlider.pressed ? "#e6f5ec" : "white"
                                                                        border.color: "#f56c6c"; border.width: 1.5
                                                                    }
                                                                }
                                                                Text { text: linkBriSlider.value + "%"; font.pointSize: 9; color: "#666"
                                                                       Layout.preferredWidth: 30; horizontalAlignment: Text.AlignRight }
                                                            }
                                                        }
                                                    }
                                                }

                                                Text {
                                                    Layout.fillWidth: true; wrapMode: Text.WordWrap
                                                    font.pointSize: 10; color: "#999"
                                                    text: "映射规则：每个状态最多配置一盏灯。已配置的灯按配置执行（亮起=常亮指定颜色，熄灭=关闭，切换=进入该状态时在亮/灭之间翻转一次）；"
                                                          + "选择「默认」的状态与未选中的灯保持现有行为（LED：空闲绿 / 忙碌黄 / 等待黄闪 / 高风险红闪 / 出错红；C1~C3 不动作）。"
                                                          + "修改当前状态配置立即生效（不会重复触发切换）；关闭联动时 LED 熄灭，并由联动点亮的 C 灯一并熄灭。"
                                                }
                                            }
                                        }
                                    }

                                }
                            }

                            Item { Layout.fillWidth: true; height: 8 }

                            /* 手动测试 + C1/C2/C3 RGB —— 合并成**同一张卡**（10-05 用户要求：它俩是一类，
                               原来拆成两张卡，看起来被分开了；现在同一张卡内分区显示）。 */
                            Rectangle {
                                id: ledTestPanel
                                Layout.fillWidth: true; height: mergedLedCol.implicitHeight + 24
                                color: "white"; radius: 8
                                Rectangle { anchors.fill: parent; anchors.margins: -2; color: "#20e0e0e0"; radius: parent.radius + 2; z: -1 }
                                Rectangle { anchors.fill: parent; anchors.margins: -4; color: "#0ce0e0e0"; radius: parent.radius + 4; z: -1 }

                                // 三颗灯的临时测试态（颜色 0xRRGGBB / 亮度% / 点亮开关）
                                property var testColor: [0xFF2020, 0x20FF20, 0x2020FF]
                                // ★ 12-19: 初始亮度取"默认值"(15%)，而非上限 —— 上限已抬到 30%，
                                // 若沿用上限作初值，默认就会被一起抬走（用户要求默认仍是 15%）。
                                property var testBri: [keyConfig.ledBrightnessDefault(),
                                                      keyConfig.ledBrightnessDefault(),
                                                      keyConfig.ledBrightnessDefault()]
                                property var testOn:  [true, true, true]
                                // 固件出灯口上限（30%）；用于滑块量程 + 显示提示，不参与裁剪
                                readonly property int hwCap: keyConfig.ledBrightnessHardwareCap()
                                /* 10-05 用户要求：可调范围下限改为 1%（原来 0%，此时灯已完全压黑，
                                   没有意义）。滑块量程 [hwMin, hwCap] = [1, 30]（12-19 上限放宽）。 */
                                readonly property int hwMin: 1

                                function applyLed(i) {
                                    if (ledTestPanel.testOn[i])
                                        keyConfig.ledTestSet(i,
                                            (ledTestPanel.testColor[i] >> 16) & 0xFF,
                                            (ledTestPanel.testColor[i] >> 8) & 0xFF,
                                            ledTestPanel.testColor[i] & 0xFF,
                                            ledTestPanel.testBri[i])
                                    else
                                        keyConfig.ledTestClear(i)
                                }

                                ColumnLayout { id: mergedLedCol; anchors.fill: parent; anchors.margins: 12; spacing: 8
                                    /* 第 1 行：标题 + 通道（通道从原来靠右挪到标题旁，见用户草稿） */
                                    RowLayout { spacing: 8
                                        Text { text: "手动测试"; font.pointSize: 11; color: "#888" }
                                        Text {
                                            text: {
                                                switch (lightMonitor.channel) {
                                                    case "ble": return "通道：蓝牙"
                                                    case "usb": return "通道：USB"
                                                    default: return "通道：无设备"
                                                }
                                            }
                                            font.pointSize: 11
                                            color: lightMonitor.channel === "none" ? "#999" : "#07c160"
                                        }
                                        Item { Layout.fillWidth: true }
                                    }
                                    /* 第 2 行：状态灯分组标题 + 五个按钮（黄/绿/红/蓝/关） */
                                    RowLayout { spacing: 8
                                        Text { text: "LED1/LED2/LED3"; font.pointSize: 11; color: "#888" }
                                        Item { Layout.fillWidth: true }
                                        // 状态灯（黄/绿/红/蓝/关灯）—— 走 ble_led_service→rgb_led_set_color，
                                        // **不受固件 15% 限幅影响**，10-04 用户明确要求"状态灯先不动"。
                                        // 10-21 新增蓝灯(state=4)：固件侧借用 LED1(PA5, 与充电指示共用)，
                                        // 见 ble_led_service.c 的归属约定注释。
                                        Rectangle { width: 50; height: 28; radius: 14; color: t1Ma.pressed ? "#e6f5ec" : "transparent"; border.color: "#FFAA00"; border.width: 1
                                            Text { anchors.centerIn: parent; text: "黄灯"; font.pointSize: 10; color: "#FFAA00" }
                                            MouseArea { id: t1Ma; anchors.fill: parent; onClicked: lightMonitor.sendState(1) }
                                        }
                                        Rectangle { width: 50; height: 28; radius: 14; color: t2Ma.pressed ? "#e6f5ec" : "transparent"; border.color: "#00FF00"; border.width: 1
                                            Text { anchors.centerIn: parent; text: "绿灯"; font.pointSize: 10; color: "#00FF00" }
                                            MouseArea { id: t2Ma; anchors.fill: parent; onClicked: lightMonitor.sendState(2) }
                                        }
                                        Rectangle { width: 50; height: 28; radius: 14; color: t3Ma.pressed ? "#e6f5ec" : "transparent"; border.color: "#FF0000"; border.width: 1
                                            Text { anchors.centerIn: parent; text: "红灯"; font.pointSize: 10; color: "#FF0000" }
                                            MouseArea { id: t3Ma; anchors.fill: parent; onClicked: lightMonitor.sendState(3) }
                                        }
                                        Rectangle { width: 50; height: 28; radius: 14; color: t5Ma.pressed ? "#e6f5ec" : "transparent"; border.color: "#0080FF"; border.width: 1
                                            Text { anchors.centerIn: parent; text: "蓝灯"; font.pointSize: 10; color: "#0080FF" }
                                            MouseArea { id: t5Ma; anchors.fill: parent; onClicked: lightMonitor.sendState(4) }
                                        }
                                        Rectangle { width: 50; height: 28; radius: 14; color: t4Ma.pressed ? "#e6f5ec" : "transparent"; border.color: "#888"; border.width: 1
                                            Text { anchors.centerIn: parent; text: "关灯"; font.pointSize: 10; color: "#888" }
                                            MouseArea { id: t4Ma; anchors.fill: parent; onClicked: lightMonitor.sendState(0) }
                                        }
                                    }
                                    /* ---- 下面同属"手动测灯"：C1/C2/C3 的 RGB ---- */
                                    /* 10-05 用户要求：两组之间加一条**小小的横线**做分隔。
                                       用 Layout.preferredHeight 而非 height —— 它是布局子项，
                                       设 height 会被 lint 判为 undefined behavior。 */
                                    Rectangle {
                                        Layout.fillWidth: true
                                        Layout.preferredHeight: 1
                                        color: "#ececec"
                                    }
                                    RowLayout { spacing: 8
                                        /* 10-05 用户要求：这个分区标题的颜色与上方 LED1/LED2/LED3 一致（#888）。 */
                                        Text { text: "C1/C2/C3 RGB"; font.pointSize: 12; color: "#888" }
                                        Item { Layout.fillWidth: true }
                                        Rectangle { width: 56; height: 24; radius: 12; color: "#f0f0f0"
                                            Text { anchors.centerIn: parent
                                                   text: "全部熄灭"; font.pointSize: 10; color: "#666" }
                                            MouseArea { anchors.fill: parent
                                                /* ★ 10-05 修复"全部熄灭灭不掉"：原来这里是
                                                   for (i=0..2) keyConfig.ledTestClear(i) —— 下发通道是
                                                   合并式的（只保留最后一次的 idx），循环会被互相覆盖，
                                                   实际只发出 C3。改调 ledTestClearAll()，
                                                   12-19 B 方案：C++ 侧优先走一帧全灭（USB 0x07 / BLE serve "clearall"），
                                                   失败再回退每通道独立 off 批量补发
                                                   （见 KeyConfigManager::ledTestClearAll）。 */
                                                onClicked: {
                                                    ledTestPanel.testOn = [false, false, false]
                                                    keyConfig.ledTestClearAll()
                                                } }
                                        }
                                    }

                                    // ---- 三颗灯各自独立：颜色快选 + 亮度 + 开关 ----
                                    Repeater {
                                        model: 3
                                        delegate: RowLayout {
                                            id: ledRow
                                            spacing: 6
                                            property int ledIdx: index
                                            /* ⚠️ 10-04 崩溃修复：col/bri 由 var 改为 **int** ——
                                               property var 绑定 JS 数组元素时可能得到 undefined/QVariant，
                                               后续参与比较/移位运算会触发 Qt6 Debug 的 Q_ASSERT → abort()。
                                               显式 int 语义明确（0xRRGGBB 数值 / 0~100 百分比）。 */
                                            property int col: ledTestPanel.testColor[index]
                                            property int bri: ledTestPanel.testBri[index]
                                            /* ★ 10-05 用户要求：所有色块的浓淡都跟着「亮度」走。
                                               取**相对上限**的比例（默认 15% / 上限 30% = 0.5，
                                               拉到 30% 时最实；调低亮度则色块整体变淡）—— 见下方 8 色块。 */
                                            property real briOpacity: ledTestPanel.hwCap > 0
                                                                      ? Math.max(0, Math.min(1, bri / ledTestPanel.hwCap))
                                                                      : 1.0

                                            /* ★ 10-05 按用户草稿重排：不再分左右半区，整行平铺 ——
                                               名称 + 8色块 + 色值 紧凑靠左，亮度条弹性撑满，百分比贴最右。 */
                                            Text { text: "C" + (ledIdx + 1)
                                                   font.pointSize: 11; font.bold: true; color: "#666"
                                                   Layout.preferredWidth: 18 }
                                            /* 8 色快选。
                                             * ⚠️ 这里必须用 Row，**不能**把 Repeater 直接放进
                                             * 上面的 RowLayout —— Repeater 不是 LayoutItem，
                                             * RowLayout 给它分配不到位置，色块会整个不显示
                             * （10-04 实测：只剩滑块和亮/灭；且 Repeater 会挤占滑块宽度）。
                                             * Row 会正常管理 Repeater 生成的子项。 */
                                            Row {
                                                spacing: 3
                                                Repeater {
                                                    model: [0xFF0000, 0x00FF00, 0x0000FF, 0xFFFF00,
                                                            0xFF00FF, 0x00FFFF, 0xFFFFFF, 0xFF8000]
                                                    delegate: Rectangle {
                                                        width: 17; height: 17; radius: 3
                                                        /* ⚠️ 10-04 色块全白修复：原用 Qt.red()/Qt.green()/Qt.blue() —— 这三个
                                               **不是 QML 的 Qt.* 全局函数**(QColor 的方法, QML 里取不到),
                                               返回 undefined ⇒ Qt.rgba(undefined,...) ⇒ 渲染成白色。
                                               改用项目里已验证可用的位运算(见 1698/2050/4232 行)。 */
                                                        /* ★ 10-05 用户要求：调亮度时**只有色块内部的填充**跟着变淡，
                                                           "选中且亮"的那圈深色框**不要跟着变** ⇒
                                                           把 briOpacity 作为**填充色的 alpha**，
                                                           而不是整个 Rectangle 的 opacity（那样边框也会一起淡）。 */
                                                        color: Qt.rgba(((modelData >> 16) & 0xFF) / 255,
                                                                      ((modelData >> 8) & 0xFF) / 255,
                                                                      (modelData & 0xFF) / 255,
                                                                      ledRow.briOpacity)
                                                        /* ⚠️ 10-04 崩溃修复：原写作 (modelData === col) —— col 是 property var
                                                 (QML 里可能是 QVariant)，与数字做 === 严格比较
                                                 在 Qt6 Debug 下触发 Q_ASSERT → abort()。
                                                 ledRow.col 本身就是 0xRRGGBB 数字，直接比大小即可。 */
                                                        /* ★ 10-05 用户要求：选中色块的"框"表示亮/灭 ——
                                                           - 选中 且 亮 → 深色粗框
                                                           - 选中 但 灭 → 无框
                                                           - 未选中     → 浅灰细框（保证色块本身看得见）
                                                           （原来亮/灭靠右侧那颗重复的指示块表示，已删除。）
                                                           ★ 10-05 追加修复：纯白色块(#FFFFFF)在**白色卡片**上
                                                           "没有框就完全看不见"（用户反馈"白色的灰框看不见了"）
                                                           ⇒ 给它**永久保留一圈灰框**(#bdbdbd)，与亮/灭、选中与否无关。 */
                                                        property bool isWhite: (modelData & 0xFFFFFF) === 0xFFFFFF
                                                        border.color: (modelData != ledRow.col)
                                                                      ? (isWhite ? "#bdbdbd" : "#dcdcdc")
                                                                      : (ledTestPanel.testOn[ledRow.ledIdx]
                                                                         ? "#333"
                                                                         : (isWhite ? "#bdbdbd" : "transparent"))
                                                        border.width: (modelData != ledRow.col)
                                                                      ? 1
                                                                      : (ledTestPanel.testOn[ledRow.ledIdx]
                                                                         ? 2
                                                                         : (isWhite ? 1 : 0))
                                                        /* 10-05: 原来这里是 `opacity: ledRow.briOpacity`（连边框一起淡）——
                                                           已改为只把 briOpacity 混进上面的填充色 alpha，边框保持恒定。 */
                                                        MouseArea { anchors.fill: parent
                                                            /* ★ 10-05 用户要求：色块点击 = 亮/灭开关。
                                                               - 点**当前已选**色块 → 切换 亮↔灭；
                                                               - 点**其它**色块 → 换色并点亮。
                                                               （原最右侧「亮/灭」小按钮已删除，开关语义并入此处） */
                                                            onClicked: {
                                                                if (modelData == ledRow.col) {
                                                                    var t = ledTestPanel.testOn.slice()
                                                                    t[ledIdx] = !t[ledIdx]
                                                                    ledTestPanel.testOn = t
                                                                } else {
                                                                    var c = ledTestPanel.testColor.slice(); c[ledIdx] = modelData
                                                                    ledTestPanel.testColor = c
                                                                    var u = ledTestPanel.testOn.slice(); u[ledIdx] = true
                                                                    ledTestPanel.testOn = u
                                                                }
                                                                ledTestPanel.applyLed(ledIdx)
                                                            }
                                                        }
                                                    }
                                                }
                                            }
                                            /* 十六进制色值 ——
                                             * 用户要能直接看到"现在是什么颜色"和可下发的色值，
                                             * 不必靠猜（10-04 反馈：没见颜色的值）。
                                             * ★ 10-05 用户要求：原来这里那颗"当前颜色指示块"与左侧
                                             *   被选中的色块**重复**，已删除。亮/灭改由"选中色块
                                             *   有没有那圈框"表示（见上方色块 delegate 的 border）。 */
                                            Text {
                                                text: "#" + ("000000" + (ledRow.col & 0xFFFFFF).toString(16)).slice(-6).toUpperCase()
                                                font.pointSize: 9; color: "#888"
                                                Layout.preferredWidth: 52
                                            }
                                            Slider {
                                                id: briSlider
                                                /* ★ 10-04 量程对齐硬件上限；10-05 下限由 0 改为 1
                                                 *（0% 已全黑、无意义）⇒ 量程 [hwMin, hwCap] = [1, 15]。 */
                                                from: ledTestPanel.hwMin; to: ledTestPanel.hwCap; stepSize: 1
                                                value: ledRow.bri
                                                /* 10-05: 亮度条弹性撑满剩余宽度（左侧"名称+色块+色值"之后、
                                                   百分比之前），长度随窗口自适应 —— 见上方"整行平铺"说明。 */
                                                Layout.fillWidth: true
                                                onMoved: {
                                                    var a = ledTestPanel.testBri.slice(); a[ledIdx] = value
                                                    ledTestPanel.testBri = a
                                                    /* ★ 10-05: 灭灯状态下拖亮度**只更新界面、不下发**。
                                                       原写法无条件调 applyLed ⇒ 灭态走 ledTestClear，
                                                       每拖一格就白发一条"熄灭(黑)"命令给固件（USB 下
                                                       等于每格起一个 worker 进程），纯属浪费。
                                                       亮度值本来也不会作为亮度下发，等点亮时才随颜色带走
                                                       （见 applyLed：亮 → ledTestSet 才把 bri 送出去）。 */
                                                    if (ledTestPanel.testOn[ledIdx])
                                                        ledTestPanel.applyLed(ledIdx)
                                                }
                                                background: Rectangle {
                                                    implicitHeight: 8
                                                    radius: 4; color: "#e0e0e0"
                                                    width: briSlider.width; height: implicitHeight
                                                    Rectangle { width: briSlider.visualPosition * parent.width
                                                               height: parent.height; radius: 4; color: "#f56c6c" }
                                                }
                                                handle: Rectangle {
                                                    /* ★ 10-05 修复"拖不到底"：原式多减了 `- width/2`
                                                       ⇒ 手柄整体左移半个身位，visualPosition=1 时也够不到右端，
                                                       看起来就是"拖到底了还差一截"。标准式 = visualPosition×(可用宽−手柄宽)：
                                                       0 时手柄贴左端、1 时贴右端。 */
                                                    x: briSlider.visualPosition * (briSlider.width - width)
                                                    y: (briSlider.height - height) / 2
                                                    width: 14; height: 14; radius: 7
                                                    color: briSlider.pressed ? "#e6f5ec" : "white"
                                                    border.color: "#f56c6c"; border.width: 1.5
                                                }
                                            }
                                            Text { text: bri + "%"
                                                   font.pointSize: 10
                                                   color: (bri > ledTestPanel.hwCap) ? "#d46b08" : "#666"
                                                   Layout.preferredWidth: 36; horizontalAlignment: Text.AlignRight }
                                            /* 10-05: 原「亮/灭」小按钮已删除 —— 开关并入色块点击（见上方 MouseArea），
                                               亮/灭由"选中的色块有没有那圈框"表示。 */
                                        }
                                    }

                                    // ---- 固件限幅说明（滑块量程已对齐硬件上限，此处仅作告知）----
                                    Rectangle {
                                        Layout.fillWidth: true; height: 30; radius: 4
                                        /* 10-04: 滑块量程已 = 固件上限(12-19 起 30%)，因此不再需要
                                         * "有几颗灯超限"的统计与警告配色 —— 那段逻辑已删除
                                         * （超限在 UI 上已不可能发生，留着是死代码）。 */
                                        color: "#f7f7f7"
                                        border.color: "#e8e8e8"
                                        border.width: 1
                                        RowLayout { anchors.fill: parent; anchors.margins: 8; spacing: 6
                                            /* 10-05 用户要求：去掉行首那个 ⓘ 图标（他说的"感叹号"）。 */
                                            Text {
                                                /* 10-05: 文案按用户要求改写（两处 15% 仍取 hwCap，
                                                   上限改了文案自动跟随）。 */
                                                text: "亮度范围 " + ledTestPanel.hwMin + "~" + ledTestPanel.hwCap
                                                      + "%(考虑功耗情况，目前固件出灯口锁死亮度 "
                                                      + ledTestPanel.hwMin + "~" + ledTestPanel.hwCap + "%)"
                                                font.pointSize: 10
                                                color: "#999"
                                                elide: Text.ElideRight
                                                Layout.fillWidth: true
                                            }
                                        }
                                    }
                                }
                            }

                            Item { Layout.fillWidth: true; height: 8 }
                        }
                    }

                    /* More Tab —— 空中鼠标陀螺仪校准（12-28） */
                    ScrollView {
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
                        ScrollBar.vertical.policy: ScrollBar.AlwaysOff
                        contentWidth: availableWidth

                        ColumnLayout {
                            width: parent.width - 32
                            x: 16
                            spacing: 16
                            Layout.topMargin: 16

                            Rectangle {
                                Layout.fillWidth: true
                                Layout.preferredHeight: calCol.implicitHeight + 28
                                color: "white"; radius: 8
                                Rectangle { anchors.fill: parent; anchors.margins: -2; color: "#20e0e0e0"; radius: parent.radius + 2; z: -1 }
                                Rectangle { anchors.fill: parent; anchors.margins: -4; color: "#0ce0e0e0"; radius: parent.radius + 4; z: -1 }

                                ColumnLayout {
                                    id: calCol
                                    anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                                    anchors.margins: 14; spacing: 10

                                    Text { text: "空中鼠标 · 陀螺仪校准"; font.pointSize: 13; font.bold: true; color: "#333" }
                                    Text {
                                        Layout.fillWidth: true; wrapMode: Text.WordWrap
                                        font.pointSize: 11; color: "#888"; lineHeight: 1.3
                                        text: "正常握持时设备会按重力自动校准，无需手动操作。\n若出现方向斜转、侧躺/平放不准，可按下面的步骤手动校准：" +
                                              "保持设备静止约 0.3 秒 → 向右平滑划动一次（约 30–90°）→ 回中静止约 0.5 秒 → 向上平滑划动一次，成功后自动保存。"
                                    }

                                    Rectangle {
                                        Layout.fillWidth: true
                                        implicitHeight: calStatusText.implicitHeight + 16
                                        radius: 6
                                        color: keyConfig.gyroCalError ? "#fff1f0"
                                             : (keyConfig.gyroCalRunning ? "#f0f9f4" : "#f7f8fa")
                                        Text {
                                            id: calStatusText
                                            anchors.left: parent.left; anchors.right: parent.right
                                            anchors.verticalCenter: parent.verticalCenter
                                            anchors.leftMargin: 10; anchors.rightMargin: 10
                                            text: keyConfig.gyroCalStatusText
                                            font.pointSize: 11
                                            color: keyConfig.gyroCalError ? "#f56c6c"
                                                   : (keyConfig.gyroCalRunning ? "#07c160" : "#666")
                                            wrapMode: Text.WordWrap
                                        }
                                    }

                                    RowLayout {
                                        spacing: 10
                                        Rectangle {
                                            visible: !keyConfig.gyroCalRunning
                                            width: 110; height: 32; radius: 6
                                            color: calStartMouse.containsMouse ? "#06ad56" : "#07c160"
                                            opacity: keyConfig.busy ? 0.5 : 1
                                            Text { anchors.centerIn: parent; text: "开始校准"; font.pointSize: 11; color: "white" }
                                            MouseArea {
                                                id: calStartMouse; anchors.fill: parent; hoverEnabled: true
                                                enabled: !keyConfig.busy; cursorShape: Qt.PointingHandCursor
                                                onClicked: keyConfig.gyroCalStart()
                                            }
                                        }
                                        Rectangle {
                                            visible: keyConfig.gyroCalRunning
                                            width: 110; height: 32; radius: 6
                                            color: calAbortMouse.containsMouse ? "#f2f3f5" : "#ffffff"
                                            border.color: "#dcdfe6"; border.width: 1
                                            Text { anchors.centerIn: parent; text: "取消校准"; font.pointSize: 11; color: "#666" }
                                            MouseArea {
                                                id: calAbortMouse; anchors.fill: parent; hoverEnabled: true
                                                cursorShape: Qt.PointingHandCursor
                                                onClicked: keyConfig.gyroCalAbort()
                                            }
                                        }
                                        Rectangle {
                                            visible: !keyConfig.gyroCalRunning
                                            width: 124; height: 32; radius: 6
                                            color: calResetMouse.containsMouse ? "#f2f3f5" : "#ffffff"
                                            border.color: "#dcdfe6"; border.width: 1
                                            opacity: keyConfig.busy ? 0.5 : 1
                                            Text { anchors.centerIn: parent; text: "恢复自动校准"; font.pointSize: 11; color: "#666" }
                                            MouseArea {
                                                id: calResetMouse; anchors.fill: parent; hoverEnabled: true
                                                enabled: !keyConfig.busy; cursorShape: Qt.PointingHandCursor
                                                onClicked: keyConfig.gyroCalReset()
                                            }
                                        }
                                        Item { Layout.fillWidth: true }
                                    }
                                }
                            }

                            Item { Layout.fillWidth: true; height: 8 }
                        }
                    }
                }  /* ColumnLayout */
            }  /* white Rectangle */
        }  /* white content Rectangle */
    }  /* outer gray Rectangle */
}

    Connections {
        target: otaManager
        /* 08-27: 失败提示醒目化 —— 切回固件升级页 + 红色 + 显示更久(10s), 不再 3s 一闪而过 */
        onTransferFailed: function(error) {
            cfgStatusMsg = error; cfgStatusError = true
            cfgTimer.interval = 10000; cfgTimer.start()
            currentTab = 0   /* 确保用户在 OTA 页能看到错误横幅 */
        }
        /* 12-03: 改成 function onX() 形式 —— 隐式 onX: {...} 在 Qt6 已弃用，
         * 启动时会打 "Implicitly defined onFoo properties in Connections are deprecated"。 */
        function onTransferComplete() {
            cfgStatusMsg = "升级完成"; cfgStatusError = false
            cfgTimer.interval = 3000; cfgTimer.start()
        }
    }

    Connections {
        target: keyConfig
        function onConfigReadComplete() {
            console.log("[QML] configReadComplete fired")
            cfgStatusMsg = "已读取配置信息"
            /* 09-07: 读取后把 EC 按下模式徽标/行可见性同步到数据真实值 */
            ecPressMode = ecPressIsRegular() ? 0 : 1
            ecPressGesture = 0
            refreshKeyTick++
        }
        /* 12-03: 同上，隐式 onX: 写法在 Qt6 已弃用，统一改成 function onX()。 */
        function onConfigWriteComplete() { cfgStatusMsg = "配置已写入"; cfgStatusError = false; cfgTimer.interval = 3000; cfgTimer.start() }
        function onConfigResetComplete() { cfgStatusMsg = "已恢复默认，正在读取配置..."; cfgStatusError = false; cfgTimer.interval = 3000; cfgTimer.start()
            ecPressMode = ecPressIsRegular() ? 0 : 1
            ecPressGesture = 0
            refreshKeyTick++
            /* 卡片复位：恢复默认同时把拖动过的卡片放回默认布局（只清偏移，勿直接改 x/y） */
            keyConfigArea.resetCardPositions()
            /* 09-07: 恢复成功后自动回读一次 —— 让各卡片/弹窗显示恢复后的默认值。
             * 用 Qt.callLater 排到事件循环(等 reset worker 进程清理完), 避免抢串口。 */
            Qt.callLater(function() { keyConfig.readConfig() }) }
        onConfigFailed: function(error) { cfgStatusMsg = error; cfgStatusError = true; cfgTimer.interval = 10000; cfgTimer.start() }
    }

    Timer { id: cfgTimer; interval: 3000; onTriggered: { cfgStatusMsg = "" } }

    // 关闭窗口时收进系统托盘，保持后台常驻；仅托盘菜单的“退出”可结束程序
    onClosing: function(close) {
        close.accepted = false
        systemTray.minimizeToTray()
    }
}  /* ApplicationWindow */
