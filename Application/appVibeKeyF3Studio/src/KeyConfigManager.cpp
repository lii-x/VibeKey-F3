#include "KeyConfigManager.h"
#include "PortDetector.h"
#include "LightMonitor.h"   /* 09-03: BLE 通道仲裁(channel()==ble) */
#include <QGuiApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QCoreApplication>
#include <QProcessEnvironment>
#include <QDateTime>   /* 10-04: serve 就绪等待的计时基准 */
#include <QDebug>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QTimer>
#include "WorkerRuntime.h"
#ifdef Q_OS_MACOS
#include "MacModifierWatcher.h"   /* 11-24: 物理修饰键左右手追踪(flagsChanged.keyCode) */
#endif
#ifdef Q_OS_WIN
#include <windows.h>
static KeyConfigManager *g_hookInstance = nullptr;
#endif

static const QString KEY_NAMES[] = {"KEY3", "KEY4", "KEY5"};
/* 12-28: 0..6=C1/C2/C3/L1/L2/L3/EC 参数卡; 7..14=EC 各动作块独立自定义轨迹卡 */
static constexpr int kTpBaseCardCount = 7;
static constexpr int kTpProfileCount = 15;

/* 12-28: 触摸板每卡 profile 默认值（与固件 key_config.c / 网页端 tpProfileDefaults 一致） */
static QVariantMap defaultTpProfile()
{
    QVariantMap m;
    m["tp_enabled"] = 1;
    m["tp_travel_pct"] = 45;
    m["tp_start_pct"] = 75;
    m["tp_step_ms"] = 10;
    m["tp_duration_ms"] = 200;
    m["tp_tap_ms"] = 60;
    m["tp_cooldown_ms"] = 120;
    m["tp_hold_ms"] = 20;
    m["tp_custom_count"] = 0;
    m["tp_custom_interval_ms"] = 10;
    m["tp_custom_pts"] = QVariantList();
    return m;
}
/* 12-28: EC 的 7..14 轨迹卡参数由固件统一取 6=EC 卡；客户端改 EC 参数时同步这 8 项，
 * 避免写入/回读比较时虚拟卡带着旧参数不一致。 */
static void syncEcSubProfileParams(QVariantList &profs)
{
    if (profs.size() < kTpProfileCount) return;
    const QVariantMap base = profs.at(6).toMap();
    static const char *paramKeys[] = {
        "tp_enabled", "tp_travel_pct", "tp_start_pct", "tp_step_ms", "tp_duration_ms",
        "tp_tap_ms", "tp_cooldown_ms", "tp_hold_ms",
    };
    for (int i = kTpBaseCardCount; i < kTpProfileCount; ++i) {
        QVariantMap m = profs.at(i).toMap();
        for (const char *k : paramKeys)
            m[QString::fromLatin1(k)] = base.value(QString::fromLatin1(k));
        profs[i] = m;
    }
}

static QVariantMap sanitizedTpProfile(const QVariantMap &in)
{
    QVariantMap d = defaultTpProfile();
    auto clampI = [&](const char *k, int lo, int hi) {
        int v = in.value(k, d.value(k)).toInt();
        if (v < lo || v > hi) v = d.value(k).toInt();
        d[k] = v;
    };
    clampI("tp_travel_pct", 10, 80);
    clampI("tp_start_pct", 50, 90);
    clampI("tp_step_ms", 4, 50);
    clampI("tp_duration_ms", 60, 1000);
    clampI("tp_tap_ms", 20, 400);
    clampI("tp_cooldown_ms", 0, 2000);
    clampI("tp_hold_ms", 0, 200);
    clampI("tp_custom_interval_ms", 4, 100);
    QVariantList pts = in.value("tp_custom_pts").toList();
    QVariantList clean;
    int maxPts = qMin(40, pts.size() / 2);
    for (int i = 0; i < maxPts * 2; ++i) {
        int v = pts.at(i).toInt();
        clean.append(qBound(0, v, 32767));
    }
    int cnt = in.value("tp_custom_count", 0).toInt();
    if (cnt < 0 || cnt > maxPts) cnt = maxPts;
    d["tp_custom_count"] = cnt;
    d["tp_custom_pts"] = clean;
    d["tp_enabled"] = 1;
    return d;
}

/* C1/C2/C3 亮度：出灯口上限与默认值（两件事，必须分开）——
 * 上限与固件 ws2812b.c 的 RGB_BRIGHTNESS_MAX_PCT 同值（12-19: 15→30）；
 * 默认 15% 与固件 key_config.c 的 default_config 同值，改上限不要动默认。
 * 放文件头供 buildDefaultKeyConfigs() 等全文使用（详见灯效测试区的说明）。 */
static const int kLedBrightnessHwCapPct = 30;
static const int kLedBrightnessDefaultPct = 15;

/* ---- 09-05: L2/L3 侧键辅助(构造器默认值 / worker JSON 兜底), 放文件头供全文使用 ---- */

/* L2/L3 默认 = 历史硬编码行为: 鼠标左/右键(与固件 default_config 一致)。
 * 09-07: 带 L 键三手势默认(模式=常规 0, 单击/双击/长按=未设置 NONE), 与固件
 * default_config 一致 —— 保证"未读取即写入"时 worker 发的是 NONE 块(显式清除),
 * 而不是 0xFF(保持设备旧值), 语义与 C 键默认完全对齐。 */
static QVariantMap defaultLKey(int mouseKeycode)
{
    QVariantMap m;
    m["action"] = "mouse";
    m["modifier"] = 0;
    m["keycode"] = mouseKeycode;
    m["l_mode"] = 0;
    m["dbl_action"] = "none"; m["dbl_modifier"] = 0; m["dbl_keycode"] = 0;
    m["lng_action"] = "none"; m["lng_modifier"] = 0; m["lng_keycode"] = 0;
    m["tap_action"] = "none"; m["tap_modifier"] = 0; m["tap_keycode"] = 0;
    return m;
}

/* 10-05: EC 键的"键盘组合"默认(按压滚动用) —— 字段结构与 defaultEcKey 完全对齐,
 * 只是 action 换成 keyboard 并带 modifier。用于 ec_cw_press_key / ec_ccw_press_key
 * 的出厂默认(LCtrl+[ / LCtrl+]), 必须与固件 key_config.c 的默认值保持一致。 */
static QVariantMap ecKeyFromShortcut(int modifier, int keycode)
{
    QVariantMap m;
    m["action"] = "keyboard";
    m["modifier"] = modifier;
    m["keycode"] = keycode;
    m["ec_mode"] = 0;
    m["dbl_action"] = "none"; m["dbl_modifier"] = 0; m["dbl_keycode"] = 0;
    m["lng_action"] = "none"; m["lng_modifier"] = 0; m["lng_keycode"] = 0;
    m["tap_action"] = "none"; m["tap_modifier"] = 0; m["tap_keycode"] = 0;
    return m;
}

/* L1 默认 = 空中鼠标开关(与固件默认一致)。手势默认同上。 */
static QVariantMap defaultL1Key()
{
    QVariantMap m;
    m["action"] = "airmouse";
    m["modifier"] = 0;
    m["keycode"] = 0;
    m["l_mode"] = 0;
    m["dbl_action"] = "none"; m["dbl_modifier"] = 0; m["dbl_keycode"] = 0;
    m["lng_action"] = "none"; m["lng_modifier"] = 0; m["lng_keycode"] = 0;
    m["tap_action"] = "none"; m["tap_modifier"] = 0; m["tap_keycode"] = 0;
    return m;
}

/* EC 默认(与固件一致): cw=滚轮上(5) press=中键(4) ccw=滚轮下(6)。
 * 09-07: 带 EC 按下模式+三手势默认(模式=常规 0, 单击/双击/长按=未设置 NONE),
 * 与固件 default_config 一致 —— 保证"未读取即写入"时 worker 发的是 NONE 块
 * (显式清除)而不是 0xFF(保持设备旧值)。旋转键(cw/ccw)不读这些字段, 存而不用。 */
static QVariantMap defaultEcKey(int keycode)
{
    QVariantMap m;
    m["action"] = "mouse";
    m["modifier"] = 0;
    m["keycode"] = keycode;
    m["ec_mode"] = 0;
    m["dbl_action"] = "none"; m["dbl_modifier"] = 0; m["dbl_keycode"] = 0;
    m["lng_action"] = "none"; m["lng_modifier"] = 0; m["lng_keycode"] = 0;
    m["tap_action"] = "none"; m["tap_modifier"] = 0; m["tap_keycode"] = 0;
    return m;
}

/* 09-07: 兜底合并 —— 旧 worker/旧固件回包缺 EC 按下模式/手势字段时补默认
 * (模式=常规 0, 三手势 NONE), 保证 QML 拿到的 map 恒含 ec_mode 与 tap/dbl/lng
 * 前缀字段。 */
static QVariantMap withEcPressGestureDefaults(QVariantMap m)
{
    if (!m.contains(QStringLiteral("ec_mode")))
        m[QStringLiteral("ec_mode")] = 0;
    const QStringList prefs = { QStringLiteral("tap_"),
                                QStringLiteral("dbl_"),
                                QStringLiteral("lng_") };
    for (const QString &pfx : prefs) {
        if (!m.contains(pfx + QStringLiteral("action")))
            m[pfx + QStringLiteral("action")] = QStringLiteral("none");
        if (!m.contains(pfx + QStringLiteral("modifier")))
            m[pfx + QStringLiteral("modifier")] = 0;
        if (!m.contains(pfx + QStringLiteral("keycode")))
            m[pfx + QStringLiteral("keycode")] = 0;
    }
    return m;
}

/* EC worker JSON 兜底(非法 -> 手势默认值)。rotation 参数保留(历史签名):
 * EC 三键/按下 MOUSE 键码统一放宽为 1..6(与固件 key_config_eckey_valid 一致,
 * 09-06 起按下手势也允许滚轮 5/6 = 每次按下滚一格)。 */
static QVariantMap sanitizedEcKey(const QVariantMap &in, const QVariantMap &def, bool rotation)
{
    (void)rotation;   /* 09-07: MOUSE 键码统一 1..6, 不再区分旋转/按下 */
    QVariantMap m = in;
    QString action = m.value("action").toString();
    if (action == "airmouse") {
        /* 09-06: EC 三手势允许"空中鼠标"动作(激活行为同 L1) */
        m["modifier"] = 0;
        m["keycode"] = 0;
        return m;
    }
    if (action == "mouse") {
        int kc = m.value("keycode").toInt();
        bool ok = (kc >= 0x01 && kc <= 0x06);
        return ok ? m : def;
    }
    if (action == "touchpad") {
        int kc = m.value("keycode").toInt();
        if (kc >= 1 && kc <= 6) {
            m["modifier"] = 0;
            return m;
        }
        return def;
    }
    if (action == "keyboard" || action == "multimedia") {
        m["modifier"] = m.value("modifier").toInt() & 0xFF;
        m["keycode"] = m.value("keycode").toInt() & 0xFF;
        return m;
    }
    if (action == "none") {
        m["modifier"] = 0;
        m["keycode"] = 0;
        return m;
    }
    return def;
}

/* worker JSON(旧固件回包缺字段/字段损坏) -> 就地兜底, 保证 QML 拿到的 map 恒有效。
 * def = 该键的默认值(mouse 类键带默认键码; L1 = airmouse)。
 * allowAirmouse: 12-21 起 L1/L2/L3 统一允许 airmouse 动作, 与固件校验一致。 */
static QVariantMap sanitizedLKey(const QVariantMap &in, const QVariantMap &def,
                                 bool allowAirmouse = false)
{
    QVariantMap m = in;
    QString action = m.value("action").toString();
    if (allowAirmouse && action == "airmouse") {
        m["modifier"] = 0;
        m["keycode"] = 0;
        return m;
    }
    if (action == "mouse") {
        int kc = m.value("keycode").toInt();
        if (kc < 1 || kc > 6)
            return def;
        m["modifier"] = 0;
    } else if (action == "touchpad") {
        int kc = m.value("keycode").toInt();
        if (kc < 1 || kc > 6)
            return def;
        m["modifier"] = 0;
    } else if (action == "keyboard" || action == "multimedia") {
        m["modifier"] = m.value("modifier").toInt() & 0xFF;
        m["keycode"] = m.value("keycode").toInt() & 0xFF;
    } else if (action == "none") {
        m["modifier"] = 0;
        m["keycode"] = 0;
    } else {
        return def;
    }
    return m;
}

static int qtKeyToHid(int key)
{
    if (key >= 0x41 && key <= 0x5A) return key - 0x41 + 4;
    if (key >= 0x30 && key <= 0x39) return key - 0x30 + 29;
    if (key >= Qt::Key_F1 && key <= Qt::Key_F12) return key - Qt::Key_F1 + 58;
    struct { int qt; int hid; } map[] = {
        {Qt::Key_Return, 40}, {Qt::Key_Enter, 40}, {Qt::Key_Escape, 41},
        {Qt::Key_Backspace, 42}, {Qt::Key_Tab, 43}, {Qt::Key_Space, 44},
        {Qt::Key_Delete, 76}, {Qt::Key_Insert, 73}, {Qt::Key_Home, 74},
        {Qt::Key_End, 77}, {Qt::Key_PageUp, 75}, {Qt::Key_PageDown, 78},
        {Qt::Key_Left, 80}, {Qt::Key_Right, 79}, {Qt::Key_Up, 82},
        {Qt::Key_Down, 81}, {Qt::Key_CapsLock, 57},
        {0, -1}
    };
    for (int i = 0; map[i].qt != 0; i++) {
        if (map[i].qt == key) return map[i].hid;
    }
    return -1;
}

/* ================= 快捷键捕获(Qt 事件过滤) ================
 * ★ 11-25 修：本段原本被 #ifndef Q_OS_WIN 整体包住，但 eventFilter /
 * onPlatformKeyEvent 在头文件里是**无条件声明**的（且 onPlatformKeyEvent 是
 * moc 会引用的槽），Windows 下就变成"有声明无定义" ⇒ LNK2019/LNK2001。
 * 这两个函数体本身与平台无关（mac 专有部分自有 #ifdef Q_OS_MACOS 保护），
 * 因此取消平台限制，全平台编译；Windows 侧不装事件过滤器，仍走全局钩子。
 * Windows 用 WH_KEYBOARD_LL 全局钩子捕获任意前台窗口按键; macOS 没有免权限的
 * 等价机制(CGEventTap 需辅助功能授权, 且会被 TCC 拦), 所以改用应用级事件过滤:
 * VibeKey 是标准 HID 键盘, 按键会作为普通 QKeyEvent 进入本应用。
 *
 * 修饰键判定: 按下的时刻从 QKeyEvent::modifiers() 反推修饰位 —— 比自行累计
 * keyPress/keyRelease 更可靠(Qt 在无文本焦点时不一定给独立的修饰键事件)。
 * 纯修饰键快捷键由"释放时仍有捕获目标且无主键"收尾(keyRelease 分支)。
 */

/* Qt::KeyboardModifier -> 与 Windows 钩子一致的修饰位。
 *
 * ⚠️ macOS 上 Qt 默认"交换 Ctrl 与 Cmd"(等价 Qt::AA_MacDontSwapCtrlAndMeta 未设
 * 的状态): 物理 Command 报成 ControlModifier, 物理 Control 报成 MetaModifier。
 * 而固件/HID 语义里 Command = GUI 键(位 0x08), Control = 位 0x01 —— 若直接用
 * mods 映射, 用户按 Cmd+J 会被写进设备成 LCtrl+J, 快捷键直接失效。故 macOS
 * 下必须反交换。
 * 左右手: Qt 的 modifiers 无法区分; 捕获时优先使用 MacModifierWatcher 提供的
 * 物理位(11-24), 这里仅作为兜底 —— 兜底无法区分左右, 统一按左键位落盘。 */
static int qtModsToBits(Qt::KeyboardModifiers mods)
{
    int bits = 0;
#ifdef Q_OS_MACOS
    // 反交换: Qt 的 ControlModifier 其实是物理 Cmd -> 0x08(LWin/GUI)
    if (mods & Qt::ControlModifier) bits |= 0x08;
    if (mods & Qt::MetaModifier)    bits |= 0x01;   // Qt 的 MetaModifier 是物理 Ctrl
#else
    if (mods & Qt::ControlModifier) bits |= 0x01;   // LCtrl
    if (mods & Qt::MetaModifier)    bits |= 0x08;   // LWin / Super
#endif
    if (mods & Qt::ShiftModifier)   bits |= 0x02;   // LShift
    if (mods & Qt::AltModifier)     bits |= 0x04;   // LAlt
    return bits;
}

/* Qt 键值 -> HID usage。qtKeyToHid 已覆盖字母/数字/F1-F12/方向键等主键,
 * 这里补上符号键(macOS 上常用)与修饰键自身。 */
static int qtKeyToHidExtended(int key)
{
    const int hid = qtKeyToHid(key);
    if (hid >= 0)
        return hid;
    struct { int qt; int hid; } map[] = {
        /* 符号键: 按 US 布局对应 HID usage */
        {Qt::Key_Minus, 45}, {Qt::Key_Equal, 46}, {Qt::Key_BracketLeft, 47},
        {Qt::Key_BracketRight, 48}, {Qt::Key_Backslash, 49},
        {Qt::Key_Semicolon, 51}, {Qt::Key_Apostrophe, 52},
        {Qt::Key_QuoteLeft, 53}, {Qt::Key_Comma, 54},
        {Qt::Key_Period, 55}, {Qt::Key_Slash, 56},
        {Qt::Key_Print, 70}, {Qt::Key_ScrollLock, 71}, {Qt::Key_Pause, 72},
        {Qt::Key_Menu, 118},
        /* 修饰键自身(纯修饰键快捷键) */
        {Qt::Key_Control, 224}, {Qt::Key_Shift, 225},
        {Qt::Key_Alt, 226}, {Qt::Key_Meta, 227},
        {0, -1}
    };
    for (int i = 0; map[i].qt != 0; i++) {
        if (map[i].qt == key) return map[i].hid;
    }
    return -1;
}

bool KeyConfigManager::eventFilter(QObject *watched, QEvent *event)
{
    Q_UNUSED(watched);
    // 只在捕获中处理, 其余事件一律放行
    if (m_captureIndex == -1)
        return QObject::eventFilter(watched, event);

    switch (event->type()) {
    case QEvent::KeyPress:
    case QEvent::KeyRelease:
        onPlatformKeyEvent(static_cast<const QKeyEvent *>(event));
        /* 捕获期间吃掉按键: 不让 Esc/回车/空格 等泄漏到界面控件
         * (比如触发弹窗关闭、按钮按下)。 */
        return true;
    default:
        break;
    }
    return QObject::eventFilter(watched, event);
}

void KeyConfigManager::onPlatformKeyEvent(const QKeyEvent *ke)
{
    if (!ke || m_captureIndex == -1)
        return;
    if (ke->isAutoRepeat())
        return;   // 长按不重复触发

    const bool press = (ke->type() == QEvent::KeyPress);
    const int key = ke->key();
#ifdef Q_OS_MACOS
    /* 11-24: 优先用 AppKit 监听到的物理左右位(Qt 的 modifiers 只有类型,
     * 会把右 Option/Command 记成左手位); 一个修饰键都没按时再退回 generic 位。 */
    const int physicalMods = MacModifierWatcher::currentBits();
    const int modBits = physicalMods != 0 ? physicalMods : qtModsToBits(ke->modifiers());
#else
    const int modBits = qtModsToBits(ke->modifiers());
#endif

    /* 修饰键自身按下: 只记位, 等释放时由"无主键"分支收尾 */
    const bool isModifierKey = (key == Qt::Key_Control || key == Qt::Key_Shift
                                || key == Qt::Key_Alt || key == Qt::Key_Meta);

    if (press) {
        m_platformMods = modBits;
        if (isModifierKey) {
            qDebug() << "[Capture/mac] modifier down:" << key << "mods=" << modBits;
            return;
        }
        /* 主键到达: 取消可能已挂起的纯修饰键收尾(主键优先) */
#ifdef Q_OS_MACOS
        m_macModGrace.stop();
        m_macPendingMods = 0;
#endif
        /* Esc: 取消捕获(与 Windows 上点第二次/Esc 的交互习惯一致) */
        const int hid = qtKeyToHidExtended(key);
        if (hid < 0) {
            qDebug() << "[Capture/mac] unmapped key:" << key;
            return;
        }
        if (key == Qt::Key_Escape) {
            cancelCapture();
            return;
        }
        qDebug() << "[Capture/mac] key down: Qt=" << key << "hid=" << hid
                 << "mods=" << m_platformMods;
        finishCapture(m_platformMods, hid);
        return;
    }

    /* 释放分支: 纯修饰键(无主键)才在此收尾。
     * 有主键的情况已在 KeyPress 里 finishCapture, m_captureIndex 已置 -1。 */
    if (isModifierKey && m_captureIndex != -1) {
        const int saved = m_platformMods;
        m_platformMods = modBits;   // 用释放时刻的剩余修饰位(可能已清掉自己)
        if (saved != 0) {
            qDebug() << "[Capture/mac] pure modifier shortcut: bits=" << saved;
            finishCapture(saved, 0);   /* 与 Windows onModifierTimeout 同语义 */
        }
    }
}

#ifdef Q_OS_MACOS
/* 11-24: 物理修饰键按下/抬起 -> 捕获态峰值/宽限(事件驱动, 与 60ms 轮询互补)。
 * 按下时记录峰值; 全部松开后开宽限窗口, 期间来了主键则主键优先;
 * 宽限过期仍无主键 => 纯修饰键组合(与 Windows 500ms 语义一致)。
 * 注意: 只改成员/定时器, 不在这里同步调 finishCapture —— 该回调发生在 AppKit
 * 派发事件的过程中, 延迟到 grace 定时器再落盘, 避免重入 Qt/QML。 */
void KeyConfigManager::onMacPhysicalModsChanged(int bits)
{
    if (m_captureIndex == -1)
        return;
    if (bits != 0) {
        m_macPeakMods = bits;
        m_macPendingMods = 0;
        m_macModGrace.stop();
    } else if (m_macPeakMods != 0) {
        m_macPendingMods = m_macPeakMods;
        m_macPeakMods = 0;
        m_macModGrace.start();
    }
}

/* 裸修饰键(只按 Cmd / Ctrl / Shift / Alt)在 macOS 上不产生 KeyPress ——
 * QKeyEvent 只在 Ctrl+Tab 等被系统转义的情况下出现, 单独按下只改 flagsChanged。
 * 为了让"纯修饰键 = 合法快捷键"(Windows onModifierTimeout 的语义)在 macOS
 * 同样成立, 这里用 QGuiApplication::queryKeyboardModifiers() 轮询:
 *   阶段1(仍按住): 持续抬高峰值 m_macPeakMods
 *   阶段2(全松开): 峰值转 m_macPendingMods, 开宽限窗口(120ms)
 *   阶段3(宽限超时仍无主键): 判为纯修饰键组合并收尾
 * 宽限窗口的作用: 用户"Cmd 还没松完就按 J"时主键优先, 不会被提前截断。 */
void KeyConfigManager::pollPlatformMods()
{
    if (m_captureIndex == -1)
        return;
    /* 11-24: 优先用 MacModifierWatcher 的物理左右位; 它没记录到任何修饰键时
     * (极端情况下漏了 flagsChanged)再退回 Qt 的 generic 位兜底。 */
    int bits = MacModifierWatcher::currentBits();
    if (bits == 0)
        bits = qtModsToBits(QGuiApplication::queryKeyboardModifiers());
    if (bits != 0) {
        m_macPeakMods = bits;
        m_macPendingMods = 0;
        m_macModGrace.stop();      // 又按下了, 撤销挂起
        return;
    }
    /* 全松开: 若本轮确实按下过修饰键, 交给宽限窗口收尾 */
    if (m_macPeakMods != 0) {
        m_macPendingMods = m_macPeakMods;
        m_macPeakMods = 0;
        m_macModGrace.start();
    }
}

void KeyConfigManager::onPlatformModGraceExpired()
{
    if (m_captureIndex == -1 || m_macPendingMods == 0)
        return;
    const int bits = m_macPendingMods;
    m_macPendingMods = 0;
    qDebug() << "[Capture/mac] pure modifier (polled): bits=" << bits;
    finishCapture(bits, 0);
}
#endif   // Q_OS_MACOS

#ifdef Q_OS_WIN
static int vkToHid(int vk)
{
    if (vk >= 'A' && vk <= 'Z') return vk - 'A' + 4;
    if (vk >= '0' && vk <= '9') return vk - '0' + 29;
    if (vk >= VK_F1 && vk <= VK_F12) return vk - VK_F1 + 58;
    struct { int vk; int hid; } map[] = {
        {VK_RETURN, 40}, {VK_ESCAPE, 41}, {VK_BACK, 42}, {VK_TAB, 43},
        {VK_SPACE, 44}, {VK_DELETE, 76}, {VK_INSERT, 73}, {VK_HOME, 74},
        {VK_END, 77}, {VK_PRIOR, 75}, {VK_NEXT, 78},
        {VK_LEFT, 80}, {VK_RIGHT, 79}, {VK_UP, 82}, {VK_DOWN, 81},
        {VK_CAPITAL, 57},
        {VK_OEM_3, 53}, {VK_OEM_MINUS, 45}, {VK_OEM_PLUS, 46},
        {VK_OEM_4, 47}, {VK_OEM_6, 48}, {VK_OEM_5, 49},
        {VK_OEM_1, 51}, {VK_OEM_7, 52},
        {VK_OEM_COMMA, 54}, {VK_OEM_PERIOD, 55}, {VK_OEM_2, 56},
        {0, -1}
    };
    for (int i = 0; map[i].vk != 0; i++) {
        if (map[i].vk == vk) return map[i].hid;
    }
    return -1;
}

LRESULT CALLBACK KeyConfigManager::keyboardHookProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    if (nCode >= 0 && g_hookInstance) {
        KBDLLHOOKSTRUCT *p = reinterpret_cast<KBDLLHOOKSTRUCT *>(lParam);
        int vk = p->vkCode;
        const bool capturing = (g_hookInstance->m_captureIndex != -1);
        const bool appActive = (QGuiApplication::applicationState() == Qt::ApplicationActive);
        /* 只放行按键，不拦截输入。非捕获且应用不在前台时不做任何跟踪
         * （钩子本身也会被 syncKeyboardHook 摘掉，这里只是竞态兜底）。 */
        if (!capturing && !appActive) {
            g_hookInstance->m_captureMods = 0;
            return CallNextHookEx(nullptr, nCode, wParam, lParam);
        }

        // 手动跟踪修饰键状态（WH_KEYBOARD_LL中GetAsyncKeyState不可靠）
        bool isLeftMod = (vk == VK_LCONTROL || vk == VK_LSHIFT || vk == VK_LMENU || vk == VK_LWIN);
        bool isRightMod = (vk == VK_RCONTROL || vk == VK_RSHIFT || vk == VK_RMENU || vk == VK_RWIN);
        bool isGenericMod = (vk == VK_CONTROL || vk == VK_SHIFT || vk == VK_MENU);
        bool isWinKey = (vk == VK_LWIN || vk == VK_RWIN);

        if (isLeftMod || isRightMod || isGenericMod || isWinKey) {
            int bit = 0;
            // 直接左右 VK 码
            if (vk == VK_LCONTROL) bit = 0x01;
            else if (vk == VK_LSHIFT) bit = 0x02;
            else if (vk == VK_LMENU) bit = 0x04;
            else if (vk == VK_LWIN) bit = 0x08;
            else if (vk == VK_RCONTROL) bit = 0x10;
            else if (vk == VK_RSHIFT) bit = 0x20;
            else if (vk == VK_RMENU) bit = 0x40;
            else if (vk == VK_RWIN) bit = 0x80;
            // 通用 VK 码：用 LLKHF_EXTENDED 标志区分左右
            else if (isGenericMod) {
                bool extended = (p->flags & LLKHF_EXTENDED) != 0;
                if (vk == VK_CONTROL) bit = extended ? 0x10 : 0x01;
                else if (vk == VK_SHIFT) bit = extended ? 0x20 : 0x02;
                else if (vk == VK_MENU) bit = extended ? 0x40 : 0x04;
            }

            if (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN) {
                g_hookInstance->m_captureMods |= bit;
                /* 只有捕获中才需要"纯修饰键 500ms 超时"计时；非捕获时跟踪位仅用于
                 * 前台物理快捷键识别（Ctrl+C 之类），不启动定时器也不刷日志。 */
                if (capturing) {
                    g_hookInstance->m_lastMod = g_hookInstance->m_captureMods;
                    g_hookInstance->m_modifierTimer.start(500);
                    qDebug() << "[Hook] modifier pressed: mod=" << g_hookInstance->m_lastMod << "vk=" << vk;
                }
            } else if (wParam == WM_KEYUP || wParam == WM_SYSKEYUP) {
                g_hookInstance->m_captureMods &= ~bit;
            }
            return CallNextHookEx(nullptr, nCode, wParam, lParam);
        }

        // 非修饰键按下：捕获模式写入配置；非捕获模式识别物理按键并弹出设置
        if (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN) {
            int hidCode = vkToHid(vk);
            if (hidCode >= 0) {
                int ki = g_hookInstance->m_captureIndex;
                int mod = g_hookInstance->m_captureMods;
                if (ki != -1) {
                    qDebug() << "[Hook] key pressed: vk=" << vk << "hid=" << hidCode << "mod=" << mod << "target=" << ki;
                    g_hookInstance->finishCapture(mod, hidCode);
                } else {
                    int found = g_hookInstance->findKeyIndexByHid(mod, hidCode);
                    // 只在应用处于前台时触发，避免干扰其它程序
                    if (found >= 0 && QGuiApplication::applicationState() == Qt::ApplicationActive) {
                        qDebug() << "[Hook] physical key detected: keyIndex=" << found << "mod=" << mod << "hid=" << hidCode;
                        emit g_hookInstance->physicalKeyPressed(found);
                    }
                }
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

void KeyConfigManager::onModifierTimeout()
{
    if (m_captureIndex == -1) return;
    qDebug() << "[Hook] modifier timeout: captureIndex=" << m_captureIndex << "lastMod=" << m_lastMod;
    int mod = m_lastMod;
    if (mod != 0)
        finishCapture(mod, 0);   /* 纯修饰键(无主键)也是合法快捷键 */
}

/* 仅当需要时安装 WH_KEYBOARD_LL：
 *   - 捕获进行中：必须全局钩子，无论窗口是否在前台（保证捕获期间组合键可靠）；
 *   - 应用处于前台且未捕获：支持"按设备已配置快捷键 -> 自动打开对应键设置"；
 *   - 应用退到后台且未捕获：卸掉钩子，不做任何后台全局键盘监听。 */
void KeyConfigManager::syncKeyboardHook()
{
    const bool want = (m_captureIndex != -1)
            || (qApp && QGuiApplication::applicationState() == Qt::ApplicationActive);
    if (want && !m_keyboardHook) {
        g_hookInstance = this;
        m_keyboardHook = SetWindowsHookExW(WH_KEYBOARD_LL, keyboardHookProc,
                                           GetModuleHandleW(nullptr), 0);
    } else if (!want && m_keyboardHook) {
        UnhookWindowsHookEx(m_keyboardHook);
        m_keyboardHook = nullptr;
    }
}
#endif


KeyConfigManager::KeyConfigManager(QObject *parent)
    : QObject(parent)
    , m_portDetector(nullptr)
    , m_lightMonitor(nullptr)   /* 09-03: 由 main.cpp 经 setLightMonitor 注入 */
    , m_process(nullptr)
    , m_busy(false)
    , m_lastDone(false)
    , m_bleConfigOp(false)  /* 09-03: 当前进程非 BLE 配置 */
    , m_bleConfigBridge(false)  /* 12-25: 默认不走 serve 文件桥 */
    , m_pendingReadRequested(false)  /* 12-25: 默认无排队读取 */
    , m_workerTimedOut(false)
    , m_bleAutoReadPending(false) /* 09-03: 非 BLE 自动读 */
    , m_captureIndex(-1)
    , m_captureMods(0)
    , m_prevMods(0)
    , m_prevKeyState{}
    , m_airMouseMode(1)   /* 默认：按住移动 (hold)，与固件 default_config 一致 */
    , m_airMouseSpeed(1)
    , m_slot(0)           /* 08-27: 默认编辑槽1 */
    , m_sleepMin(45)      /* 08-27: 默认 45 分钟空闲休眠(与固件 default_config 一致) */
    , m_autoReadDone(false) /* 08-31: 尚未自动读取 */
    , m_configRead(false) /* 08-31: 尚未读到有效配置 */
    , m_hideCardsIfReadFails(false)
    , m_shakeEnabled(0)     /* 09-03: 摇一摇默认关(与固件一致: 升级后行为不变) */
    , m_shakeSens(1)        /* 09-03: 默认"适中"(与固件 KEY_CONFIG_SHAKE_SENS_DEFAULT 一致) */
    , m_shakeAction("none") /* 09-03: 默认不触发任何键 */
    , m_shakeModifier(0)
    , m_shakeKeycode(0)
    , m_l2Key({})           /* 09-05: L2/L3 默认在下方构造体赋值(鼠标左/右键) */
    , m_l3Key({})
#ifdef Q_OS_WIN
    , m_keyboardHook(nullptr)
    , m_modifierTimer()
    , m_lastMod(0)
#else
    , m_platformMods(0)
#endif
    , m_currentOp(OP_NONE)
    , m_previewProcess(nullptr)
{
    m_previewTimer.setInterval(40);   // ~25Hz 上限，避免拖拽时刷爆设备
    m_previewTimer.setSingleShot(false);
    connect(&m_previewTimer, &QTimer::timeout, this, &KeyConfigManager::onPreviewTick);
    m_previewTimer.start();

    /* 自动读取延迟器：设备一连上并不立刻读，而是等 150ms 让 QML 的 Connections
     * 完全建立好再接 configReadComplete；否则首帧连接如果发生得太早，QML 还没
     * 准备好，读到的配置不会显示在界面上。 */
    m_autoReadTimer.setSingleShot(true);
    m_autoReadTimer.setInterval(150);
    /* 10-04: 改走 tryAutoRead()（原来是直接 readConfig）——
     * 需要在里面判断"serve 是否就绪"，serve 未就绪就再等等（见 onLightChannelChanged）。 */
    connect(&m_autoReadTimer, &QTimer::timeout, this, &KeyConfigManager::tryAutoRead);

    /* 12-25: worker 卡死兜底。正常 BLE 读/写 <1s，桥接空闲唤醒最多 ~4s；
     * 15s 仍未退出就强杀并给用户明确失败提示，避免 UI 永久停在"正在处理中"。 */
    m_workerWatchdog.setSingleShot(true);
    m_workerWatchdog.setInterval(15000);
    connect(&m_workerWatchdog, &QTimer::timeout, this, [this]() {
        if (!m_process || m_process->state() == QProcess::NotRunning)
            return;
        qWarning() << "[KeyConfig] worker 响应超时(15s)，强制结束";
        m_workerTimedOut = true;
        m_process->kill();
    });

    for (int i = 0; i < 3; i++) {
        QJsonObject obj;
        obj["id"] = i;
        obj["name"] = KEY_NAMES[i];
        obj["action"] = "keyboard";
        obj["modifier"] = 0;
        obj["keycode"] = 0;
        obj["rgb_enabled"] = true;
        obj["rgb_color"] = 0x20A0FF;
        obj["rgb_brightness"] = kLedBrightnessDefaultPct;   /* 默认亮度 15%（与上限 30 解耦），与固件 default_config 一致 */
        /* 09-07: 双击/长按默认未设置(固件读到 0xFF/NONE 均不触发) */
        obj["dbl_action"] = "none";
        obj["dbl_modifier"] = 0;
        obj["dbl_keycode"] = 0;
        obj["lng_action"] = "none";
        obj["lng_modifier"] = 0;
        obj["lng_keycode"] = 0;
        /* 09-07: 手势"单击"独立于常规键(keys[] 主键另存 action/modifier/keycode)。
         * 常规(直通)模式编辑主键; 手势模式"单击"编辑 tap_* —— 两者互不干扰。 */
        obj["tap_action"] = "none";
        obj["tap_modifier"] = 0;
        obj["tap_keycode"] = 0;
        obj["c_mode"] = 0;   /* 09-07: 显式模式默认"常规(直通)" —— 按下即发/松开即发, 与历史行为一致 */
        m_keyConfigs.append(obj);
    }

    /* 09-05: L2/L3 默认 = 历史硬编码行为(鼠标左/右键), L1 默认 = 空中鼠标开关 */
    m_l2Key = defaultLKey(1);
    m_l3Key = defaultLKey(2);
    m_l1Key = defaultL1Key();
    m_ecCwKey = defaultEcKey(5);
    m_ecPressKey = defaultEcKey(4);
    /* 10-05 出厂默认 = 【手势模式】(ec_mode=1) —— 与固件 key_config.c 的
     * ec_press_mode=1 / ec_press_tap_key 一致:
     *   单击 = 鼠标中键(与常规模式体验一致, 老用户无感);
     *   双击/长按 = 未设置, 留给用户自定义。 */
    m_ecPressKey["ec_mode"]     = 1;
    m_ecPressKey["tap_action"]  = "mouse";
    m_ecPressKey["tap_modifier"] = 0;
    m_ecPressKey["tap_keycode"] = 4;
    m_ecCcwKey = defaultEcKey(6);
    /* 10-05 按压滚动(按住旋钮旋转) 出厂默认 = LCtrl+[ / LCtrl+]:
     * 与固件 key_config.c 的 ec_cw_press_key/ec_ccw_press_key 默认严格一致
     * (KEY_ACTION_KEYBOARD, modifier=0x01, keycode=0x2F('[') / 0x30(']'))。 */
    m_ecCwPressKey = ecKeyFromShortcut(0x01, 0x2F);
    m_ecCcwPressKey = ecKeyFromShortcut(0x01, 0x30);
    for (int i = 0; i < kTpProfileCount; ++i)
        m_tpProfiles.append(defaultTpProfile());

#ifdef Q_OS_WIN
    g_hookInstance = this;
    connect(qApp, &QGuiApplication::applicationStateChanged, this,
            [this](Qt::ApplicationState) { syncKeyboardHook(); });
    syncKeyboardHook();
#else
    /* macOS/Linux: 装应用级事件过滤器替代全局钩子。用 qApp 而非 this 作为
     * 父对象安装 —— 事件从 QQuickWindow 派发, 只有应用级过滤能保证收到。 */
    qApp->installEventFilter(this);
#ifdef Q_OS_MACOS
    /* 11-24: 物理修饰键左右手追踪 —— Qt 的 modifiers 只有类型, 捕获右 Option/
     * 右 Command 时只能落到左手位。本地 NSEvent 监视器读 flagsChanged.keyCode,
     * 不需要辅助功能/输入监控授权(只接收本应用的事件)。 */
    MacModifierWatcher::install([this](int bits) { onMacPhysicalModsChanged(bits); });
    /* 裸修饰键轮询(见 pollPlatformMods 注释)。只在捕获期间运行。 */
    m_macModPoll.setInterval(60);
    connect(&m_macModPoll, &QTimer::timeout, this, &KeyConfigManager::pollPlatformMods);
    m_macModGrace.setSingleShot(true);
    m_macModGrace.setInterval(120);
    connect(&m_macModGrace, &QTimer::timeout,
            this, &KeyConfigManager::onPlatformModGraceExpired);
#endif
#endif
}

KeyConfigManager::~KeyConfigManager()
{
    m_previewTimer.stop();
#ifdef Q_OS_WIN
    if (m_keyboardHook) {
        UnhookWindowsHookEx(m_keyboardHook);
        m_keyboardHook = nullptr;
    }
    g_hookInstance = nullptr;
#endif
#ifndef Q_OS_WIN
    qApp->removeEventFilter(this);
#endif
#ifdef Q_OS_MACOS
    MacModifierWatcher::uninstall();
#endif
    m_workerWatchdog.stop();
    if (m_process && m_process->state() != QProcess::NotRunning) {
        m_process->kill();
        m_process->waitForFinished(2000);
    }
    if (m_previewProcess && m_previewProcess->state() != QProcess::NotRunning) {
        m_previewProcess->kill();
        m_previewProcess->waitForFinished(2000);
    }
}

QString KeyConfigManager::ensurePython()
{
    /* 12-19: 默认全部走原生 worker；只有 VIBEKEY_LEGACY_PY_WORKERS=1 才懒解析系统 Python */
    if (m_pythonPath.isEmpty())
        m_pythonPath = WorkerRuntime::legacyPythonPath();
    return m_pythonPath;
}

QString KeyConfigManager::findWorkerScript()
{
    QString appDir = QCoreApplication::applicationDirPath();
    QString scriptName = "config_worker.py";

    QString path1 = appDir + "/" + scriptName;
    if (QFile::exists(path1)) return path1;

    // scripts now live in workers/
    QString path1w = appDir + "/workers/" + scriptName;
    if (QFile::exists(path1w)) return path1w;

    QString path2 = appDir + "/../" + scriptName;
    if (QFile::exists(path2)) return path2;

    QString path2w = appDir + "/../workers/" + scriptName;
    if (QFile::exists(path2w)) return path2w;

    QString path3 = appDir + "/../../" + scriptName;
    if (QFile::exists(path3)) return path3;

    QString path4 = appDir + "/../../../" + scriptName;
    if (QFile::exists(path4)) return path4;

    return scriptName;
}

/* 09-03: BLE 通道配置 worker(一次性进程: 连接 -> 读写配置 -> 断开)。
 * 与 findWorkerScript 同策略搜索(workers/ 或 appDir 平级)。
 *
 * macOS 用独立实现 `ble_config_worker_mac.py`：原版依赖 Windows UWP 的
 * `winrt.windows.devices.bluetooth`，macOS 上无法运行。新版走 bleak/
 * CoreBluetooth 访问同一个 0xFF00 服务，帧格式复用 config_worker 的编解码，
 * 命令行接口与 Windows 版一致，故此处只需换脚本名。 */
QString KeyConfigManager::findBleConfigWorker()
{
    QString appDir = QCoreApplication::applicationDirPath();
#ifdef Q_OS_MACOS
    QString scriptName = "ble_config_worker_mac.py";
#else
    QString scriptName = "ble_config_worker.py";
#endif
    QStringList searchPaths = {
        appDir + "/" + scriptName,
        appDir + "/workers/" + scriptName,
        appDir + "/../" + scriptName,
        appDir + "/../workers/" + scriptName,
        appDir + "/../../" + scriptName,
        appDir + "/../../../" + scriptName,
    };
    for (const QString &p : searchPaths) {
        if (QFile::exists(p)) return p;
    }
    return scriptName;
}

/* 09-03: 统一 worker 启动(USB/BLE 双通道共用)。
 * 读/写/重置与预览共用一套进程生命周期管理, 消除三处重复代码。 */
void KeyConfigManager::launchWorker(const QStringList &args, bool viaServeBridge)
{
    m_configStderrBuf.clear();   /* 12-13: 每个 worker 独立收集, 不串上一次的失败 */
    m_workerTimedOut = false;
    /* 12-28: 陀螺仪校准 worker 会等待用户完成两次划动（最长约 30s），看门狗放宽到 70s */
    if (m_currentOp == OP_GYRO_CAL)
        m_workerWatchdog.start(70000);
    else if (m_bleConfigOp)
        /* 蓝牙配置读/写要串行跑 READ + 15 张触摸板 profile 等十几条命令，
         * 偶发一次 notify 超时重发就会拉长到 15s 以上，给足窗口避免误杀。 */
        m_workerWatchdog.start(45000);
    else
        m_workerWatchdog.start();
    m_process = new QProcess(this);
    if (viaServeBridge) {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("VIBEKEY_BLE_BRIDGE"), QStringLiteral("1"));
        m_process->setProcessEnvironment(env);
    }
    connect(m_process, &QProcess::readyReadStandardOutput, this, &KeyConfigManager::onProcessReadyRead);
    connect(m_process, &QProcess::readyReadStandardError, this, [this]() {
        /* 12-13: 之前只 qDebug 到日志, UI 完全看不到 —— 失败原因全在 stderr,
         * 于是界面只能显示空洞的"无响应"。现在同时缓存供失败时提取。 */
        QByteArray chunk = m_process->readAllStandardError();
        m_configStderrBuf.append(chunk);
        qDebug() << "Config stderr:" << QString::fromUtf8(chunk).trimmed();
    });
    connect(m_process, &QProcess::finished, this, &KeyConfigManager::onProcessFinished);
    connect(m_process, &QProcess::errorOccurred, this, &KeyConfigManager::onProcessError);
    m_process->setWorkingDirectory(QCoreApplication::applicationDirPath());
    /* 12-19: USB 的 config_worker.py → 原生 vibekey_worker config；
     * BLE 的 ble_config_worker*.py → 原生 vibekey_worker ble-config；
     * VIBEKEY_LEGACY_PY_WORKERS=1 时才退回系统 Python 跑旧脚本。 */
    const QString script = args.value(0);
    const QString scriptBase = QFileInfo(script).fileName();
    if (!WorkerRuntime::legacyPythonWorkers()
        && WorkerRuntime::isNativeBleConfigScript(scriptBase)) {
        WorkerRuntime::startWorker(m_process, m_pythonPath, QStringLiteral("ble-config"), script, args.mid(1));
    } else if (!WorkerRuntime::legacyPythonWorkers()
               && scriptBase == QLatin1String("config_worker.py")) {
        WorkerRuntime::startWorker(m_process, m_pythonPath, QStringLiteral("config"), script, args.mid(1));
    } else {
        m_process->start(ensurePython(), args);
    }
}

/* 12-13: 从 worker stderr 里提取一条可读的失败原因。
 * worker 的错误行形如 "ERROR: no notify response within 6.0s (mtu=0)"、
 * "ERROR: cfg chars not found: BLE 链路未加密(AccessDenied), ..."。
 * 只取第一条 ERROR 行(最贴近根因), 去掉前缀并限长, 避免把整段刷屏日志塞给 UI。 */
static QString extractWorkerError(const QByteArray &stderrBuf)
{
    const QStringList lines = QString::fromUtf8(stderrBuf).split('\n', Qt::SkipEmptyParts);
    for (const QString &raw : lines) {
        const QString line = raw.trimmed();
        if (!line.contains("ERROR", Qt::CaseInsensitive))
            continue;
        QString msg = line;
        int pos = msg.indexOf("ERROR", Qt::CaseInsensitive);
        if (pos > 0)
            msg = msg.mid(pos);              // 丢掉 "[ble-mac]" 之类的前缀
        if (msg.startsWith("ERROR:", Qt::CaseInsensitive))
            msg = msg.mid(6).trimmed();
        if (!msg.isEmpty())
            return msg.length() > 160 ? msg.left(160) + "…" : msg;
    }
    return QString();
}

/* 09-03: BLE 配置独占会话入口。Windows 同一 BLE 设备的 GATT 连接一次只容一个
 * 客户端进程 —— 先暂停 LightMonitor 的常驻 serve(它占着连接会让本 worker 的
 * 服务发现失败), worker 结束后由 finishBleConfigIfNeeded 恢复 serve。 */
void KeyConfigManager::launchBleConfig(const QStringList &args)
{
    /* 12-25: 常驻 serve 就绪时不再杀 serve。杀掉 serve 会释放唯一的 GATT 客户端，
     * Windows 不发正常断开，设备侧等不到包约几十秒报 reason=8(conn timeout) 断连；
     * 改为让 worker 通过文件桥复用 serve 已持有的 0xFF03/0xFF04。 */
    const bool bridge = !WorkerRuntime::legacyPythonWorkers()
            && m_lightMonitor && m_lightMonitor->bleServeUsable();
    if (m_lightMonitor && !bridge)
        m_lightMonitor->pauseBleServe();
    m_bleConfigOp = true;
    m_bleConfigBridge = bridge;
    launchWorker(args, bridge);
}

/* 09-03: BLE 配置 worker 结束(成功/失败/崩溃)统一收尾: 恢复 LED serve。 */
void KeyConfigManager::finishBleConfigIfNeeded()
{
    if (!m_bleConfigOp)
        return;
    m_bleConfigOp = false;
    if (m_lightMonitor && !m_bleConfigBridge)
        m_lightMonitor->resumeBleServe();
    m_bleConfigBridge = false;
}

/* 12-25: busy 期间用户点了读取 -> 当前操作收尾后自动补读一次。
 * 避免"正在处理中..."点了没反应、也没有任何反馈。 */
void KeyConfigManager::maybeRunPendingRead()
{
    if (!m_pendingReadRequested)
        return;
    if ((m_process && m_process->state() != QProcess::NotRunning) || m_busy)
        return;
    m_pendingReadRequested = false;
    QTimer::singleShot(80, this, [this]() {
        if ((m_process && m_process->state() != QProcess::NotRunning) || m_busy) {
            m_pendingReadRequested = true;
            return;
        }
        readConfig();
    });
}

/* 09-03: 当前是否应走 BLE 通道(蓝牙已连, 且无 USB —— USB 永远优先)。 */
bool KeyConfigManager::bleChannelLive() const
{
    return m_lightMonitor && m_lightMonitor->channel() == QStringLiteral("ble");
}

/* 从共享探测器取当前识别到的 VibeKey 设备端口 */
QString KeyConfigManager::currentPort()
{
    return m_portDetector ? m_portDetector->devicePort() : QString();
}

void KeyConfigManager::setPortDetector(PortDetector *detector)
{
    m_portDetector = detector;
    if (!m_portDetector)
        return;

    /* 08-31: 设备一连上就自动读一次按键配置。
     * 与 setSlot() 的"切槽即读"保持一致：连上后界面立刻显示设备真实配置，
     * 不必手动点"读取"，也避免停留在上一次的陈旧数据。
     * Qt::UniqueConnection 防止重复注入时接多次。 */
    connect(m_portDetector, &PortDetector::deviceConnectedChanged,
            this, &KeyConfigManager::onDeviceConnectedChanged,
            Qt::UniqueConnection);
    /* 08-31: 设备槽位变化（用户在设备端按切槽键）-> 同步更新上位机显示 */
    connect(m_portDetector, &PortDetector::deviceSlotChanged,
            this, &KeyConfigManager::onDeviceSlotChanged,
            Qt::UniqueConnection);

    /* 竞态兜底：探测是异步的，若本注入发生在探测完成之后（设备早已在线），
     * deviceConnectedChanged 不会再触发一次，这里立即补读。 */
    if (m_portDetector->deviceConnected())
        onDeviceConnectedChanged();
}

void KeyConfigManager::setLightMonitor(LightMonitor *monitor)
{
    m_lightMonitor = monitor;
    if (!m_lightMonitor)
        return;
    /* 09-03: BLE 通道变化 -> 未插 USB 时蓝牙连上自动读配置 / 全断复位标记。
     * 插着 USB 的场景自动读由 PortDetector(deviceConnectedChanged) 驱动, 不重复。 */
    connect(m_lightMonitor, &LightMonitor::channelChanged,
            this, &KeyConfigManager::onLightChannelChanged,
            Qt::UniqueConnection);
    /* ★ 10-04: serve READY 信号 —— 启动自动读据此从"定时 150ms 就读"
     * 改为"等 serve 握手完成再读"，否则会杀掉正在连接中的 serve ⇒ AccessDenied。 */
    connect(m_lightMonitor, &LightMonitor::bleServeReadyChanged,
            this, &KeyConfigManager::onBleServeReady,
            Qt::UniqueConnection);
    /* 12-13: serve 意外退出后自愈重启成功 -> 复位自动读标记并重读一次。
     * QueuedConnection: 信号在 serve READY 行解析时同步发出，此刻上层可能仍在
     * 上一次 readConfig 的收尾流程里，直接调会被 busy 守卫挡掉。 */
    connect(m_lightMonitor, &LightMonitor::bleServeRestarted,
            this, &KeyConfigManager::onBleServeRestarted,
            Qt::UniqueConnection);
    /* 竞态兜底: 注入发生在 BLE 早已连上的情形(同 setPortDetector 的补读)。 */
    if (m_lightMonitor->channel() == QStringLiteral("ble"))
        onLightChannelChanged();
}

/* ★ 10-04: 自动读的统一入口（m_autoReadTimer 的槽）。
 * serve 尚未 READY 时**继续等**（重新起一个长一点的定时器），
 * 最多等 BLE_AUTO_READ_MAX_WAIT_MS；超时后无论如何都读，避免永远停在"未读"。 */
void KeyConfigManager::tryAutoRead()
{
    if (!m_bleAutoReadWaitingServe) {
        readConfig();          // 非等待态（USB 或已就绪）：直接读
        return;
    }
    if (m_lightMonitor && m_lightMonitor->bleServeUsable()) {
        doBleAutoRead();
        return;
    }
    if (QDateTime::currentMSecsSinceEpoch() - m_bleAutoReadWaitStart < BLE_AUTO_READ_MAX_WAIT_MS) {
        m_autoReadTimer.start(BLE_AUTO_READ_RETRY_MS);   // 还没就绪，继续等
        return;
    }
    qWarning("[KeyConfig] serve 等待超时(未收到 READY)，仍尝试读取配置");
    m_bleAutoReadWaitingServe = false;
    doBleAutoRead();
}

/* ★ 10-04: 真正执行 BLE 自动读（serve 已就绪，或已超时兜底）。 */
void KeyConfigManager::doBleAutoRead()
{
    m_bleAutoReadWaitingServe = false;
    m_autoReadTimer.stop();
    /* 09-03: 自动读用 0xFF=设备当前激活槽(读"生效配置"并同步 UI 槽 tab);
     * 用户手动点槽 tab/读取按钮则走 readConfig() 的 m_slot 分支(任意槽可读)。 */
    m_bleAutoReadPending = true;
    setStatus("BLE 已连接，正在读取...");
    readConfig();
}

/* ★ 10-04: serve 握手完成信号 —— 若正在等它，立刻读配置。 */
void KeyConfigManager::onBleServeReady()
{
    if (!m_bleAutoReadWaitingServe)
        return;
    if (m_lightMonitor && m_lightMonitor->bleServeUsable()) {
        qDebug() << "[KeyConfig] serve 已就绪，立即执行推迟的自动读";
        doBleAutoRead();
    }
}

/* 12-13: serve 意外退出后自动重启成功。此前 serve 死了又活，但 m_autoReadDone
 * 仍是 true、m_configRead 可能为 false ⇒ 界面停在"已连接却没读配置"，即
 * "傻傻的没反应"。这里复位标记并补读一次。
 * 用 QueuedConnection 风格的 invokeMethod(字符串槽)：本信号在 serve READY 行
 * 解析时同步发出，此刻上层可能仍在上一次 readConfig 收尾，直接调会被 busy 挡掉。 */
void KeyConfigManager::onBleServeRestarted()
{
    qDebug() << "[KeyConfig] serve 自愈重启，复位自动读标记并重读";
    m_autoReadDone = false;
    m_configRead = false;
    emit configReadChanged();
    m_bleAutoReadWaitingServe = false;
    /* 用 singleShot 错开一拍：本信号在 serve READY 解析时同步发出，上层可能仍在
     * 上一次 readConfig 收尾，直接调会被 busy 守卫挡掉。doBleAutoRead 会置
     * m_bleAutoReadPending=true（走 0xFF 激活槽），正是自动读需要的语义。 */
    QTimer::singleShot(200, this, [this]() {
        if (!m_busy && bleChannelLive())
            doBleAutoRead();
    });
}

/* 12-19: BLE 自动读的统一入口（从 onLightChannelChanged 抽出，拔 USB 切蓝牙也复用）。
 * 只有"蓝牙在线 且 没有 USB"时才由这里驱动；USB 插着时自动读归 PortDetector 事件。 */
void KeyConfigManager::beginBleAutoRead()
{
    /* 12-19: 延迟/补读回调触发时 BLE 可能已经断开，直接返回避免把状态改成
     * "未检测到设备"覆盖真正的失败原因。 */
    if (!m_lightMonitor || !m_lightMonitor->bleConnected())
        return;
    /* BLE-only 场景才由这里驱动自动读; USB 在时走 USB 通道(onDeviceConnectedChanged) */
    if (m_portDetector && m_portDetector->deviceConnected())
        return;
    if (m_autoReadDone)
        return;   /* 本轮连接已读(BLE 连上只触发一次) */
    m_autoReadDone = true;
    m_autoReadTimer.stop();
    /* ★★ 10-04 启动"无响应"的根因修复：
     * channel=="ble" 事件**早于**常驻 serve 完成 GATT 握手(READY)。
     * 原实现在此直接 start(150ms) 就去读配置，而读配置必须
     * pauseBleServe() 独占连接 ⇒ 把"正在连接中"的 serve 杀掉
     * ⇒ serve 与配置 worker 抢同一条连接 ⇒ AccessDenied
     * ⇒ 界面表现为"已连接"但"操作失败 / 无响应"。
     * 现在改为：**等 serve 真正 READY 之后**再读（onBleServeReady 槽）。
     * 若 serve 始终不就绪，由下面的兜底超时照常触发，不至于永远不读。 */
    if (m_lightMonitor && m_lightMonitor->bleServeUsable()) {
        doBleAutoRead();
    } else {
        qDebug() << "[KeyConfig] BLE 已连但 serve 未就绪，自动读推迟到 READY";
        m_bleAutoReadWaitingServe = true;   // 等 onBleServeReady
        m_bleAutoReadWaitStart = QDateTime::currentMSecsSinceEpoch();
        // 兜底：serve 一直没 ready（如设备拒绝连接）时也要能读，
        // 否则界面永远停在"未读"状态。超时后若 serve 仍未就绪，
        // 就走无 serve 独占的老路（可能失败，但好过完全无响应）。
        m_autoReadTimer.start();
    }
}

/* 12-19: 拔 USB 切 BLE 重读失败时的收尾（由 onProcessFinished / onProcessError 失败分支调用） */
void KeyConfigManager::handleFallbackReadFailed(bool viaBle)
{
    if (m_currentOp != OP_READ || !m_hideCardsIfReadFails)
        return;
    if (m_portDetector && m_portDetector->deviceConnected())
        return;   /* USB 又回来了, 卡片交给 USB 链路 */
    if (!viaBle && m_lightMonitor && m_lightMonitor->bleConnected()) {
        /* 失败的只是拔线前还在收尾的 USB 读 —— BLE 还没真正试过, 稍后补读一次 */
        qDebug() << "[KeyConfig] USB 收尾读失败, 补一次 BLE 自动读";
        m_autoReadDone = false;
        QTimer::singleShot(150, this, [this]() { beginBleAutoRead(); });
        return;
    }
    /* BLE 也读不到东西 -> 这时才把卡片隐藏 */
    qDebug() << "[KeyConfig] 拔 USB 后 BLE 重读也失败 -> 隐藏卡片";
    m_hideCardsIfReadFails = false;
    if (m_configRead) {
        m_configRead = false;
        emit configReadChanged();
    }
}

void KeyConfigManager::onLightChannelChanged()
{
    if (!m_lightMonitor)
        return;
    QString ch = m_lightMonitor->channel();
    qDebug() << "[KeyConfig] light channel changed:" << ch;

    if (ch == QStringLiteral("ble")) {
        beginBleAutoRead();
    } else if (ch == QStringLiteral("none")) {
        /* 蓝牙与 USB 全断: 复位标记, 取消尚未执行的延迟读取(与 USB 断开分支一致) */
        m_autoReadDone = false;
        m_hideCardsIfReadFails = false;
        m_autoReadTimer.stop();
        resetUsbAudioState();
        resetGyroCalIfDisconnected();
        if (m_configRead) {
            m_configRead = false;
            emit configReadChanged();
        }
        /* 12-19: 全断后清掉上一次的操作状态提示(如"操作成功")，
         * 不要挂在"未连接"的页面上误导用户。 */
        if (!m_statusMessage.isEmpty())
            setStatus(QString());
    }
    /* ch == "usb": USB 连接态, 由 PortDetector 事件统一驱动, 这里不处理 */
}

void KeyConfigManager::onDeviceConnectedChanged()
{
    qDebug() << "[KeyConfig] deviceConnectedChanged: connected="
             << (m_portDetector ? m_portDetector->deviceConnected() : false)
             << "autoReadDone=" << m_autoReadDone;

    if (!m_portDetector || !m_portDetector->deviceConnected()) {
        /* 断开：复位标记，取消尚未执行的延迟读取，下次连上时重新自动读一次 */
        m_autoReadDone = false;
        m_autoReadTimer.stop();
        resetUsbAudioState();
        resetGyroCalIfDisconnected();
        /* 12-19 修复"拔掉 USB 但蓝牙还连着，界面不自动重读":
         * LightMonitor::channel() 只要蓝牙在线就一直报 "ble"（插着 USB 时也是），
         * 所以拔 USB 时不一定有 channelChanged 信号；这里复位完标记后主动补一次
         * BLE 自动读，走蓝牙通道把配置重新读一遍（等 serve READY，防抢连接）。
         * 12-19 应要求: 蓝牙在线时先**不清 configRead** —— 卡片保持显示，别一拔线就消失；
         * 只有这次 BLE 重读也失败(handleFallbackReadFailed)或蓝牙也断了才隐藏卡片。 */
        if (m_lightMonitor && m_lightMonitor->bleConnected()) {
            qDebug() << "[KeyConfig] USB 断开但蓝牙仍在线 -> 切换 BLE 通道自动重读(暂留旧卡片)";
            m_hideCardsIfReadFails = true;
            beginBleAutoRead();
        } else {
            m_hideCardsIfReadFails = false;
            if (m_configRead) {
                m_configRead = false;
                emit configReadChanged();
            }
            /* 12-19: USB 断开且蓝牙也不在线 -> 页面进入"未连接"，
             * 清掉"操作成功"等旧操作状态提示。 */
            if (!m_statusMessage.isEmpty())
                setStatus(QString());
        }
        return;
    }
    m_hideCardsIfReadFails = false;   /* USB 已连: 失败也不再隐藏卡片 */
    if (m_autoReadDone)
        return;   /* 本轮连接已读过；电量/版本变化也会触发本信号，不重复读 */

    /* 同步固件当前激活槽位到上位机编辑槽位（0~3，4=USB 独立槽），这样首次读取的就是设备真实槽 */
    int devSlot = m_portDetector->deviceSlot();
    int newSlot = (devSlot >= 1 && devSlot <= 4) ? (devSlot - 1) : m_slot;
    if (newSlot < 0) newSlot = 0;
    if (newSlot > 3) newSlot = 3;
    if (m_slot != newSlot) {
        m_slot = newSlot;
        emit slotChanged();
    }

    m_autoReadDone = true;
    /* 给界面一点准备时间，再触发 readConfig()；否则 QML 还没接好信号就读完了。 */
    setStatus("已连接，正在读取...");
    m_autoReadTimer.start();
}

void KeyConfigManager::onDeviceSlotChanged()
{
    if (!m_portDetector || !m_portDetector->deviceConnected())
        return;

    int devSlot = m_portDetector->deviceSlot();
    int newSlot = (devSlot >= 1 && devSlot <= 4) ? (devSlot - 1) : m_slot;
    if (newSlot < 0) newSlot = 0;
    if (newSlot > 3) newSlot = 3;
    if (m_slot == newSlot)
        return;

    m_slot = newSlot;
    emit slotChanged();
    /* 已经初始化过配置的前提下，槽位变化才重新读取；首次连接由 onDeviceConnectedChanged 统一读 */
    if (m_configRead)
        readConfig();
}

void KeyConfigManager::setBusy(bool busy)
{
    if (m_busy != busy) {
        m_busy = busy;
        emit busyChanged();
    }
}

void KeyConfigManager::setStatus(const QString &msg)
{
    m_statusMessage = msg;
    emit statusMessageChanged();
}

/* 12-21: 槽位 0~2=蓝牙1~3, 3=USB 独立第 4 槽（固件 slot=3 独立读写） */
static QString slotDisplayName(int slot)
{
    return (slot == 3) ? QStringLiteral("USB") : QString("蓝牙%1").arg(slot + 1);
}

void KeyConfigManager::setSlot(int slot)
{
    /* 12-21: 槽位下拉切换编辑槽(0~3)，只回读配置，不写 0x08、不重启设备。 */
    if (slot < 0) slot = 0;
    if (slot > 3) slot = 3;
    if (m_slot == slot)
        return;
    m_slot = slot;
    emit slotChanged();
    /* 12-21: 先用该槽上次读到的模式立即刷新界面（否则回读完成前模式框还停在旧槽的值，看起来慢半拍） */
    if (m_slotBtCache[slot] >= 0 && m_btEnFlags != m_slotBtCache[slot]) {
        m_btEnFlags = m_slotBtCache[slot];
        emit btEnFlagsChanged();
    }
    if (m_slotHidCache[slot] >= 0 && m_hidMode != m_slotHidCache[slot]) {
        m_hidMode = m_slotHidCache[slot];
        emit hidModeChanged();
    }
    /* 切槽即读取该槽配置(丢弃当前未保存的编辑内容) */
    readConfig();
}

void KeyConfigManager::setSleepMin(int minutes)
{
    /* 只允许合法档位: 0=永不, 45~240。其余按最近档位钳制。 */
    int v = minutes;
    if (v < 0) v = 0;
    if (v > 240) v = 240;
    if (v > 0 && v < 45) v = 45;
    if (m_sleepMin == v)
        return;
    m_sleepMin = v;
    emit sleepMinChanged();
    setStatus("休眠已更改，写入后生效");
}

void KeyConfigManager::setHidTransport(int transport)
{
    /* 12-19 界面联动: 通道对应的协议栈关着时不允许选（界面上胶囊也已置灰，这里再兜底拦截） */
    if (transport == 1 && !(m_btEnFlags & 0x01)) {
        setStatus("BR/EDR 已关，HID 只能用 BLE");
        return;
    }
    if (transport == 0 && !(m_btEnFlags & 0x02)) {
        setStatus("BLE 已关，HID 只能用 BR/EDR");
        return;
    }
    /* 只有 0/1 合法，其它一律按经典处理（与固件侧的兜底一致） */
    int v = (transport == 0) ? 0 : 1;
    if (m_hidTransport == v)
        return;
    m_hidTransport = v;
    emit hidTransportChanged();
}

void KeyConfigManager::setBtEnabled(int classicOn, int bleOn)
{
    /* 12-13: 保护——不允许两个协议栈都关。全关后设备重启即"任何蓝牙都连不上",
     * 客户只会觉得设备坏了，只能插 USB 线救回。网页端因只给测试版用未做此保护，
     * 上位机面向普通客户，这里强制至少保留一个。 */
    if (!classicOn && !bleOn) {
        setStatus("至少保留一种蓝牙（BR/EDR/BLE）");
        return;
    }
    int v = ((classicOn ? 0x01 : 0) | (bleOn ? 0x02 : 0));
    if (m_btEnFlags == v)
        return;
    m_btEnFlags = v;
    m_slotBtCache[m_slot] = v;
    emit btEnFlagsChanged();
    /* 12-19 界面联动: 关掉某个协议栈后，若 HID 通道正指向它 → 自动切到另一个还开着的通道，
     * 避免写出"HID 走 BR/EDR 但经典蓝牙已关闭"这种按键报文全丢的矛盾配置 */
    if (normalizeHidTransport()) {
        setStatus(QString("蓝牙已改，HID 切到 %1，写入重启生效")
                  .arg(m_hidTransport == 0 ? QStringLiteral("BLE") : QStringLiteral("BR/EDR")));
        return;
    }
    setStatus("蓝牙已改，写入重启生效");
}

/* 12-19 界面联动实现: 见头文件注释。
 * 只开 BLE（关 BR/EDR）时 HID 只能是 BLE；只开经典（关 BLE）时 HID 只能是 BR/EDR。
 * 重新打开协议栈不抢回通道（只在"当前通道对应的协议栈被关"时切）。 */
bool KeyConfigManager::normalizeHidTransport()
{
    const bool classicOn = (m_btEnFlags & 0x01) != 0;
    const bool bleOn     = (m_btEnFlags & 0x02) != 0;
    int want = m_hidTransport;
    if (m_hidTransport == 1 && !classicOn && bleOn) want = 0;
    else if (m_hidTransport == 0 && !bleOn && classicOn) want = 1;
    if (want == m_hidTransport)
        return false;
    m_hidTransport = want;
    emit hidTransportChanged();
    return true;
}

/* 12-20: HID 模式（每槽独立，与网页端 config.hid_mode 语义一致）：
 * 0=键鼠模式（默认，描述符不含触摸屏集合，安卓不忽略鼠标）；
 * 1=触摸板模式（描述符带触摸屏集合，触摸手势可用，安卓会忽略鼠标）。
 * 主机在连接时读取描述符，所以写入配置后需断开重连或重启设备生效。 */
void KeyConfigManager::setHidMode(int mode)
{
    const int v = (mode == 1) ? 1 : 0;
    if (m_hidMode == v)
        return;
    m_hidMode = v;
    m_slotHidCache[m_slot] = v;
    emit hidModeChanged();
    setStatus(v == 1 ? "HID 已切到触摸板模式，写入后断开重连或重启生效"
                     : "HID 已切到键鼠模式，写入后断开重连或重启生效");
}

/* 12-20: 「模式」下拉二级项一次选定「蓝牙模式 + HID」（对齐网页端 applyBtHidSelection）。
 * 先整体校验再一次性提交，避免出现"自动切通道"的中间状态/提示。 */
void KeyConfigManager::applyBtHid(int btVal, int hidVal)
{
    if (btVal < 1 || btVal > 3)
        return;
    const int t = (hidVal >> 1) & 1;      /* 0=BLE 1=BR/EDR */
    const int m = hidVal & 1;             /* 0=键鼠 1=触摸板 */
    if ((t == 1 && !(btVal & 0x01)) || (t == 0 && !(btVal & 0x02))) {
        setStatus(t == 1 ? "BR/EDR 经典蓝牙已关闭，HID 只能用 BLE"
                         : "BLE 已关闭，HID 只能用 BR/EDR");
        return;
    }
    const bool btChanged = (m_btEnFlags != btVal);
    const bool hidChanged = (m_hidTransport != t) || (m_hidMode != m);
    if (!btChanged && !hidChanged)
        return;
    if (btChanged) {
        m_btEnFlags = btVal;
        m_slotBtCache[m_slot] = btVal;
        emit btEnFlagsChanged();
    }
    if (m_hidTransport != t) {
        m_hidTransport = t;
        emit hidTransportChanged();
    }
    if (m_hidMode != m) {
        m_hidMode = m;
        m_slotHidCache[m_slot] = m;
        emit hidModeChanged();
    }
    setStatus(QString("已选 %1 · %2，写入后重启生效")
              .arg(t == 0 ? QStringLiteral("BLE") : QStringLiteral("BR/EDR"))
              .arg(m == 1 ? QStringLiteral("触摸板") : QStringLiteral("键鼠")));
}

/* ===================== 12-20: USB 音频模式（设备级 0x08） ===================== */
bool KeyConfigManager::hasConfigDevice() const
{
    if (m_portDetector && !m_portDetector->devicePort().isEmpty())
        return true;
    return m_lightMonitor && m_lightMonitor->channel() == QStringLiteral("ble");
}

bool KeyConfigManager::usbAudioAvailable() const
{
    return m_usbAudioProbed && m_usbAudioAvailable;
}

bool KeyConfigManager::usbAudioSupported() const
{
    return hasConfigDevice() && usbAudioAvailable() && (m_usbAudioCaps & 0x01) != 0;
}

QString KeyConfigManager::usbAudioBadgeText() const
{
    if (!hasConfigDevice())
        return QStringLiteral("未连接");
    if (!m_usbAudioProbed)
        return QStringLiteral("读取中");
    if (m_usbAudioReadFailed)
        return QStringLiteral("读取失败");
    if (!usbAudioSupported())
        return QStringLiteral("旧固件");
    return (m_usbAudioMode == 1) ? QStringLiteral("已开启") : QStringLiteral("已关闭");
}

bool KeyConfigManager::usbAudioBadgeOn() const
{
    return usbAudioSupported() && m_usbAudioMode == 1;
}

QString KeyConfigManager::usbAudioStatusText() const
{
    if (!hasConfigDevice())
        return QStringLiteral("连接设备后可设置。开启后按住 C1，语音经 USB 送入电脑的当前输入设备；关闭时 USB 麦克风保持静音，C1 沿用蓝牙语音。");
    if (!m_usbAudioProbed)
        return QStringLiteral("正在读取 USB 音频状态...");
    if (m_usbAudioReadFailed)
        return QStringLiteral("读取 USB 音频状态失败，请稍后重试。");
    if (!usbAudioSupported())
        return QStringLiteral("当前固件不支持 USB 音频模式，请先升级固件后再使用此开关。");
    if (m_usbAudioMode == 0)
        return QStringLiteral("已关闭：USB 麦克风只输出静音，C1 语音仍走蓝牙 HFP（与旧固件行为一致）。");
    if (m_usbAudioCaps & 0x08)
        return QStringLiteral("已开启：蓝牙通话进行中，通话优先占用麦克风，USB 麦克风暂为静音；通话结束后恢复。");
    if (!(m_usbAudioCaps & 0x02))
        return QStringLiteral("已开启：等待 USB 连接电脑（当前未检测到 USB 已配置）。");
    if (m_usbAudioCaps & 0x10)
        return QStringLiteral("已开启：上次按键的声音没有送达电脑——请把 VibeKey-F3 设为系统输入设备，并确认应用已打开麦克风/授予麦克风权限后重试。");
    if (m_usbAudioCaps & 0x04)
        return QStringLiteral("已开启：主机已打开麦克风，按住 C1 说话即可。");
    return QStringLiteral("已开启：按住 C1，由输入法/录音应用打开麦克风；若无声，请把 VibeKey-F3 选为系统输入设备并检查麦克风权限。");
}

void KeyConfigManager::resetUsbAudioState()
{
    const bool changed = m_usbAudioProbed || m_usbAudioAvailable || m_usbAudioReadFailed
            || m_usbAudioProbeRetries != 0 || m_usbAudioMode != 0 || m_usbAudioCaps != 0;
    m_usbAudioProbed = false;
    m_usbAudioAvailable = false;
    m_usbAudioReadFailed = false;
    m_usbAudioProbeRetries = 0;
    m_usbAudioMode = 0;
    m_usbAudioCaps = 0;
    m_usbAudioWant = -1;
    if (changed)
        emit usbAudioChanged();
}

void KeyConfigManager::startUsbAudioOp(int wantMode)
{
    if (!hasConfigDevice()) {
        resetUsbAudioState();
        return;
    }
    if ((m_process && m_process->state() != QProcess::NotRunning) || m_busy) {
        if (wantMode >= 0)
            setStatus("正在处理中...");
        return;
    }
    const QString port = currentPort();
    const bool bleLive = bleChannelLive();
    if (port.isEmpty() && !bleLive) {
        resetUsbAudioState();
        return;
    }

    setBusy(true);
    if (!port.isEmpty() && m_portDetector)
        m_portDetector->setPortInUse(true);
    /* 不在这里把 probed 置 true：首次探测期间界面应保持"读取中"，
     * 已支持设备的开关切换期间保持旧模式直到设备回包，避免闪一下"旧固件"。 */
    m_usbAudioWant = wantMode;
    if (wantMode < 0)
        m_usbAudioReadFailed = false;
    m_currentOp = OP_USB_AUDIO;
    emit usbAudioChanged();

    const QString op = (wantMode < 0) ? QStringLiteral("settings") : QStringLiteral("set-usb-audio");
    if (!port.isEmpty()) {
        const QString worker = findWorkerScript();
        QStringList args{worker, port, op};
        if (wantMode >= 0)
            args << QString::number(wantMode);
        qDebug() << "[UsbAudio] USB worker:" << args;
        launchWorker(args);
    } else {
        const QString worker = findBleConfigWorker();
        QStringList args{worker, op};
        if (wantMode >= 0)
            args << QString::number(wantMode);
        qDebug() << "[UsbAudio] BLE worker:" << args;
        launchBleConfig(args);
    }
}

void KeyConfigManager::refreshUsbAudio()
{
    if ((m_process && m_process->state() != QProcess::NotRunning) || m_busy) {
        /* 配置 worker 正在占用通道：稍后重试，避免与读写/复制抢串口 */
        QTimer::singleShot(600, this, &KeyConfigManager::refreshUsbAudio);
        return;
    }
    if (!hasConfigDevice()) {
        resetUsbAudioState();
        return;
    }
    startUsbAudioOp(-1);
}

void KeyConfigManager::usbAudioSetEnabled(bool on)
{
    if ((m_process && m_process->state() != QProcess::NotRunning) || m_busy) {
        setStatus("正在处理中...");
        return;
    }
    if (!usbAudioSupported()) {
        setStatus("当前固件不支持 USB 音频模式，请先升级固件");
        return;
    }
    const int want = on ? 1 : 0;
    if (want == m_usbAudioMode)
        return;
    startUsbAudioOp(want);
}

void KeyConfigManager::usbAudioToggle()
{
    usbAudioSetEnabled(m_usbAudioMode != 1);
}

/* ===================== 12-28: 空中鼠标陀螺仪校准（0x0B） =====================
 * 流程与固件 `amcal` 一致：静止采零偏 → 向右划一次 → 回中静止 → 向上划一次。
 * 固件按帧推进状态机；worker 在同一个进程里轮询状态并逐行输出
 * `GYRO_CAL <code> <state> <stroke> <profile> <valid> <mode> <last>`，
 * 这里在 readyRead 里边收边解析，界面实时显示当前步骤。 */
void KeyConfigManager::gyroCalStart() { startGyroCalOp(QStringLiteral("run"), 1); }
void KeyConfigManager::gyroCalAbort() { startGyroCalOp(QStringLiteral("abort"), 2); }
void KeyConfigManager::gyroCalReset() { startGyroCalOp(QStringLiteral("clear"), 3); }

void KeyConfigManager::resetGyroCalIfDisconnected()
{
    if (!m_gyroCalRunning)
        return;
    if ((m_portDetector && m_portDetector->deviceConnected())
        || (m_lightMonitor && m_lightMonitor->bleConnected()))
        return;
    m_gyroCalRunning = false;
    m_gyroCalError = true;
    m_gyroCalStatusText = QStringLiteral("设备已断开，校准中断");
    emit gyroCalChanged();
}

void KeyConfigManager::startGyroCalOp(const QString &opName, int opKind)
{
    /* 12-28: 校准 run worker 是长驻进程（最多 60s 轮询固件状态机）。用户点
     * "取消校准"/"恢复自动校准"时必须先把它停掉释放串口，否则会一直被
     * "正在处理中..." 拦住，请求根本发不出去。 */
    if (m_currentOp == OP_GYRO_CAL && m_process && opKind != 1
        && (m_process->state() != QProcess::NotRunning || m_busy)) {
        stopActiveGyroWorker();
    }
    if ((m_process && m_process->state() != QProcess::NotRunning) || m_busy) {
        setStatus("正在处理中...");
        return;
    }
    const QString port = currentPort();
    const bool bleLive = bleChannelLive();
    if (port.isEmpty() && !bleLive) {
        m_gyroCalRunning = false;
        m_gyroCalError = true;
        m_gyroCalStatusText = QStringLiteral("未检测到设备，请先连接");
        emit gyroCalChanged();
        return;
    }

    setBusy(true);
    if (!port.isEmpty() && m_portDetector)
        m_portDetector->setPortInUse(true);
    m_currentOp = OP_GYRO_CAL;
    m_gyroCalOp = opKind;
    m_gyroCalGotLine = false;
    m_gyroCalUnsupported = false;
    m_gyroCalOutBuf.clear();
    if (opKind == 1) {
        m_gyroCalRunning = true;
        m_gyroCalError = false;
        m_gyroCalStatusText = QStringLiteral("正在启动校准…");
    } else if (opKind == 2) {
        m_gyroCalStatusText = QStringLiteral("正在取消校准…");
    } else {
        m_gyroCalStatusText = QStringLiteral("正在恢复自动校准…");
    }
    emit gyroCalChanged();

    if (!port.isEmpty()) {
        const QString worker = findWorkerScript();
        qDebug() << "[GyroCal] USB worker:" << opName;
        launchWorker({worker, port, QStringLiteral("aircal"), opName});
    } else {
        const QString worker = findBleConfigWorker();
        qDebug() << "[GyroCal] BLE worker:" << opName;
        launchBleConfig({worker, QStringLiteral("aircal"), opName});
    }
}

/* 停掉正在进行的陀螺仪校准 run worker，释放串口/桥接会话。
 * 断开信号后再 kill，避免 kill 进入 onProcessFinished 把"取消"误判成中断失败。 */
void KeyConfigManager::stopActiveGyroWorker()
{
    QProcess *p = m_process;
    m_process = nullptr;
    if (p) {
        p->disconnect(this);
        if (p->state() != QProcess::NotRunning) {
            p->kill();
            p->waitForFinished(800);
        }
        p->deleteLater();
    }
    m_workerWatchdog.stop();
    m_workerTimedOut = false;
    m_gyroCalOutBuf.clear();
    m_gyroCalGotLine = false;
    m_gyroCalUnsupported = false;
    if (m_portDetector)
        m_portDetector->setPortInUse(false);
    setBusy(false);
    m_currentOp = OP_NONE;
    if (m_bleConfigOp && m_lightMonitor)
        m_lightMonitor->forceCheckBleNow();
    finishBleConfigIfNeeded();
}

static QString gyroCalStepText(int state, int stroke)
{
    switch (state) {
    case 1: return QStringLiteral("正在采集零偏，请保持设备静止…");
    case 2: return stroke ? QStringLiteral("请向上平滑划动一次（约 30–90°）")
                          : QStringLiteral("请向右平滑划动一次（约 30–90°）");
    case 3: return stroke ? QStringLiteral("正在采样上划动作…")
                          : QStringLiteral("正在采样右划动作…");
    case 4: return QStringLiteral("右划完成，请回中并保持静止…");
    default: return QString();
    }
}

void KeyConfigManager::handleGyroCalLine(const QString &line)
{
    const QString trimmed = line.trimmed();
    if (trimmed.isEmpty())
        return;
    if (trimmed.startsWith("GYRO_CAL_UNSUPPORTED")) {
        m_gyroCalUnsupported = true;
        return;
    }
    if (!trimmed.startsWith(QStringLiteral("GYRO_CAL ")))
        return;
    const QStringList p = trimmed.split(' ', Qt::SkipEmptyParts);
    if (p.size() < 8)
        return;
    const int code = p.at(1).toInt();
    const int state = p.at(2).toInt();
    const int stroke = p.at(3).toInt();
    const int valid = p.at(5).toInt();
    const int last = p.at(7).toInt();
    Q_UNUSED(valid)
    m_gyroCalGotLine = true;

    if (m_gyroCalOp == 2) {
        m_gyroCalRunning = false;
        m_gyroCalError = false;
        m_gyroCalStatusText = QStringLiteral("已取消校准");
    } else if (m_gyroCalOp == 3) {
        m_gyroCalRunning = false;
        m_gyroCalError = (code != 0 && code != 2);
        m_gyroCalStatusText = m_gyroCalError ? QStringLiteral("清除失败，请重试")
                                             : QStringLiteral("已恢复自动校准");
    } else if (state != 0) {
        m_gyroCalRunning = true;
        m_gyroCalError = false;
        const QString step = gyroCalStepText(state, stroke);
        m_gyroCalStatusText = step.isEmpty() ? QStringLiteral("校准中…") : step;
    } else {
        m_gyroCalRunning = false;
        if (last == 1) {
            m_gyroCalError = false;
            m_gyroCalStatusText = QStringLiteral("校准成功，已保存");
        } else if (last == 2) {
            m_gyroCalError = true;
            m_gyroCalStatusText = QStringLiteral("校准失败，请重试");
        } else if (code == 1) {
            m_gyroCalError = true;
            m_gyroCalStatusText = QStringLiteral("校准失败：IMU 初始化失败");
        } else {
            m_gyroCalError = false;
            m_gyroCalStatusText = QStringLiteral("校准已结束");
        }
    }
    emit gyroCalChanged();
}

void KeyConfigManager::readConfig()
{
    /* 12-25: 用 m_busy 一并拦截 —— 覆盖"QProcess 已 finished 但 finished 槽还没跑"
     * 的短暂窗口，避免旧进程的收尾槽误操作刚新建的 m_process。 */
    if ((m_process && m_process->state() != QProcess::NotRunning) || m_busy) {
        /* 正在读取时又切了槽/点了读取：记住最新选择，当前读取完成后自动补读一次，
         * 不能直接丢弃——否则下拉框已是新槽、界面数据却还是旧槽的。 */
        m_pendingReadRequested = true;
        if (m_currentOp == OP_READ)
            setStatus("正在读取中，完成后自动读取所选槽位...");
        else
            setStatus("正在处理中，完成后自动读取...");
        return;
    }
    m_pendingReadRequested = false;
    QString port = currentPort();
    bool bleLive = bleChannelLive();
    if (port.isEmpty() && !bleLive) {
        setStatus("未检测到设备，请先连接");
        return;
    }

    setBusy(true);
    if (m_portDetector) m_portDetector->setPortInUse(true);
    m_lastDone = false;
    m_currentOp = OP_READ;
    if (!port.isEmpty()) {
        /* USB 优先(插线必走 USB; 与用户定案一致) */
        setStatus("正在通过 USB 读取...");
        QString worker = findWorkerScript();
        qDebug() << "Config worker:" << worker << "python:" << m_pythonPath << "port:" << port << "slot:" << m_slot << "via=USB";
        launchWorker({worker, port, "read", QString::number(m_slot)});
    } else {
        /* 无 USB 且蓝牙已连 -> BLE 通道。09-03 起槽号不再只是占位：
         * 自动读传 0xFF(worker 发 INFO 取激活槽并输出 SLOT n 同步 UI)，
         * 手动点槽传 0~2(worker 直接读该槽；12-13 起连 INFO 都不再发)。 */
        setStatus("正在通过 BLE 读取...");
        QString worker = findBleConfigWorker();
        /* 09-03: 自动读(BLE 刚连上)用 0xFF=激活槽(读生效配置+SLOT 同步);
         * 手动读取/切槽用当前 UI 槽 —— 各槽配置独立存 Flash, 无需设备切槽即可读任意槽。 */
        QString slotArg = m_bleAutoReadPending
                ? QStringLiteral("0xFF") : QString::number(m_slot);
        m_bleAutoReadPending = false;
        qDebug() << "Config worker:" << worker << "python:" << m_pythonPath << "via=BLE slotArg=" << slotArg;
        launchBleConfig({worker, "read", slotArg});
    }
}

void KeyConfigManager::writeConfig()
{
    if ((m_process && m_process->state() != QProcess::NotRunning) || m_busy) {
        setStatus("正在处理中...");
        return;
    }
    QString port = currentPort();
    bool bleLive = bleChannelLive();
    if (port.isEmpty() && !bleLive) {
        setStatus("未检测到设备，请先连接");
        return;
    }

    /* 12-19 兜底: 绝不把矛盾组合(HID 通道指向已关闭的协议栈)写进设备 */
    (void)normalizeHidTransport();

    QJsonObject root;
    root["keys"] = configsToJson();
    root["air_mouse_mode"] = (m_airMouseMode == 1) ? "hold"
                             : (m_airMouseMode == 2) ? "tap_hold"
                                                     : "toggle";
    root["air_mouse_speed"] = (m_airMouseSpeed == 0) ? "slow" : ((m_airMouseSpeed == 2) ? "fast" : "medium");
    root["sleep_min"] = m_sleepMin;   /* 08-27: 休眠分钟(0=永不) */
    /* 11-24: HID 通道（每槽）。旧固件忽略该字段，双向兼容。 */
    root["hid_transport"] = m_hidTransport;
    /* 12-13: 蓝牙开关重新加回界面（与网页端一致），按当前槽位选择下发。
     * bit0=经典 BR/EDR, bit1=BLE；写入后需重启设备生效。
     * 旧固件忽略该字段，双向兼容。 */
    root["bt_en_flags"] = m_btEnFlags & 0xFF;
    /* 12-20: HID 模式（每槽）0=键鼠 1=触摸板；旧固件忽略该字段，双向兼容。 */
    root["hid_mode"] = (m_hidMode == 1) ? 1 : 0;
    /* 09-03: 摇一摇。⚠️ air_mouse_dir 故意不写入(交 python 用 0xFF 保持现值) */
    root["shake_enabled"] = (m_shakeEnabled == 1) ? 1 : 0;
    root["shake_sens"] = m_shakeSens;
    QJsonObject shakeKeyObj;
    shakeKeyObj["action"] = m_shakeAction;
    shakeKeyObj["modifier"] = m_shakeModifier;
    shakeKeyObj["keycode"] = m_shakeKeycode;
    root["shake_key"] = shakeKeyObj;
    /* 09-05: L2/L3/L1 侧键快捷键(worker 组 payload 尾部 27B; 旧固件忽略, 双向兼容) */
    root["l2_key"] = QJsonObject::fromVariantMap(m_l2Key);
    root["l3_key"] = QJsonObject::fromVariantMap(m_l3Key);
    root["l1_key"] = QJsonObject::fromVariantMap(m_l1Key);
    root["ec_cw_key"] = QJsonObject::fromVariantMap(m_ecCwKey);
    root["ec_press_key"] = QJsonObject::fromVariantMap(m_ecPressKey);
    root["ec_ccw_key"] = QJsonObject::fromVariantMap(m_ecCcwKey);
    /* 10-04: EC 按压滚动上/下(worker 追加 payload 尾部 18B; 旧固件忽略, 双向兼容) */
    root["ec_cw_press_key"] = QJsonObject::fromVariantMap(m_ecCwPressKey);
    root["ec_ccw_press_key"] = QJsonObject::fromVariantMap(m_ecCcwPressKey);
    /* 12-28: 15 张卡片独立触摸板 profile（7..14 EC 各动作块自定义轨迹），worker 用 CMD_TP_SET 预写入 */
    root["tp_profiles"] = QJsonArray::fromVariantList(m_tpProfiles);
    QJsonDocument doc(root);
    QString tmpPath = QDir::tempPath() + "/vibekey_config.json";
    QFile tmpFile(tmpPath);
    tmpFile.open(QIODevice::WriteOnly);
    tmpFile.write(doc.toJson());
    tmpFile.close();

    setBusy(true);
    if (m_portDetector) m_portDetector->setPortInUse(true);
    m_currentOp = OP_WRITE;
    if (!port.isEmpty()) {
        setStatus("正在通过 USB 写入...");
        QString worker = findWorkerScript();
        qDebug() << "Config worker:" << worker << "port:" << port << "slot:" << m_slot << "via=USB";
        launchWorker({worker, port, "write", tmpPath, QString::number(m_slot)});
    } else {
        setStatus("正在通过 BLE 写入...");
        QString worker = findBleConfigWorker();
        qDebug() << "Config worker:" << worker << "via=BLE slot=" << m_slot;
        launchBleConfig({worker, "write", tmpPath, QString::number(m_slot)});
    }
}

void KeyConfigManager::resetConfig()
{
    if ((m_process && m_process->state() != QProcess::NotRunning) || m_busy) {
        setStatus("正在处理中...");
        return;
    }
    QString port = currentPort();
    bool bleLive = bleChannelLive();
    if (port.isEmpty() && !bleLive) {
        setStatus("未检测到设备，请先连接");
        return;
    }

    setBusy(true);
    if (m_portDetector) m_portDetector->setPortInUse(true);
    m_currentOp = OP_RESET;
    if (!port.isEmpty()) {
        setStatus("正在通过 USB 恢复默认...");
        QString worker = findWorkerScript();
        launchWorker({worker, port, "reset", QString::number(m_slot)});
    } else {
        setStatus("正在通过 BLE 恢复默认...");
        QString worker = findBleConfigWorker();
        launchBleConfig({worker, "reset", QString::number(m_slot)});
    }
}

/* 12-03: 槽位复制 —— 把 srcSlot 的按键/功能配置复制到"当前槽"。
 *
 * 走 worker 的 copy 命令（USB 与 BLE 各一套实现，语义完全一致）：
 *   · 槽位只是 CONF 帧头的参数，两槽都在 Flash 里独立存放，所以整个复制过程
 *     **不需要切设备蓝牙槽**，也不需要固件新增命令；
 *   · 机内合并规则在 python 侧（config_worker.merge_slot_config）：只搬"键怎么工作"，
 *     保留目标槽自己的 sleep_min / hid_transport / bt_en_flags —— 这三项描述的是
 *     "这个槽怎么连、怎么省电"，抄过去反而容易让两个槽变成同一套协议组合。
 *   · 完成后 onProcessFinished 会再触发一次 readConfig()，把新值刷回界面。
 */
void KeyConfigManager::copyConfigFromSlot(int srcSlot)
{
    if ((m_process && m_process->state() != QProcess::NotRunning) || m_busy) {
        setStatus("正在处理中...");
        return;
    }
    if (srcSlot < 0 || srcSlot > 3 || srcSlot == m_slot) return;
    QString port = currentPort();
    bool bleLive = bleChannelLive();
    if (port.isEmpty() && !bleLive) {
        setStatus("未检测到设备，请先连接");
        return;
    }

    setBusy(true);
    if (m_portDetector) m_portDetector->setPortInUse(true);
    m_currentOp = OP_COPY;
    const QString srcArg = QString::number(srcSlot);
    const QString dstArg = QString::number(m_slot);
    if (!port.isEmpty()) {
        setStatus(QString("正在通过 USB 复制 %1...").arg(slotDisplayName(srcSlot)));
        QString worker = findWorkerScript();
        qDebug() << "Config copy:" << worker << "port:" << port << "src:" << srcSlot << "dst:" << m_slot;
        launchWorker({worker, port, "copy", srcArg, dstArg});
    } else {
        setStatus(QString("正在通过 BLE 复制 %1...").arg(slotDisplayName(srcSlot)));
        QString worker = findBleConfigWorker();
        qDebug() << "Config copy:" << worker << "via=BLE src:" << srcSlot << "dst:" << m_slot;
        launchBleConfig({worker, "copy", srcArg, dstArg});
    }
}

/* 09-07: C 键字段前缀 —— gesture 1/2 固定 dbl_/lng_; gesture 0 按模式分派:
 * 常规(直通)读主键 keys[](""), 手势模式读独立"单击"块 tap_。
 * 主键与手势单击互不干扰: 常规模式改键不影响手势单击, 反之亦然。 */
static QString cGesturePrefix(int keyIndex, int gesture, const QVariantList &keys)
{
    switch (gesture) {
    case 1:  return QStringLiteral("dbl_");
    case 2:  return QStringLiteral("lng_");
    default:
        if (keyIndex >= 0 && keyIndex < keys.size() &&
            keys[keyIndex].toJsonObject()["c_mode"].toInt(0) == 1)
            return QStringLiteral("tap_");
        return QString();
    }
}

void KeyConfigManager::setKeyAction(int keyIndex, int gesture, const QString &action)
{
    if (keyIndex >= 0 && keyIndex < m_keyConfigs.size()) {
        const QString pfx = cGesturePrefix(keyIndex, gesture, m_keyConfigs);
        QJsonObject obj = m_keyConfigs[keyIndex].toJsonObject();
        /* 09-07 加固: C 键 action 字段存【大类】(mouse/keyboard/multimedia/none),
         * 细分(左/右/中/滚轮)靠 keycode。收到细分字符串(历史调用曾直接传
         * mouse_left/wheel_up..., 会把 action 存成细分值导致显示层派生为
         * none"弹到无动作")时归一为大类+keycode —— 与 setEcKeyAction 同策略。 */
        QString act = action;
        int mouseKc = 0;
        if (action == QStringLiteral("mouse_left"))      { act = QStringLiteral("mouse"); mouseKc = 1; }
        else if (action == QStringLiteral("mouse_right")) { act = QStringLiteral("mouse"); mouseKc = 2; }
        else if (action == QStringLiteral("mouse_middle")){ act = QStringLiteral("mouse"); mouseKc = 4; }
        else if (action == QStringLiteral("wheel_up"))    { act = QStringLiteral("mouse"); mouseKc = 5; }
        else if (action == QStringLiteral("wheel_down"))  { act = QStringLiteral("mouse"); mouseKc = 6; }
        obj[pfx + "action"] = act;
        if (act == "keyboard") {
            obj[pfx + "modifier"] = 0;
            obj[pfx + "keycode"] = 0;
        } else if (act == "mouse") {
            obj[pfx + "keycode"] = mouseKc ? mouseKc : 1;
        } else if (act == "multimedia") {
            obj[pfx + "keycode"] = 0xE9;
        } else if (act == "touchpad") {
            obj[pfx + "modifier"] = 0;
            int cur = obj.value(pfx + "keycode").toInt(1);
            obj[pfx + "keycode"] = (cur >= 1 && cur <= 6) ? cur : 1;
        } else {
            obj[pfx + "modifier"] = 0;
            obj[pfx + "keycode"] = 0;
        }
        m_keyConfigs[keyIndex] = obj;
        emit keyConfigsChanged();
    }
}

void KeyConfigManager::setKeyModifier(int keyIndex, int gesture, int modifier)
{
    if (keyIndex >= 0 && keyIndex < m_keyConfigs.size()) {
        const QString pfx = cGesturePrefix(keyIndex, gesture, m_keyConfigs);
        QJsonObject obj = m_keyConfigs[keyIndex].toJsonObject();
        obj[pfx + "modifier"] = modifier;
        m_keyConfigs[keyIndex] = obj;
        emit keyConfigsChanged();
    }
}

void KeyConfigManager::setKeyKeycode(int keyIndex, int gesture, int keycode)
{
    if (keyIndex >= 0 && keyIndex < m_keyConfigs.size()) {
        const QString pfx = cGesturePrefix(keyIndex, gesture, m_keyConfigs);
        QJsonObject obj = m_keyConfigs[keyIndex].toJsonObject();
        obj[pfx + "keycode"] = keycode;
        m_keyConfigs[keyIndex] = obj;
        emit keyConfigsChanged();
    }
}

void KeyConfigManager::setKeyMode(int keyIndex, int mode)
{
    /* 09-07: C 键显式模式。只改模式不碰双击/长按内容 —— 常规模式固件直接无视
     * 手势配置(存而不用), 切回手势模式时旧配置原样恢复。 */
    if (keyIndex < 0 || keyIndex >= m_keyConfigs.size())
        return;
    int v = (mode == 1) ? 1 : 0;
    QJsonObject obj = m_keyConfigs[keyIndex].toJsonObject();
    if (obj["c_mode"].toInt(-1) == v)
        return;
    obj["c_mode"] = v;
    m_keyConfigs[keyIndex] = obj;
    setStatus(QString("KEY C%1 已设为%2模式，写入后生效")
              .arg(keyIndex + 1).arg(v == 0 ? "常规(直通)" : "手势"));
    emit keyConfigsChanged();
}

void KeyConfigManager::setKeyRgbEnabled(int keyIndex, bool enabled)
{
    if (keyIndex >= 0 && keyIndex < m_keyConfigs.size()) {
        QJsonObject obj = m_keyConfigs[keyIndex].toJsonObject();
        obj["rgb_enabled"] = enabled;
        m_keyConfigs[keyIndex] = obj;
        emit keyConfigsChanged();
    }
}

void KeyConfigManager::setKeyRgbColor(int keyIndex, int r, int g, int b)
{
    if (keyIndex >= 0 && keyIndex < m_keyConfigs.size()) {
        QJsonObject obj = m_keyConfigs[keyIndex].toJsonObject();
        obj["rgb_color"] = ((r & 0xFF) << 16) | ((g & 0xFF) << 8) | (b & 0xFF);
        m_keyConfigs[keyIndex] = obj;
        emit keyConfigsChanged();
    }
}

void KeyConfigManager::setKeyRgbBrightness(int keyIndex, int brightness)
{
    if (keyIndex >= 0 && keyIndex < m_keyConfigs.size()) {
        QJsonObject obj = m_keyConfigs[keyIndex].toJsonObject();
        obj["rgb_brightness"] = brightness;
        m_keyConfigs[keyIndex] = obj;
        emit keyConfigsChanged();
    }
}

void KeyConfigManager::previewKeyRgb(int keyIndex)
{
    QString port = currentPort();
    /* ★10-04 同 ledTestSet/onPreviewTick：currentPort() 只查 USB 串口，
     *   蓝牙通道下它恒为空 ⇒ 原来这里直接 return，按键设置里的"颜色预览"在
     *   BLE 下**从来没生效过**（用户拖调色器看不到灯变化）。 */
    if (port.isEmpty() && !bleChannelLive())
        return;
    if (keyIndex < 0 || keyIndex >= m_keyConfigs.size())
        return;

    /* 不立即发进程，而是标记“有待发的最新预览”，交给合并定时器以 ~25Hz 节流下发。
       同一颗灯的高频调用（拖拽）只保留最新一条；不同灯各占一个槽，互不覆盖。 */
    if (keyIndex > 2)
        return;   /* 固件 RGB 只有 idx 0..2（C1/C2/C3） */
    queueRgbCmd(keyIndex, false /*off*/, false /*test: 下发时从 m_keyConfigs 现取*/,
                true, 0, 0, 0, 0);
}

/* 12-19: 入队一条 RGB 预览命令（按 idx 独立存放；同 idx 后写覆盖先写） */
void KeyConfigManager::queueRgbCmd(int idx, bool off, bool test, bool en,
                                   int r, int g, int b, int bri)
{
    if (idx < 0 || idx > 2)
        return;
    RgbCmd &c = m_rgbCmd[idx];
    c.pending = true;
    c.off = off;
    c.test = test;
    c.en = en;
    c.r = r; c.g = g; c.b = b; c.bri = bri;
}

void KeyConfigManager::onPreviewTick()
{
    /* 12-19: 收集本拍所有待发通道（每颗灯独立 pending，按 m_rgbNext 起的轮询顺序）。
     * ★ 不再"每拍只发一条"：快路径（USB 直发 / BLE 常驻 serve）下同一拍把本拍所有
     *   pending 通道**批量一次发完** —— "全部熄灭"等 3 颗同拍下发，不再 3 颗占 3 个
     *   40ms 拍（旧实现仅定时器就贡献 80~120ms 延迟，表现为灯慢半拍才灭）。 */
    int order[3];
    int nPending = 0;
    for (int k = 0; k < 3; ++k) {
        int i = (m_rgbNext + k) % 3;
        if (m_rgbCmd[i].pending)
            order[nPending++] = i;
    }
    if (nPending == 0)
        return;
    /* 上一次预览进程还没结束（串口仍忙）就先不重复开进程，等下个 tick 重试，
       这样绝不会有两个预览进程并发抢同一个 COM 口 */
    if (m_previewProcess && m_previewProcess->state() != QProcess::NotRunning)
        return;

    /* 读/写占用串口时暂缓下发，保留 pending 等下一个 tick 重试（不丢预览） */
    if (m_process && m_process->state() != QProcess::NotRunning)
        return;

    /* ★★ 10-04 根因修复：这里**不能**只判 port 非空！
     * currentPort() 只查 USB 串口，蓝牙通道下它**恒为空** ⇒ 原来这行
     *   if (port.isEmpty()) { m_previewPending = false; return; }
     * 会把 BLE 预览**全部静默丢弃**（连 m_previewOff 的黑灯都发不出去）——
     * 这就是"USB 能亮、BLE 完全不亮"的根因。
     * 正确判据与 ledTestSet() / readConfig() 一致：**USB 有串口 或 BLE 在线**，任一即可。 */
    QString port = currentPort();
    if (port.isEmpty() && !bleChannelLive()) {
        /* 走到这里说明既没 USB 也没 BLE —— 命令发不出去。让用户看到原因，
         * 而不是"点了没反应"（10-04 连续多轮都在这个盲区里排查）。 */
        qDebug() << "[LedTest] preview ABORT: no device (port empty, BLE not live)";
        setStatus("未检测到设备（USB/蓝牙未连）");
        for (int i = 0; i < 3; ++i)
            m_rgbCmd[i].pending = false;   /* 无设备，放弃全部待发（含全部熄灭） */
        return;
    }

    /* 解析本拍所有待发通道为完整 payload（每颗灯的参数独立解析、独立快照） */
    struct OutCmd {
        int idx;
        bool off, test, en;
        int r, g, b, bri;
    };
    QList<OutCmd> outs;
    for (int q = 0; q < nPending; ++q) {
        const int keyIndex = order[q];
        const RgbCmd cmd = m_rgbCmd[keyIndex];   /* 取出快照 */
        bool en;
        int r, g, b, bri;
        if (cmd.off) {
            /* 熄灭覆盖：发黑色（en=1,r=g=b=0）把该键关掉 */
            en = true; r = 0; g = 0; b = 0; bri = 0;
        } else if (cmd.test) {
            /* 10-04 灯效测试态：payload 已由 ledTestSet/ledTestClear 快照。
             * 亮度用用户意图值下发（0~100），固件会再压到 15% —— 见 ws2812b.c。 */
            en  = cmd.en;
            r = cmd.r & 0xFF; g = cmd.g & 0xFF; b = cmd.b & 0xFF;
            bri = cmd.bri;
        } else {
            QJsonObject obj = m_keyConfigs[keyIndex].toJsonObject();
            /* rgb_enabled 在设备回包里是数字 1/0（config_worker 的 payload），而
             * QML 切换开关写回的是 JSON bool。QJsonValue::toBool() 对数字返回
             * false —— 直接用它会让"读取后预览"永远下发 en=0（开关显示开、灯不亮）。
             * 两种类型都兼容。 */
            const QJsonValue rgbEnabled = obj.value(QStringLiteral("rgb_enabled"));
            en = rgbEnabled.toBool() || rgbEnabled.toInt(0) != 0;
            int color = obj["rgb_color"].toInt();
            r = (color >> 16) & 0xFF;
            g = (color >> 8) & 0xFF;
            b = color & 0xFF;
            bri = obj["rgb_brightness"].toInt();
        }
        outs.append(OutCmd{keyIndex, cmd.off, cmd.test, en, r, g, b, bri});
        /* 10-04 排障：逐通道打印（格式保持，便于对照实际下发条数/顺序） */
        qDebug() << "[LedTest] preview start idx=" << keyIndex
                 << "en=" << (en ? 1 : 0)
                 << "rgb=" << r << "," << g << "," << b << "bri=" << bri
                 << "ledTest=" << (cmd.test && !cmd.off ? 1 : 0)
                 << "off=" << (cmd.off ? 1 : 0)
                 << "via=" << (port.isEmpty() ? "BLE" : "USB")
                 << "py=" << m_pythonPath;
    }
    m_rgbNext = (outs.last().idx + 1) % 3;   /* 下拍从最后发出的下一颗继续轮询 */

    /* 12-19: 本拍每条命令实际生效后的亮/灭态（有颜色且亮度>0 才算亮；off/全黑算灭） */
    auto outIsOn = [](const OutCmd &o) {
        return !o.off && o.en && ((o.r | o.g | o.b) != 0) && o.bri > 0;
    };

    /* ★ 11-23 快路径 1：USB 直发（12-19 改批量）：一次 open 把本拍所有帧拼成一次
     * write 连续下发（固件按帧头顺序解析，多条 rgb 命令背靠背处理）。
     * 端口偶发被探测占用时返回 false，自动回退到下面的 worker 路径。 */
    if (!port.isEmpty() && m_portDetector) {
        QList<PortDetector::UsbRgbReq> reqs;
        for (const OutCmd &o : outs) {
            reqs.append(PortDetector::UsbRgbReq{
                o.idx, o.en ? 1 : 0, o.r, o.g, o.b, o.bri});
        }
        if (m_portDetector->sendUsbRgbPreviews(port, reqs)) {
            for (const OutCmd &o : outs) {
                m_rgbCmd[o.idx].pending = false;
                updateRgbOutputState(o.idx, outIsOn(o));
            }
            return;
        }
    }

    /* ★★ 10-04 快路径 2：BLE 下复用常驻 serve 的 GATT 连接（12-19 改批量）：
     * 一次往 serve stdin 写多条 rgb 行，serve 按行顺序消费（毫秒级）。 */
    if (port.isEmpty() && m_lightMonitor) {
        QList<LightMonitor::ServeRgbReq> reqs;
        for (const OutCmd &o : outs) {
            reqs.append(LightMonitor::ServeRgbReq{
                o.idx, o.en, o.r, o.g, o.b, o.bri});
        }
        if (m_lightMonitor->sendRgbBatchViaServe(reqs)) {
            // 已交给 serve，无需起进程；也不要动 m_bleConfigOp / m_previewViaBle
            for (const OutCmd &o : outs) {
                m_rgbCmd[o.idx].pending = false;
                updateRgbOutputState(o.idx, outIsOn(o));
            }
            return;
        }
    }

    /* ---- 兜底：一次性 worker 进程（串口/BLE 独占），同一时刻只允许一个进程，
     *      所以本拍只发起轮询顺序里的第一条；剩下的保留 pending，等进程结束后的
     *      下一拍（此时若走快路径会一次批量发完）继续。 ---- */
    OutCmd o = outs.first();
    const int keyIndex = o.idx;
    const bool en = o.en;
    const int r = o.r, g = o.g, b = o.b, bri = o.bri;
    if (!m_previewProcess) {
        m_previewProcess = new QProcess(this);
        connect(m_previewProcess, &QProcess::finished, this, &KeyConfigManager::onPreviewFinished);
        connect(m_previewProcess, &QProcess::errorOccurred, this, &KeyConfigManager::onPreviewFinished);
    }
    m_previewProcess->setWorkingDirectory(QCoreApplication::applicationDirPath());
    /* 10-04 排障 + ★关键修复：预览命令要**按通道选 worker**。
     *   port 非空 -> USB:  config_worker.py     <port> rgb <k> <on> <r> <g> <b> <bri>
     *   port 为空 -> BLE: ble_config_worker.py  rgb <k> <on> <r> <g> <b> <bri> */
    if (!port.isEmpty()) {
        const QString usbWorker = findWorkerScript();
        if (!WorkerRuntime::legacyPythonWorkers()) {
            WorkerRuntime::startWorker(m_previewProcess, m_pythonPath, QStringLiteral("config"), usbWorker,
                                       {port, QStringLiteral("rgb"),
                                        QString::number(keyIndex),
                                        QString::number(en ? 1 : 0),
                                        QString::number(r), QString::number(g),
                                        QString::number(b), QString::number(bri)});
        } else {
            m_previewProcess->start(ensurePython(), {usbWorker, port, "rgb",
                                    QString::number(keyIndex),
                                    QString::number(en ? 1 : 0),
                                    QString::number(r), QString::number(g),
                                    QString::number(b), QString::number(bri)});
        }
        /* 预览进程占用串口期间暂停 PortDetector 探测，避免探测与预览抢同一独占 COM 口
           导致探测 open() 失败、误报“设备未连接”（与 read/write 行为一致） */
        if (m_portDetector) m_portDetector->setPortInUse(true);
    } else {
        /* 回退路径：BLE 走一次性 config worker —— 需暂停 serve 独占连接 */
        if (m_lightMonitor)
            m_lightMonitor->pauseBleServe();
        m_bleConfigOp = true;
        m_previewViaBle = true;   // 让 onPreviewFinished 知道要恢复 BLE serve
        {
            const QString bleWorker = findBleConfigWorker();
            const QStringList rgbArgs = {QStringLiteral("rgb"),
                                         QString::number(keyIndex),
                                         QString::number(en ? 1 : 0),
                                         QString::number(r), QString::number(g),
                                         QString::number(b), QString::number(bri)};
            if (!WorkerRuntime::legacyPythonWorkers()
                && WorkerRuntime::isNativeBleConfigScript(QFileInfo(bleWorker).fileName())) {
                WorkerRuntime::startWorker(m_previewProcess, m_pythonPath, QStringLiteral("ble-config"),
                                           bleWorker, rgbArgs);
            } else {
                m_previewProcess->start(ensurePython(), QStringList() << bleWorker << rgbArgs);
            }
        }
    }
    /* 只清本通道（首条）的 pending，其它通道保留给下一拍；
     * 若该 idx 期间又被点击，新事件会重新置 pending，等进程结束后下一 tick 再发最新值。 */
    m_rgbCmd[keyIndex].pending = false;
    updateRgbOutputState(keyIndex, outIsOn(o));
}

void KeyConfigManager::onPreviewFinished()
{
    /* 预览进程结束，释放串口占用，探测恢复。期间若又来新请求会在下一 tick 补发。
       进程对象复用，不 delete。errorOccurred 也会进这里（clamp 防止忙计数变负）。 */
    /* 10-04: 读 worker 的 stdout/stderr 落到调试输出 ——
     * worker 会打印 "DONE eff_bri=N"（固件回传的实际限幅值）或 ERROR 原因。
     * 此前预览进程输出**完全没人读**，失败也是静默的，排查只能靠猜。 */
    if (m_previewProcess) {
        const QByteArray pout = m_previewProcess->readAllStandardOutput();
        const QByteArray perr = m_previewProcess->readAllStandardError();
        if (!pout.isEmpty())
            qDebug() << "[LedTest] worker stdout:" << pout.trimmed();
        if (!perr.isEmpty())
            qDebug() << "[LedTest] worker stderr:" << perr.trimmed();
        if (m_previewProcess->exitCode() != 0) {
            qDebug() << "[LedTest] worker FAILED rc=" << m_previewProcess->exitCode();
            setStatus("RGB 下发失败（详见调试输出）");
        }
    }
    if (m_portDetector) m_portDetector->setPortInUse(false);
    /* 10-04: 走 BLE 的预览要恢复 LED serve（与 launchBleConfig/finishBleConfigIfNeeded
     * 同款收尾），否则 serve 被永久暂停，状态灯会失去联动。
     * ★ 同时必须清 m_bleConfigOp —— 它在预览启动时被置 true（见 onPreviewTick 的 BLE 分支），
     *   而 finishBleConfigIfNeeded() 只挂在 m_process 的回调上，**预览用的是 m_previewProcess**，
     *   不在这里清的话 m_bleConfigOp 会永久卡在 true ⇒ 后续所有 BLE 命令都发不出去。
     *   这正是"USB 能亮、BLE 不亮"的根因（第一个预览命令能发，之后全被占住）。 */
    if (m_previewViaBle) {
        m_previewViaBle = false;
        m_bleConfigOp = false;          // 预览不是"配置会话"，别占着这个标志
        if (m_lightMonitor)
            m_lightMonitor->resumeBleServe();
    }
}

void KeyConfigManager::clearKeyRgb(int keyIndex)
{
    /* 配置完/关弹窗时调用：经合并定时器下发一次黑色，使该键熄灭，
       回到“松开即灭”的空闲态（设备非按压时不应常亮）。 */
    if (keyIndex < 0 || keyIndex >= m_keyConfigs.size() || keyIndex > 2)
        return;
    /* ★10-04 同 ledTestSet/onPreviewTick：蓝牙通道下 currentPort() 恒为空，
     *   原来这里会直接 return ⇒ 关弹窗时"熄灯"命令在 BLE 下发不出去（灯会一直亮着）。 */
    if (currentPort().isEmpty() && !bleChannelLive())
        return;
    /* 12-19: 不再因 m_process 忙直接丢弃 —— 入队后 onPreviewTick 会等配置进程结束再发 */
    queueRgbCmd(keyIndex, true /*off*/, false, true, 0, 0, 0, 0);
}

/* ===================== C1/C2/C3 灯效测试（10-04）==========================
 * 需求：运行状态页要能单独控 C1/C2/C3 三颗 RGB 灯（颜色 + 亮度各自独立），
 *       但亮度**不得超过上限 30%**（12-19 从 15 放宽，默认仍 15%），且该限制要在
 *       **固件里锁死** —— 超过上限硬件主动压到上限。
 *
 * 分工：
 *   固件 ws2812b.c  s_rgb_cap_brightness()  ← 最终出灯口钳位，软件绕不过（真正的锁）
 *   本文件                                        ← UI 侧收敛 + 测试态管理
 *
 * 与"按键配置"的区别（重要）：
 *   previewKeyRgb() 读的是 m_keyConfigs[] 里的**持久配置**，会改用户配置。
 *   灯效测试是**临时态** —— 不写 m_keyConfigs、不落盘，页面切走即失效。
 *   所以这里用独立的成员保存测试色，经同一个合并定时器下发（复用 ~25Hz 节流，
 *   拖拽调色不会刷爆串口，也不会与按键配置预览抢同一个预览进程）。
 */

/* 固件 ws2812b.c 的 RGB_BRIGHTNESS_MAX_PCT，两边必须一致。
 * ★ 12-19: 出灯口上限从 15 抬到 30（默认仍 15%）。排查期间曾临时改成 100 取消限幅。
 *    改 kLedBrightnessHwCapPct 时**必须**同步改固件的 RGB_BRIGHTNESS_MAX_PCT（ws2812b.c）。
 *    固件侧的钳位对象是**亮度参数 bri**（不是已缩放的颜色值）——
 *    否则会出现双重降幅（10-04 踩过：上游按 bri 缩放后，出灯口再压一次会偏暗甚至全黑）。
 *    UI 只做量程提示，真正的限幅在固件。
 * ★ 上限(kLedBrightnessHwCapPct) 与 默认(kLedBrightnessDefaultPct) 是两件事：
 *    滑块量程取上限、初始/新配置取默认。过去初值直接取上限，抬上限时默认会被
 *    一起抬走，故拆成两个常量（均定义在文件头）。 */
int KeyConfigManager::ledBrightnessHardwareCap() const
{
    return kLedBrightnessHwCapPct;
}

int KeyConfigManager::ledBrightnessDefault() const
{
    return kLedBrightnessDefaultPct;
}

bool KeyConfigManager::rgbLightIsOn(int index) const
{
    return index >= 0 && index < 3 && m_rgbOutputOn[index];
}

void KeyConfigManager::updateRgbOutputState(int idx, bool on)
{
    if (idx < 0 || idx > 2)
        return;
    if (m_rgbOutputOn[idx] == on)
        return;
    m_rgbOutputOn[idx] = on;
    emit rgbLightStateChanged(idx, on);
}

void KeyConfigManager::ledTestSet(int ledIndex, int r, int g, int b, int brightnessPct)
{
    /* 只认 C1/C2/C3（索引 0/1/2）。越界直接忽略，不做任何下发。
     * ⚠️ 下面的 qDebug 是 10-04 排障用（"按亮灭固件无反应"），
     *    三个静默 return 点各打一条 —— 静默 return 是最难查的一类问题，
     *    宁可吵一点也不要让调用方猜为什么没反应。查完可保留（开销可忽略）。 */
    if (ledIndex < 0 || ledIndex > 2) {
        qDebug() << "[LedTest] set: bad index" << ledIndex;
        return;
    }
    /* ★10-04 修正：不能用 currentPort().isEmpty() 一刀切拒绝 ——
     * 蓝牙通道下 currentPort() 本就为空（它只查 USB 串口），
     * 那样会导致 BLE 已连时按亮/灭**直接被拦掉**，正是"没反应"的原因之一。
     * 正确判据与 readConfig() 一致：USB 有串口 **或** BLE 通道在线，任一即可。 */
    if (currentPort().isEmpty() && !bleChannelLive()) {
        qDebug() << "[LedTest] set: no device (no USB port and BLE not live)";
        return;
    }
    qDebug() << "[LedTest] set idx=" << ledIndex
             << "rgb=" << QString("%1,%2,%3").arg(r).arg(g).arg(b)
             << "bri=" << brightnessPct << "port=" << currentPort();

    /* UI 侧收敛到 0~100。**注意这不是安全边界** —— 用户可以传 100，
     * 固件仍会压到 15%。这里只是让滑块读数与显示一致。 */
    if (brightnessPct < 0)   brightnessPct = 0;
    if (brightnessPct > 100) brightnessPct = 100;
    r &= 0xFF; g &= 0xFF; b &= 0xFF;

    m_ledTestColor[ledIndex]    = (r << 16) | (g << 8) | b;
    m_ledTestBrightness[ledIndex] = brightnessPct;
    m_ledTestActive[ledIndex]     = true;

    /* 12-19: 只更新本通道(k=ledIndex)的待发槽，不动其它两颗灯的 pending。
     * 旧实现共用全局 m_previewKeyIndex，连点 C1→C2→C3 时前一拍命令会被后一次
     * 覆盖（或被"全部熄灭"队列抢走），造成某颗点了不亮 / 自己灭。 */
    queueRgbCmd(ledIndex, false, true /*test 快照*/, true, r, g, b, brightnessPct);

    /* ★ 12-19 整改（拖动亮度条模拟流水灯，BLE 延迟主因）：
     * 亮度 onMoved 每格只置 pending，原本要等 m_previewTimer 的 40ms 下一拍才发，
     * 快速拖动时中间亮度被"同 idx 后写覆盖"吞掉，肉眼表现为灯慢半拍/跳变。
     * 这里在 BLE 常驻 serve 就绪且无进程占用时，把这一帧**即时**下发并清掉 pending，
     * 不再排 40ms 队。USB 通道保留合并节流（vk_send_conf_frames 是同步串口写，
     * 若在 UI 线程每次 onMoved 都直发会卡界面），仍由 onPreviewTick 统一处理。
     * 任何前置条件不满足都不清 pending —— 兜底定时器照常会把最新值发出，不丢帧。 */
    if (currentPort().isEmpty() && m_lightMonitor && m_lightMonitor->bleServeUsable()
        && !(m_process && m_process->state() != QProcess::NotRunning)
        && !(m_previewProcess && m_previewProcess->state() != QProcess::NotRunning))
    {
        QList<LightMonitor::ServeRgbReq> one;
        one.append(LightMonitor::ServeRgbReq{ledIndex, true, r & 0xFF, g & 0xFF, b & 0xFF, brightnessPct});
        if (m_lightMonitor->sendRgbBatchViaServe(one)) {
            m_rgbCmd[ledIndex].pending = false;
            updateRgbOutputState(ledIndex, ((r | g | b) != 0) && brightnessPct > 0);
        }
    }
}

void KeyConfigManager::ledTestClear(int ledIndex)
{
    if (ledIndex < 0 || ledIndex > 2)
        return;
    /* ★10-04 同 ledTestSet：BLE 通道下 currentPort() 为空，不能据此拒绝 */
    if (currentPort().isEmpty() && !bleChannelLive())
        return;
    m_ledTestActive[ledIndex] = false;
    queueRgbCmd(ledIndex, true /*off*/, true, false, 0, 0, 0, 0);
}

void KeyConfigManager::ledTestClearAll()
{
    for (int i = 0; i < 3; ++i)
        m_ledTestActive[i] = false;

    /* 12-19 B 方案：一条命令让固件一帧全灭三颗（CONF_CMD_RGB_CLEAR_ALL=0x07 /
     * serve stdin "clearall"）。A 方案的三帧批量虽已合并到一拍，但 BLE 仍要
     * serve 逐条消费 3 行 GATT 写，肉眼仍有轻微延迟；B 方案只剩一次写。
     *
     * ★ 成功时必须清掉**全部** pending（含还没来得及发出的亮点命令）——
     *   否则下一拍 onPreviewTick 会把刚灭的灯重新点亮。
     * ★ 一次性 worker 正在占用串口/GATT 时不抢，回退到 pending 队列由
     *   onPreviewTick 等 worker 结束后重试（与既有并发策略一致）。 */
    const QString port = currentPort();
    const bool viaUsb = !port.isEmpty();
    const bool viaBle = !viaUsb && bleChannelLive();
    const bool busy = (m_process && m_process->state() != QProcess::NotRunning)
                   || (m_previewProcess && m_previewProcess->state() != QProcess::NotRunning);

    bool sent = false;
    if (!busy && viaUsb && m_portDetector)
        sent = m_portDetector->sendUsbRgbClearAll(port);
    else if (!busy && viaBle && m_lightMonitor)
        sent = m_lightMonitor->sendRgbClearAllViaServe();

    if (sent) {
        qDebug() << "[LedTest] clearall via" << (viaUsb ? "USB" : "BLE")
                 << "OK (single frame)";
        for (int i = 0; i < 3; ++i) {
            m_rgbCmd[i].pending = false;
            updateRgbOutputState(i, false);
        }
        return;
    }

    /* 回退：每颗灯各记一条 off，onPreviewTick 按轮询批量发出（A 方案）。 */
    qDebug() << "[LedTest] clearall fast path unavailable, fallback to batch off"
             << "busy=" << busy << "port=" << port << "ble=" << viaBle;
    for (int i = 0; i < 3; ++i)
        queueRgbCmd(i, true /*off*/, true, false, 0, 0, 0, 0);
}

static const QJsonArray keyboardKeyData = QJsonArray::fromVariantList({
    QJsonObject({{"text", "无"}, {"value", 0}}),
    QJsonObject({{"text", "A"}, {"value", 4}}),
    QJsonObject({{"text", "B"}, {"value", 5}}),
    QJsonObject({{"text", "C"}, {"value", 6}}),
    QJsonObject({{"text", "D"}, {"value", 7}}),
    QJsonObject({{"text", "E"}, {"value", 8}}),
    QJsonObject({{"text", "F"}, {"value", 9}}),
    QJsonObject({{"text", "G"}, {"value", 10}}),
    QJsonObject({{"text", "H"}, {"value", 11}}),
    QJsonObject({{"text", "I"}, {"value", 12}}),
    QJsonObject({{"text", "J"}, {"value", 13}}),
    QJsonObject({{"text", "K"}, {"value", 14}}),
    QJsonObject({{"text", "L"}, {"value", 15}}),
    QJsonObject({{"text", "M"}, {"value", 16}}),
    QJsonObject({{"text", "N"}, {"value", 17}}),
    QJsonObject({{"text", "O"}, {"value", 18}}),
    QJsonObject({{"text", "P"}, {"value", 19}}),
    QJsonObject({{"text", "Q"}, {"value", 20}}),
    QJsonObject({{"text", "R"}, {"value", 21}}),
    QJsonObject({{"text", "S"}, {"value", 22}}),
    QJsonObject({{"text", "T"}, {"value", 23}}),
    QJsonObject({{"text", "U"}, {"value", 24}}),
    QJsonObject({{"text", "V"}, {"value", 25}}),
    QJsonObject({{"text", "W"}, {"value", 26}}),
    QJsonObject({{"text", "X"}, {"value", 27}}),
    QJsonObject({{"text", "Y"}, {"value", 28}}),
    QJsonObject({{"text", "Z"}, {"value", 29}}),
    QJsonObject({{"text", "1"}, {"value", 30}}),
    QJsonObject({{"text", "2"}, {"value", 31}}),
    QJsonObject({{"text", "3"}, {"value", 32}}),
    QJsonObject({{"text", "4"}, {"value", 33}}),
    QJsonObject({{"text", "5"}, {"value", 34}}),
    QJsonObject({{"text", "6"}, {"value", 35}}),
    QJsonObject({{"text", "7"}, {"value", 36}}),
    QJsonObject({{"text", "8"}, {"value", 37}}),
    QJsonObject({{"text", "9"}, {"value", 38}}),
    QJsonObject({{"text", "0"}, {"value", 39}}),
    QJsonObject({{"text", "Enter"}, {"value", 40}}),
    QJsonObject({{"text", "Backspace"}, {"value", 42}}),
    QJsonObject({{"text", "Space"}, {"value", 44}}),
    QJsonObject({{"text", "Delete"}, {"value", 76}}),
    QJsonObject({{"text", "Tab"}, {"value", 43}}),
    QJsonObject({{"text", "Esc"}, {"value", 41}}),
    QJsonObject({{"text", "F1"}, {"value", 58}}),
    QJsonObject({{"text", "F2"}, {"value", 59}}),
    QJsonObject({{"text", "F3"}, {"value", 60}}),
    QJsonObject({{"text", "F4"}, {"value", 61}}),
    QJsonObject({{"text", "F5"}, {"value", 62}}),
    QJsonObject({{"text", "F6"}, {"value", 63}}),
    QJsonObject({{"text", "F7"}, {"value", 64}}),
    QJsonObject({{"text", "F8"}, {"value", 65}}),
    QJsonObject({{"text", "F9"}, {"value", 66}}),
    QJsonObject({{"text", "F10"}, {"value", 67}}),
    QJsonObject({{"text", "F11"}, {"value", 68}}),
    QJsonObject({{"text", "F12"}, {"value", 69}})
});

QStringList KeyConfigManager::keyNameList() const
{
    QStringList names;
    for (int i = 0; i < keyboardKeyData.size(); i++) {
        names.append(keyboardKeyData[i].toObject()["text"].toString());
    }
    return names;
}

QVariantList KeyConfigManager::keyValueList() const
{
    QVariantList values;
    for (int i = 0; i < keyboardKeyData.size(); i++) {
        values.append(keyboardKeyData[i].toObject()["value"].toInt());
    }
    return values;
}

int KeyConfigManager::getKeycodeIndex(int keyIndex) const
{
    if (keyIndex < 0 || keyIndex >= m_keyConfigs.size()) return 0;
    int keycode = m_keyConfigs[keyIndex].toJsonObject()["keycode"].toInt();
    for (int i = 0; i < keyboardKeyData.size(); i++) {
        if (keyboardKeyData[i].toObject()["value"].toInt() == keycode)
            return i;
    }
    return 0;
}

QJsonArray KeyConfigManager::configsToJson()
{
    QJsonArray arr;
    for (const QVariant &v : m_keyConfigs) {
        arr.append(v.toJsonObject());
    }
    return arr;
}

void KeyConfigManager::onProcessReadyRead()
{
    /* 12-28: 陀螺仪校准是长驻 worker（内部轮询固件状态机并逐行输出 GYRO_CAL），
     * 这里边收边解析，让界面实时显示当前步骤；其它一次性操作仍留给 finished 统一处理。 */
    if (m_currentOp == OP_GYRO_CAL && m_process) {
        m_gyroCalOutBuf.append(m_process->readAllStandardOutput());
        int nl;
        while ((nl = m_gyroCalOutBuf.indexOf('\n')) >= 0) {
            const QByteArray line = m_gyroCalOutBuf.left(nl);
            m_gyroCalOutBuf.remove(0, nl + 1);
            handleGyroCalLine(QString::fromUtf8(line));
        }
    }
}

void KeyConfigManager::onProcessFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    m_workerWatchdog.stop();
    const bool timedOut = m_workerTimedOut;
    m_workerTimedOut = false;
    setBusy(false);
    if (m_portDetector) m_portDetector->setPortInUse(false);

    /* 12-25: 看门狗强杀的收尾 —— 给明确失败反馈并清干净，不落入通用空输出分支 */
    if (timedOut) {
        if (m_currentOp == OP_GYRO_CAL) {
            if (m_process) {
                QProcess *p = m_process;
                m_process = nullptr;
                p->deleteLater();
            }
            m_gyroCalRunning = false;
            m_gyroCalError = true;
            m_gyroCalStatusText = QStringLiteral("设备响应超时，请重试");
            emit gyroCalChanged();
            m_currentOp = OP_NONE;
            if (m_bleConfigOp && m_lightMonitor)
                m_lightMonitor->forceCheckBleNow();
            finishBleConfigIfNeeded();
            maybeRunPendingRead();
            return;
        }
        if (m_process) {
            QProcess *p = m_process;
            m_process = nullptr;
            p->deleteLater();
        }
        const bool stillConnected = (m_portDetector && m_portDetector->deviceConnected())
                || (m_lightMonitor && m_lightMonitor->bleConnected());
        if (stillConnected)
            setStatus("设备响应超时，请重试");
        if (m_bleConfigOp && m_lightMonitor)
            m_lightMonitor->forceCheckBleNow();
        handleFallbackReadFailed(m_bleConfigOp);
        emit configFailed(QStringLiteral("设备响应超时，请重试"));
        finishBleConfigIfNeeded();
        maybeRunPendingRead();
        return;
    }

    if (m_currentOp == OP_GYRO_CAL) {
        /* 12-28: 陀螺仪校准 worker 收尾 */
        if (m_process) {
            m_gyroCalOutBuf.append(m_process->readAllStandardOutput());
            m_configStderrBuf.append(m_process->readAllStandardError());
            int nl;
            while ((nl = m_gyroCalOutBuf.indexOf('\n')) >= 0) {
                handleGyroCalLine(QString::fromUtf8(m_gyroCalOutBuf.left(nl)));
                m_gyroCalOutBuf.remove(0, nl + 1);
            }
            if (!m_gyroCalOutBuf.trimmed().isEmpty())
                handleGyroCalLine(QString::fromUtf8(m_gyroCalOutBuf));
            m_gyroCalOutBuf.clear();
            if (!m_gyroCalGotLine) {
                m_gyroCalError = true;
                m_gyroCalStatusText = m_gyroCalUnsupported
                        ? QStringLiteral("当前固件不支持陀螺仪校准，请先升级固件")
                        : QStringLiteral("校准命令无响应，请重试");
            } else if (m_gyroCalOp == 1 && m_gyroCalRunning) {
                m_gyroCalRunning = false;
                if (!m_gyroCalError) {
                    m_gyroCalError = true;
                    m_gyroCalStatusText = QStringLiteral("校准中断，请重试");
                }
            }
            emit gyroCalChanged();
            qDebug() << "[GyroCal] finished exitCode=" << exitCode
                     << "gotLine=" << m_gyroCalGotLine
                     << "unsupported=" << m_gyroCalUnsupported
                     << "text=" << m_gyroCalStatusText;
            m_process->deleteLater();
            m_process = nullptr;
        }
        m_gyroCalRunning = false;
        m_currentOp = OP_NONE;
        finishBleConfigIfNeeded();
        maybeRunPendingRead();
        return;
    }

    if (m_process) {
        QByteArray output = m_process->readAllStandardOutput();
        QString text = QString::fromUtf8(output);

        qDebug() << "Config finished, exitCode=" << exitCode << "output=" << text.left(200);

        bool hasDone = text.contains("DONE");
        bool hasJson = false;
        m_configStderrBuf.append(m_process->readAllStandardError());  /* 12-13: 收尾补读，防 last-chunk 丢 */

        QStringList lines = text.split("\n", Qt::SkipEmptyParts);
        bool usbAudioParsed = false;
        bool usbAudioUnsupported = false;
        int usbAudioResult = -1;
        for (const QString &line : lines) {
            QString trimmed = line.trimmed();
            if (trimmed.startsWith("USB_AUDIO_UNSUPPORTED")) {
                usbAudioUnsupported = true;
                continue;
            }
            if (trimmed.startsWith("USB_AUDIO ")) {
                const QStringList p = trimmed.split(' ', Qt::SkipEmptyParts);
                if (p.size() >= 5) {
                    m_usbAudioCaps = p.at(2).toInt() & 0xFF;
                    m_usbAudioMode = (p.at(3).toInt() == 1) ? 1 : 0;
                    usbAudioResult = p.at(4).toInt();
                    m_usbAudioAvailable = true;
                    m_usbAudioProbed = true;
                    usbAudioParsed = true;
                }
                continue;
            }
            /* 09-03: BLE worker 的 "SLOT n"(1~3=设备当前激活槽) -> 同步 UI 槽 tab。
             * 仅更新高亮不触发重读(该次读写本就按真实槽执行); USB worker 无此行。 */
            if (trimmed.startsWith("SLOT ")) {
                bool ok = false;
                int n = trimmed.mid(5).trimmed().toInt(&ok);
                if (ok && n >= 1 && n <= 4 && m_slot != n - 1) {
                    m_slot = n - 1;
                    emit slotChanged();
                    qDebug() << "[KeyConfig] BLE slot synced:" << n;
                }
            } else if (trimmed.startsWith("VERSION ")) {
                /* 09-03: BLE worker 透传的固件版本号(INFO 响应自带, 与 USB deviceVersion
                 * 同源)。写回 LightMonitor 供连接状态显示拼接 "vX.Y.Z"(蓝牙-only 时也能看到版本)。 */
                QString ver = trimmed.mid(8).trimmed();
                if (m_lightMonitor && !ver.isEmpty())
                    m_lightMonitor->setBleDeviceVersion(ver);
                /* 12-19: USB 通道读配置回包同样带 VERSION 行 —— 回写 PortDetector，
                 * 顶部状态栏版本号立即刷新（不必等下一轮 1.5s 串口探测）。 */
                if (m_portDetector && m_portDetector->deviceConnected() && !ver.isEmpty())
                    m_portDetector->reportDeviceVersion(ver);
                qDebug() << "[KeyConfig] version:" << ver;
            } else if (trimmed.startsWith("{")) {
                QJsonDocument doc = QJsonDocument::fromJson(trimmed.toUtf8());
                if (!doc.isNull()) {
                    QJsonObject obj = doc.object();
                    QJsonArray keys = obj["keys"].toArray();
                    m_keyConfigs.clear();
                    for (int i = 0; i < keys.size() && i < 3; i++) {
                        m_keyConfigs.append(QVariant(keys[i].toObject()));
                    }
                    QString modeStr = obj["air_mouse_mode"].toString("toggle");
                    QString speedStr = obj["air_mouse_speed"].toString("medium");
                    int newMode = (modeStr == "hold") ? 1 : ((modeStr == "tap_hold") ? 2 : 0);
                    int newSpeed = (speedStr == "slow") ? 0 : ((speedStr == "fast") ? 2 : 1);
                    int newSleep = obj["sleep_min"].toInt(45);   /* 08-27: 旧固件无此字段->45 */
                    /* 11-24: 旧固件无该字段 -> toInt(1) 默认经典，与旧行为一致 */
                    int newTransport = obj["hid_transport"].toInt(1);
                    newTransport = (newTransport == 0) ? 0 : 1;
                    if (m_hidTransport != newTransport) {
                        m_hidTransport = newTransport;
                        emit hidTransportChanged();
                    }
                    /* 11-24: 旧固件无该字段 -> toInt(3) 默认都开 */
                    int newBtFlags = obj["bt_en_flags"].toInt(3);
                    if (newBtFlags < 0 || newBtFlags > 3) newBtFlags = 3;
                    if (m_btEnFlags != newBtFlags) {
                        m_btEnFlags = newBtFlags;
                        emit btEnFlagsChanged();
                    }
                    /* 12-20: HID 模式（旧固件无该字段 -> 0=键鼠，与旧行为一致） */
                    int newHidMode = obj["hid_mode"].toInt(0);
                    newHidMode = (newHidMode == 1) ? 1 : 0;
                    if (m_hidMode != newHidMode) {
                        m_hidMode = newHidMode;
                        emit hidModeChanged();
                    }
                    /* 12-21: 回读结果记入当前槽缓存，供下次切槽立即回显 */
                    if (m_slot >= 0 && m_slot < 4) {
                        m_slotBtCache[m_slot] = m_btEnFlags;
                        m_slotHidCache[m_slot] = m_hidMode;
                    }
                    /* 12-28: 15 张卡片触摸板 profile（0..6 卡片参数/自定义轨迹，7..14 EC 各动作块自定义轨迹） */
                    if (obj.contains("tp_profiles")) {
                        QJsonArray tpa = obj["tp_profiles"].toArray();
                        if (tpa.size() >= kTpBaseCardCount) {
                            QVariantList profs;
                            for (int i = 0; i < kTpBaseCardCount; ++i)
                                profs.append(sanitizedTpProfile(tpa.at(i).toObject().toVariantMap()));
                            /* 旧固件只回 7 张卡：EC 各动作块先沿用 6=EC 卡的共享轨迹 */
                            for (int i = kTpBaseCardCount; i < kTpProfileCount; ++i) {
                                if (i < tpa.size())
                                    profs.append(sanitizedTpProfile(tpa.at(i).toObject().toVariantMap()));
                                else
                                    profs.append(profs.at(6));
                            }
                            m_tpProfiles = profs;
                            emit tpProfilesChanged();
                            qDebug() << "[KeyConfig] tp_profiles parsed:" << tpa.size()
                                     << "profiles (normalized to" << kTpProfileCount << ")";
                        }
                    } else {
                        qDebug() << "[KeyConfig] tp_profiles absent in config JSON";
                    }
                    /* 12-19 界面联动: 读到的"HID 通道指向已关闭协议栈"的矛盾配置(旧配置/别处写入)
                     * 按实际可用的通道对齐显示（写入时随之落盘，固件侧另有兜底） */
                    if (normalizeHidTransport())
                        qDebug() << "[KeyConfig] HID transport auto-aligned to"
                                 << (m_hidTransport == 0 ? "BLE" : "BR/EDR")
                                 << "btEnFlags=" << m_btEnFlags;
                    if (m_airMouseMode != newMode) {
                        m_airMouseMode = newMode;
                        emit airMouseModeChanged();
                    }
                    if (m_airMouseSpeed != newSpeed) {
                        m_airMouseSpeed = newSpeed;
                        emit airMouseSpeedChanged();
                    }
                    if (m_sleepMin != newSleep) {
                        m_sleepMin = newSleep;
                        emit sleepMinChanged();
                    }
                    /* 09-03: 摇一摇。旧固件 worker 不回这些字段 -> 保持默认(关/中/无) */
                    int newShakeEn = obj["shake_enabled"].toInt(0);
                    int newShakeSens = obj["shake_sens"].toInt(1);
                    QJsonObject skObj = obj["shake_key"].toObject();
                    QString newShakeAction = skObj["action"].toString("none");
                    int newShakeMod = skObj["modifier"].toInt(0);
                    int newShakeKc = skObj["keycode"].toInt(0);
                    bool shakeDirty = (m_shakeEnabled != newShakeEn)
                            || (m_shakeSens != newShakeSens)
                            || (m_shakeAction != newShakeAction)
                            || (m_shakeModifier != newShakeMod)
                            || (m_shakeKeycode != newShakeKc);
                    if (shakeDirty) {
                        m_shakeEnabled = (newShakeEn == 1) ? 1 : 0;
                        m_shakeSens = (newShakeSens >= 0 && newShakeSens <= 2) ? newShakeSens : 1;
                        m_shakeAction = newShakeAction;
                        m_shakeModifier = newShakeMod;
                        m_shakeKeycode = newShakeKc;
                        emit shakeChanged();
                    }
                    /* 09-05: L2/L3/L1 侧键。旧 worker/旧固件不回这些字段 -> 保持默认 */
                    QVariantMap newL2 = sanitizedLKey(obj["l2_key"].toObject().toVariantMap(), defaultLKey(1), true);
                    QVariantMap newL3 = sanitizedLKey(obj["l3_key"].toObject().toVariantMap(), defaultLKey(2), true);
                    QVariantMap newL1 = sanitizedLKey(obj["l1_key"].toObject().toVariantMap(), defaultL1Key(), true);
                    if (m_l2Key != newL2) { m_l2Key = newL2; emit l2KeyChanged(); }
                    if (m_l3Key != newL3) { m_l3Key = newL3; emit l3KeyChanged(); }
                    if (m_l1Key != newL1) { m_l1Key = newL1; emit l1KeyChanged(); }
                    /* 09-05: EC 编码器三手势。旧 worker/旧固件不回 -> 保持默认(滚轮/中键/滚轮) */
                    QVariantMap newEcCw = sanitizedEcKey(obj["ec_cw_key"].toObject().toVariantMap(), defaultEcKey(5), true);
                    QVariantMap newEcPr = withEcPressGestureDefaults(sanitizedEcKey(obj["ec_press_key"].toObject().toVariantMap(), defaultEcKey(4), true));
                    QVariantMap newEcCc = sanitizedEcKey(obj["ec_ccw_key"].toObject().toVariantMap(), defaultEcKey(6), true);
                    /* 10-04: EC 按压滚动上/下。旧 worker/旧固件(回包 304B)不回这两字段
                     * -> 空 map 走 sanitizedEcKey 落到默认(滚轮上/下), 与旋转键一致 */
                    QVariantMap newEcCwPr = sanitizedEcKey(obj["ec_cw_press_key"].toObject().toVariantMap(), defaultEcKey(5), true);
                    QVariantMap newEcCcPr = sanitizedEcKey(obj["ec_ccw_press_key"].toObject().toVariantMap(), defaultEcKey(6), true);
                    if (m_ecCwKey != newEcCw || m_ecPressKey != newEcPr || m_ecCcwKey != newEcCc ||
                        m_ecCwPressKey != newEcCwPr || m_ecCcwPressKey != newEcCcPr) {
                        m_ecCwKey = newEcCw;
                        m_ecPressKey = newEcPr;
                        m_ecCcwKey = newEcCc;
                        m_ecCwPressKey = newEcCwPr;
                        m_ecCcwPressKey = newEcCcPr;
                        emit ecKeysChanged();
                    }
                    qDebug() << "Parsed" << m_keyConfigs.size() << "keys.";
                    for (int k = 0; k < m_keyConfigs.size(); k++) {
                        QJsonObject o = m_keyConfigs[k].toJsonObject();
                        qDebug() << "  key[" << k << "]:" << o["name"].toString() << "action=" << o["action"].toString() << "mod=" << o["modifier"].toInt() << "kc=" << o["keycode"].toInt();
                    }
                    qDebug() << "Air mouse mode=" << m_airMouseMode << "speed=" << m_airMouseSpeed;
                    qDebug() << "Shake en=" << m_shakeEnabled << "sens=" << m_shakeSens
                             << "action=" << m_shakeAction << "mod=" << m_shakeModifier
                             << "kc=" << m_shakeKeycode;
                    emit keyConfigsChanged();
                    hasJson = true;
                }
            }
        }

        qDebug() << "hasJson=" << hasJson << "hasDone=" << hasDone << "keyConfigs size=" << m_keyConfigs.size();
        /* 12-20: 设备级 USB 音频模式操作收尾（独立于键配置状态机） */
        if (m_currentOp == OP_USB_AUDIO) {
            const bool uaConnected = (m_portDetector && m_portDetector->deviceConnected())
                    || (m_lightMonitor && m_lightMonitor->bleConnected());
            m_busy = false;   /* 顶层已 setBusy(false)，这里保持显式幂等 */
            if (usbAudioParsed) {
                m_usbAudioReadFailed = false;
                if (m_usbAudioWant < 0)
                    m_usbAudioProbeRetries = 0;
                if (uaConnected) {
                    if (m_usbAudioWant >= 0) {
                        if (usbAudioResult == 0)
                            setStatus(m_usbAudioMode == 1 ? "已切换为 USB 麦克风模式"
                                                          : "已切回蓝牙模式（设备重启生效）");
                        else if (usbAudioResult == 1)
                            setStatus("USB 音频参数非法，设置未改变");
                        else
                            setStatus("USB 音频设置保存失败，设置未改变");
                    }
                }
            } else if (usbAudioUnsupported) {
                /* 固件 >= 2.0.0 已知支持 0x08：BLE 桥超时属于通信失败，不能据此判成
                 * “固件不支持”。旧固件（< 2.0.0）直接按不支持处理；新固件偶发超时
                 * 自动重试，多次仍失败则标为“读取失败”，不显示“请先升级固件”。 */
                const bool commTimeout = m_configStderrBuf.contains("bridge timeout")
                        || m_configStderrBuf.contains("no notify response")
                        || text.contains("no notify response");
                QString curVer;
                if (m_lightMonitor && !m_lightMonitor->bleDeviceVersion().isEmpty())
                    curVer = m_lightMonitor->bleDeviceVersion();
                else if (m_portDetector)
                    curVer = m_portDetector->deviceVersion();
                const QStringList vp = curVer.split('.', Qt::SkipEmptyParts);
                const bool knownOldFirmware = (vp.size() >= 2 && vp.at(0).toInt() < 2);
                if (commTimeout && !knownOldFirmware) {
                    if (m_usbAudioProbeRetries < 2) {
                        ++m_usbAudioProbeRetries;
                        m_usbAudioProbed = false;
                        m_usbAudioAvailable = false;
                        m_usbAudioReadFailed = false;
                        qWarning() << "[UsbAudio] BLE settings read timeout, retry"
                                   << m_usbAudioProbeRetries;
                        if (uaConnected)
                            setStatus("USB 音频状态读取超时，正在重试...");
                        QTimer::singleShot(800, this, &KeyConfigManager::refreshUsbAudio);
                    } else {
                        m_usbAudioAvailable = false;
                        m_usbAudioProbed = true;
                        m_usbAudioReadFailed = true;
                        if (uaConnected)
                            setStatus("USB 音频状态读取失败，请稍后重试");
                    }
                } else {
                    m_usbAudioAvailable = false;
                    m_usbAudioProbed = true;
                    m_usbAudioReadFailed = false;
                    if (uaConnected)
                        setStatus("当前固件不支持 USB 音频模式，请先升级固件");
                }
            } else {
                if (m_usbAudioWant >= 0) {
                    QString reason = extractWorkerError(text.toUtf8());
                    if (reason.isEmpty())
                        reason = extractWorkerError(m_configStderrBuf);
                    if (uaConnected)
                        setStatus(reason.isEmpty() ? "USB 音频设置失败，请重试"
                                                   : QStringLiteral("USB 音频设置失败：") + reason);
                } else if (!m_usbAudioAvailable) {
                    m_usbAudioProbed = true;
                    m_usbAudioReadFailed = true;
                    if (uaConnected)
                        setStatus("USB 音频状态读取失败，请稍后重试");
                }
            }
            qDebug() << "[UsbAudio] finished want=" << m_usbAudioWant
                     << "parsed=" << usbAudioParsed << "unsupported=" << usbAudioUnsupported
                     << "mode=" << m_usbAudioMode << "caps=" << m_usbAudioCaps
                     << "result=" << usbAudioResult;
            emit usbAudioChanged();
            m_currentOp = OP_NONE;
            m_usbAudioWant = -1;
            m_process->deleteLater();
            m_process = nullptr;
            finishBleConfigIfNeeded();
            maybeRunPendingRead();
            return;
        }
        /* 12-19: 进程收尾时若设备已经全断，不再写"操作成功/失败"到状态栏，
         * 避免断连页面残留旧提示（未连接时状态栏应为空）。 */
        const bool stillConnected = (m_portDetector && m_portDetector->deviceConnected())
                || (m_lightMonitor && m_lightMonitor->bleConnected());
        if (hasDone) {
            if (stillConnected) setStatus("操作成功");
            switch (m_currentOp) {
            case OP_READ:
                if (stillConnected) {
                    emit configReadComplete();
                    m_hideCardsIfReadFails = false;   /* 重读成功: 卡片继续显示新数据 */
                    if (!m_configRead) {
                        m_configRead = true;
                        emit configReadChanged();
                    }
                    /* 12-20: 配置读成功后顺带探测设备级 USB 音频模式（等本次 worker 完全收尾）。
                     * 12-25: 只在本次连接尚未探测过时发一次；设备断开/重连时
                     * resetUsbAudioState() 会复位 m_usbAudioProbed，重连后自动再探。 */
                    if (!m_usbAudioProbed)
                        QTimer::singleShot(120, this, &KeyConfigManager::refreshUsbAudio);
                }
                break;
            case OP_WRITE: emit configWriteComplete(); break;
            case OP_RESET: emit configResetComplete(); break;
            case OP_COPY:
                /* 12-03: 复制成功 —— 目标槽内容变了，立即重读把它刷进界面。
                 * 必须用 QueuedConnection: 此刻本函数还没走到 m_process=nullptr,
                 * 直接调 readConfig() 会被"正在处理中"挡掉。 */
                if (stillConnected) {
                    setStatus(QString("已复制到%1，正在刷新...").arg(slotDisplayName(m_slot)));
                    emit configCopyComplete();
                    QMetaObject::invokeMethod(this, "readConfig", Qt::QueuedConnection);
                }
                break;
            default: emit configReadComplete(); break;
            }
        } else {
            if (stillConnected) setStatus("操作失败");
            /* 12-13: 失败原因几乎都在 stderr(worker 的 log() 全走 stderr)，
             * 此前只看 stdout ⇒ text 为空就显示"无响应"，把 AccessDenied /
             * notify 超时 / MTU 不足等真实原因全吞掉了，客户与我们都没法定位。
             * 优先级：stdout 里的 ERROR 行 > stderr 里的 ERROR 行 > 退出码提示。 */
            QString reason = extractWorkerError(text.toUtf8());
            if (reason.isEmpty())
                reason = extractWorkerError(m_configStderrBuf);
            if (reason.isEmpty() && exitCode != 0)
                reason = QStringLiteral("worker 异常退出(码 %1)，未输出错误详情").arg(exitCode);
            if (reason.isEmpty())
                reason = QStringLiteral("设备未返回数据(worker 无错误输出)");
            qWarning() << "[KeyConfig] 操作失败:" << reason;
            /* 12-19: BLE 操作失败(断连/notify 被拒等)时别让界面继续停在"已连接"，
             * 立刻让 LightMonitor 补一次 status 探测(断连一次即采信)。 */
            if (m_bleConfigOp && m_lightMonitor)
                m_lightMonitor->forceCheckBleNow();
            handleFallbackReadFailed(m_bleConfigOp);   /* 12-19: 拔 USB 切 BLE 的重读失败 -> BLE 也读不到才隐藏卡片 */
            emit configFailed(reason);
        }
        m_process->deleteLater();
        m_process = nullptr;
        finishBleConfigIfNeeded();   /* 09-03: BLE 配置结束恢复 LED serve */
    }
    maybeRunPendingRead();
}

void KeyConfigManager::onProcessError(QProcess::ProcessError error)
{
    m_workerWatchdog.stop();
    const bool timedOut = m_workerTimedOut;
    m_workerTimedOut = false;
    setBusy(false);
    if (m_portDetector) m_portDetector->setPortInUse(false);
    QString msg;
    if (timedOut) {
        msg = QStringLiteral("BLE 操作超时（链路响应较慢），请重试");
    } else {
        switch (error) {
        case QProcess::FailedToStart: msg = "无法启动配置进程 (缺少 vibekey_worker 或安装不完整)"; break;
        case QProcess::Crashed: msg = "进程崩溃"; break;
        case QProcess::Timedout: msg = "超时"; break;
        default: msg = "通信错误"; break;
        }
        /* 12-13: 崩溃/启动失败时 stderr 里常有 traceback 或模块缺失原因，带上 */
        QString detail = extractWorkerError(m_configStderrBuf);
        if (detail.isEmpty())
            detail = QString::fromUtf8(m_configStderrBuf).trimmed().left(160);
        if (!detail.isEmpty())
            msg += QStringLiteral("：%1").arg(detail);
    }
    if (m_currentOp == OP_GYRO_CAL) {
        m_gyroCalRunning = false;
        m_gyroCalError = true;
        m_gyroCalStatusText = QStringLiteral("校准进程异常，请重试");
        m_currentOp = OP_NONE;
        emit gyroCalChanged();
    }
    /* 12-19: 设备已全断时不要重新写入状态文本(断连页面保持空提示) */
    {
        const bool stillConnected = (m_portDetector && m_portDetector->deviceConnected())
                || (m_lightMonitor && m_lightMonitor->bleConnected());
        if (stillConnected) setStatus(msg);
    }
    /* 12-19: BLE 进程崩溃/启动失败同样立即校正连接态 */
    if (m_bleConfigOp && m_lightMonitor)
        m_lightMonitor->forceCheckBleNow();
    handleFallbackReadFailed(m_bleConfigOp);   /* 12-19: 进程崩溃/启动失败同理: BLE 读不到才隐藏卡片 */
    emit configFailed(msg);
    if (m_process) {
        m_process->deleteLater();
        m_process = nullptr;
        finishBleConfigIfNeeded();   /* 09-03: BLE 配置结束恢复 LED serve */
    }
    maybeRunPendingRead();
}

void KeyConfigManager::startCapture(int keyIndex, int gesture)
{
    /* 09-07: C 键(0-2)三手势捕获索引 = base + ki*3 + gesture;
     * L 键(3/5/6, 主键快捷键捕获)保持原索引(=卡片索引) —— L 键【三手势】捕获
     * 走 startLKeyGestureCapture(li*3 区)。其余(EC 等)保持原索引。 */
    const int target = (keyIndex >= 0 && keyIndex < 3)
            ? (kCKeyGestureBase + keyIndex * 3 + gesture) : keyIndex;
    qDebug() << "[Capture] startCapture keyIndex=" << keyIndex << "gesture=" << gesture << "target=" << target;
    beginCapture(target);
}

/* 09-07: L 键三手势捕获(which 0=L2 1=L3 2=L1; gesture 0=单击 1=双击 2=长按)。
 * 捕获索引 = kLKeyGestureBase + li*3 + gesture。 */
void KeyConfigManager::startLKeyGestureCapture(int which, int gesture)
{
    if (which < 0 || which > 2 || gesture < 0 || gesture > 2)
        return;
    const int li = lGestureOrdinalFromWhich(which);
    const int target = kLKeyGestureBase + li * 3 + gesture;
    qDebug() << "[Capture] startLKeyGestureCapture which=" << which << "gesture=" << gesture << "target=" << target;
    beginCapture(target);
}

/* 09-07: 捕获公共入口 —— 置索引并复位钩子状态(原 startCapture 主体)。 */
void KeyConfigManager::beginCapture(int target)
{
    // 如果已经在捕获同一个键，不重复启动（防止修饰键触发QML焦点事件重复调用）
    if (m_captureIndex == target) return;
    m_captureIndex = target;
    m_captureMods = 0;
#ifndef Q_OS_WIN
    m_platformMods = 0;
#endif
#ifdef Q_OS_WIN
    // m_lastMod 仅 Windows 低层键盘钩子使用(头文件在 Q_OS_WIN 下声明)
    m_lastMod = 0;
#endif
    m_prevKeys.clear();
    memset(m_prevKeyState, 0, sizeof(m_prevKeyState));
#ifdef Q_OS_WIN
    // 连接修饰键超时信号
    if (!m_modifierTimer.isActive()) {
        connect(&m_modifierTimer, &QTimer::timeout, this, &KeyConfigManager::onModifierTimeout, Qt::UniqueConnection);
    }
    m_modifierTimer.stop();
    m_lastMod = 0;
    syncKeyboardHook();
#elif defined(Q_OS_MACOS)
    /* 裸修饰键轮询: 捕获期间运行, 复刻 Windows 的 500ms 修饰键超时语义 */
    m_macPeakMods = 0;
    m_macPendingMods = 0;
    m_macModGrace.stop();
    m_macModPoll.start();
#endif
    emit capturingChanged();
}

void KeyConfigManager::cancelCapture()
{
    m_captureIndex = -1;
    m_captureMods = 0;
    m_prevMods = 0;
#ifdef Q_OS_WIN
    m_lastMod = 0;
    m_modifierTimer.stop();
    syncKeyboardHook();
#elif defined(Q_OS_MACOS)
    m_macModPoll.stop();
    m_macModGrace.stop();
    m_macPeakMods = 0;
    m_macPendingMods = 0;
#endif
    m_prevKeys.clear();
    emit capturingChanged();
}

int KeyConfigManager::findKeyIndexByHid(int modifier, int keycode) const
{
    for (int i = 0; i < m_keyConfigs.size(); ++i) {
        QJsonObject obj = m_keyConfigs[i].toJsonObject();
        if (obj["modifier"].toInt() == modifier && obj["keycode"].toInt() == keycode)
            return i;
    }
    return -1;
}

// pollCapture removed — WH_KEYBOARD_LL hook replaces polling

void KeyConfigManager::setAirMouseMode(int mode)
{
    if (mode < 0) mode = 0;
    if (mode > 2) mode = 2;
    if (m_airMouseMode == mode) return;
    m_airMouseMode = mode;
    emit airMouseModeChanged();
}

void KeyConfigManager::setAirMouseSpeed(int speed)
{
    if (speed < 0) speed = 0;
    if (speed > 2) speed = 2;
    if (m_airMouseSpeed == speed) return;
    m_airMouseSpeed = speed;
    emit airMouseSpeedChanged();
}

/* ===================== 09-03 摇一摇 ===================== */

/* 捕获完成统一收尾: 按目标索引路由到按键或摇一摇快捷键, 复位捕获状态。
 * 键盘钩子(按键按下)与修饰键超时(纯修饰键)两条路径都走这里。 */
void KeyConfigManager::finishCapture(int modifier, int keycode)
{
    int ki = m_captureIndex;
    if (ki == -1)
        return;
    m_captureIndex = -1;
#ifdef Q_OS_WIN
    m_modifierTimer.stop();
    syncKeyboardHook();
#elif defined(Q_OS_MACOS)
    m_macModPoll.stop();
    m_macModGrace.stop();
    m_macPeakMods = 0;
    m_macPendingMods = 0;
#endif
    if (ki >= 0) {
        if (ki == kL1CaptureIndex) {
            setLKeyKey(2, modifier, keycode);       /* 09-05: KEY L1(卡片索引 3) */
        } else if (ki == kEcCwCaptureIndex) {
            setEcKeyKey(0, modifier, keycode);      /* 09-05: EC 顺时针 */
        } else if (ki == kEcPressCaptureIndex) {
            setEcKeyKey(1, modifier, keycode);      /* 09-05: EC 按下 */
        } else if (ki == kEcCcwCaptureIndex) {
            setEcKeyKey(2, modifier, keycode);      /* 09-05: EC 逆时针 */
        } else if (ki == kEcCwPressCaptureIndex) {
            setEcKeyKey(3, modifier, keycode);      /* 10-04: EC 按压滚动上 */
        } else if (ki == kEcCcwPressCaptureIndex) {
            setEcKeyKey(4, modifier, keycode);      /* 10-04: EC 按压滚动下 */
        } else if (ki == kL2CaptureIndex) {
            setLKeyKey(0, modifier, keycode);
        } else if (ki == kL3CaptureIndex) {
            setLKeyKey(1, modifier, keycode);
        } else if (ki >= kCKeyGestureBase && ki < kCKeyGestureBase + 9) {
            /* 09-07: C 键三手势(双击/长按) —— 编码索引反解键位与手势位 */
            const int keyIdx = (ki - kCKeyGestureBase) / 3;
            const int gesture = (ki - kCKeyGestureBase) % 3;
            setKeyAction(keyIdx, gesture, "keyboard");
            setKeyModifier(keyIdx, gesture, modifier);
            setKeyKeycode(keyIdx, gesture, keycode);
        } else if (ki >= kLKeyGestureBase && ki < kLKeyGestureBase + 9) {
            /* 09-07: L 键三手势 —— li 反解 which(0=L1 1=L2 2=L3 序 -> 2/0/1)。
             * 键盘组合键落地到 tap_/dbl_/lng_ 前缀块(独立于主键 l*_key)。 */
            const int li = (ki - kLKeyGestureBase) / 3;
            const int gesture = (ki - kLKeyGestureBase) % 3;
            const int which = (li == 0) ? 2 : (li == 1) ? 0 : 1;   /* L1/L2/L3 */
            QVariantMap m = lKeyMapFor(which);
            const QString pfx = lGesturePrefix(gesture);
            m[pfx + "action"] = "keyboard";
            m[pfx + "modifier"] = modifier & 0xFF;
            m[pfx + "keycode"] = keycode & 0xFF;
            setLKeyMap(which, m);
            setStatus(QString("%1 %2 快捷键已更改，写入后生效")
                      .arg(lKeyName(which))
                      .arg(gesture == 0 ? "单击" : gesture == 1 ? "双击" : "长按"));
        } else if (ki >= kEcPressGestureBase && ki < kEcPressGestureBase + 3) {
            /* 09-07: EC 按下三手势 —— 键盘组合键落地到 tap_/dbl_/lng_ 前缀块
             * (独立于主键 ec_press_key)。gesture: 0=单击 1=双击 2=长按 */
            const int gesture = ki - kEcPressGestureBase;
            QVariantMap m = ecKeyMapFor(1);   /* 1 = press */
            const QString pfx = ecPressGesturePrefix(gesture);
            m[pfx + "action"] = "keyboard";
            m[pfx + "modifier"] = modifier & 0xFF;
            m[pfx + "keycode"] = keycode & 0xFF;
            setEcKeyMap(1, m);
            setStatus(QStringLiteral("EC 按下 %1 快捷键已更改，写入后生效")
                      .arg(gesture == 0 ? "单击" : gesture == 1 ? "双击" : "长按"));
        } else {
            setKeyAction(ki, 0, "keyboard");
            setKeyModifier(ki, 0, modifier);
            setKeyKeycode(ki, 0, keycode);
        }
    } else if (ki == kShakeCaptureIndex) {
        setShakeKey(modifier, keycode);
    }
    emit capturingChanged();
    emit captured(ki, modifier, keycode);
}

void KeyConfigManager::startShakeCapture()
{
    qDebug() << "[Capture] startShakeCapture";
    if (m_captureIndex == kShakeCaptureIndex)
        return;              /* 已在捕获摇一摇, 不重复启动 */
    if (m_captureIndex >= 0)
        cancelCapture();     /* 理论互斥, 双保险 */
    beginCapture(kShakeCaptureIndex);
}

void KeyConfigManager::setShakeEnabled(int on)
{
    int v = on ? 1 : 0;
    if (m_shakeEnabled == v)
        return;
    m_shakeEnabled = v;
    setStatus("摇一摇已更改，写入后生效");
    emit shakeChanged();
}

void KeyConfigManager::setShakeSens(int sens)
{
    if (sens < 0) sens = 0;
    if (sens > 2) sens = 2;
    if (m_shakeSens == sens)
        return;
    m_shakeSens = sens;
    setStatus("摇一摇灵敏度已更改，写入后生效");
    emit shakeChanged();
}

void KeyConfigManager::setShakeKey(int modifier, int keycode)
{
    if (m_shakeAction == "keyboard" && m_shakeModifier == modifier && m_shakeKeycode == keycode)
        return;
    m_shakeAction = "keyboard";
    m_shakeModifier = modifier & 0xFF;
    m_shakeKeycode = keycode & 0xFF;
    setStatus("摇一摇快捷键已更改，写入后生效");
    emit shakeChanged();
}

void KeyConfigManager::clearShakeKey()
{
    if (m_shakeAction == "none")
        return;
    m_shakeAction = "none";
    m_shakeModifier = 0;
    m_shakeKeycode = 0;
    setStatus("摇一摇快捷键已清除，写入后生效");
    emit shakeChanged();
}

/* ===================== 09-05 L2/L3/L1 侧键快捷键 ===================== */
/* (defaultLKey / sanitizedLKey / defaultL1Key 定义在文件头部, 供构造器与 JSON 解析共用) */

QVariantMap KeyConfigManager::lKeyMapFor(int which) const
{
    if (which == 0) return m_l2Key;
    if (which == 1) return m_l3Key;
    return m_l1Key;   /* 2 = L1 */
}

void KeyConfigManager::setLKeyMap(int which, const QVariantMap &m)
{
    if (which == 0)      { m_l2Key = m; emit l2KeyChanged(); }
    else if (which == 1) { m_l3Key = m; emit l3KeyChanged(); }
    else                 { m_l1Key = m; emit l1KeyChanged(); }
}

QString KeyConfigManager::lKeyName(int which)
{
    return which == 0 ? QStringLiteral("KEY L2")
         : which == 1 ? QStringLiteral("KEY L3")
                      : QStringLiteral("KEY L1");
}

void KeyConfigManager::setLKeyAction(int which, const QString &action)
{
    QVariantMap m = lKeyMapFor(which);
    QString cur = m.value("action").toString();
    int curKc = m.value("keycode").toInt();

    if (action == "airmouse") {
        /* 12-21: L1/L2/L3 均允许空中鼠标开关(默认仍为 L1) */
        m["action"] = "airmouse";
        m["modifier"] = 0;
        m["keycode"] = 0;
    } else if (action == "wheel_up" || action == "wheel_down") {
        /* 09-06: 滚轮动作(与 EC 统一) —— 每次按下滚动一格 */
        m["action"] = "mouse";
        m["modifier"] = 0;
        m["keycode"] = (action == "wheel_up") ? 5 : 6;
    } else if (action == "mouse_left" || action == "mouse_right" || action == "mouse_middle") {
        m["action"] = "mouse";
        m["modifier"] = 0;
        m["keycode"] = (action == "mouse_left") ? 1 : (action == "mouse_right") ? 2 : 4;
    } else if (action == "touchpad") {
        /* 触摸板手势: 键码 1上滑 2下滑 3左滑 4右滑 5点击 */
        m["action"] = "touchpad";
        m["modifier"] = 0;
        int cur = m.value("keycode").toInt();
        m["keycode"] = (cur >= 1 && cur <= 6) ? cur : 1;
    } else if (action == "keyboard" || action == "multimedia") {
        /* 切到键盘/多媒体: 保留已有组合键(如有), 否则置空待捕获 */
        m["action"] = action;
        if (cur != "keyboard" && cur != "multimedia") {
            m["modifier"] = 0;
            m["keycode"] = 0;
        }
    } else if (action == "none") {
        m["action"] = "none";
        m["modifier"] = 0;
        m["keycode"] = 0;
    } else {
        return;
    }
    if (m == lKeyMapFor(which))
        return;
    setLKeyMap(which, m);
    setStatus(QString("%1 已更改，写入后生效").arg(lKeyName(which)));
}

void KeyConfigManager::setLKeyTouchpad(int which, int gestureCode)
{
    if (which < 0 || which > 2)
        return;
    if (gestureCode < 1 || gestureCode > 6)
        return;
    QVariantMap m = lKeyMapFor(which);
    m["action"] = "touchpad";
    m["modifier"] = 0;
    m["keycode"] = gestureCode;
    setLKeyMap(which, m);
    setStatus(QString("%1 已更改，写入后生效").arg(lKeyName(which)));
}

QVariantMap KeyConfigManager::tpProfileForCard(int card) const
{
    if (card < 0 || card >= m_tpProfiles.size())
        return defaultTpProfile();
    return m_tpProfiles.at(card).toMap();
}

void KeyConfigManager::setTpCustomTrajectory(int card, QVariantList flatPts, int intervalMs)
{
    if (card < 0 || card >= kTpProfileCount)
        return;
    while (m_tpProfiles.size() < kTpProfileCount)
        m_tpProfiles.append(defaultTpProfile());
    QVariantMap p = m_tpProfiles.at(card).toMap();
    int maxPts = qMin(40, flatPts.size() / 2);
    QVariantList clean;
    for (int i = 0; i < maxPts * 2; ++i)
        clean.append(qBound(0, flatPts.at(i).toInt(), 32767));
    if (intervalMs < 4 || intervalMs > 100) intervalMs = 10;
    p["tp_custom_pts"] = clean;
    p["tp_custom_count"] = maxPts;
    p["tp_custom_interval_ms"] = intervalMs;
    p["tp_enabled"] = 1;
    m_tpProfiles[card] = p;
    emit tpProfilesChanged();
    setStatus(QStringLiteral("已更新触摸板自定义轨迹（%1 点），写入后生效").arg(maxPts));
}

void KeyConfigManager::setTpParam(int card, const QString &key, int value)
{
    if (card < 0 || card >= kTpBaseCardCount)
        return;
    struct TpParamDef { const char *key; int lo; int hi; int def; };
    static const TpParamDef defs[] = {
        {"tp_travel_pct", 10, 80, 45},
        {"tp_start_pct", 50, 90, 75},
        {"tp_step_ms", 4, 50, 10},
        {"tp_duration_ms", 60, 1000, 200},
        {"tp_tap_ms", 20, 400, 60},
        {"tp_cooldown_ms", 0, 2000, 120},
        {"tp_hold_ms", 0, 200, 20},
    };
    const TpParamDef *d = nullptr;
    for (const auto &it : defs) {
        if (key == QLatin1String(it.key)) { d = &it; break; }
    }
    if (!d)
        return;
    while (m_tpProfiles.size() < kTpProfileCount)
        m_tpProfiles.append(defaultTpProfile());
    QVariantMap p = m_tpProfiles.at(card).toMap();
    const QString k = QString::fromLatin1(d->key);
    const int v = qBound(d->lo, value, d->hi);
    if (p.value(k).toInt() == v)
        return;
    p[k] = v;
    p["tp_enabled"] = 1;
    m_tpProfiles[card] = p;
    if (card == 6)
        syncEcSubProfileParams(m_tpProfiles);
    emit tpProfilesChanged();
}

void KeyConfigManager::resetTpDefaults(int card)
{
    if (card < 0 || card >= kTpBaseCardCount)
        return;
    while (m_tpProfiles.size() < kTpProfileCount)
        m_tpProfiles.append(defaultTpProfile());
    QVariantMap p = m_tpProfiles.at(card).toMap();
    p["tp_enabled"] = 1;
    p["tp_travel_pct"] = 45;
    p["tp_start_pct"] = 75;
    p["tp_step_ms"] = 10;
    p["tp_duration_ms"] = 200;
    p["tp_tap_ms"] = 60;
    p["tp_cooldown_ms"] = 120;
    p["tp_hold_ms"] = 20;
    m_tpProfiles[card] = p;
    if (card == 6)
        syncEcSubProfileParams(m_tpProfiles);
    emit tpProfilesChanged();
    setStatus(QStringLiteral("本卡片触摸板参数已恢复默认值"));
}

void KeyConfigManager::clearTpCustomTrajectory(int card)
{
    setTpCustomTrajectory(card, QVariantList(), 10);
}

void KeyConfigManager::setLKeyKey(int which, int modifier, int keycode)
{
    QVariantMap m = lKeyMapFor(which);
    m["action"] = "keyboard";
    m["modifier"] = modifier & 0xFF;
    m["keycode"] = keycode & 0xFF;
    setLKeyMap(which, m);
    setStatus(QString("%1 快捷键已更改，写入后生效").arg(lKeyName(which)));
}

/* ---- 09-05: EC 编码器三手势 ---- */

/* gesture: 0=cw 1=press 2=ccw(+ 10-04: 3=cw_press 按压滚动上, 4=ccw_press 按压滚动下) */
QVariantMap KeyConfigManager::ecKeyMapFor(int gesture) const
{
    if (gesture == 0) return m_ecCwKey;
    if (gesture == 1) return m_ecPressKey;
    if (gesture == 3) return m_ecCwPressKey;
    if (gesture == 4) return m_ecCcwPressKey;
    return m_ecCcwKey;   /* 2 = ccw */
}

void KeyConfigManager::setEcKeyMap(int gesture, const QVariantMap &m)
{
    if (gesture == 0) m_ecCwKey = m;
    else if (gesture == 1) m_ecPressKey = m;
    else if (gesture == 3) m_ecCwPressKey = m;
    else if (gesture == 4) m_ecCcwPressKey = m;
    else m_ecCcwKey = m;
    emit ecKeysChanged();
}

QString KeyConfigManager::ecKeyName(int gesture)
{
    if (gesture == 0) return QStringLiteral("编码器 旋转上");
    if (gesture == 1) return QStringLiteral("编码器 按下");
    if (gesture == 3) return QStringLiteral("编码器 按压滚动上");
    if (gesture == 4) return QStringLiteral("编码器 按压滚动下");
    return QStringLiteral("编码器 旋转下");
}

void KeyConfigManager::setEcKeyAction(int gesture, const QString &action)
{
    QVariantMap m = ecKeyMapFor(gesture);

    if (action == "airmouse") {
        /* 09-06: 激活空中鼠标(行为同 L1: 遵循 air_mouse_mode/speed) */
        m["action"] = "airmouse";
        m["modifier"] = 0;
        m["keycode"] = 0;
    } else if (action == "wheel_up" || action == "wheel_down") {
        /* 09-06: 按下手势也允许滚轮动作(每次按下滚一格) */
        m["action"] = "mouse";
        m["modifier"] = 0;
        m["keycode"] = (action == "wheel_up") ? 5 : 6;
    } else if (action == "mouse_left" || action == "mouse_right" || action == "mouse_middle") {
        m["action"] = "mouse";
        m["modifier"] = 0;
        m["keycode"] = (action == "mouse_left") ? 1 : (action == "mouse_right") ? 2 : 4;
    } else if (action == "keyboard" || action == "multimedia") {
        /* 切到键盘/多媒体: 保留已有组合键(如有), 否则置空待捕获 */
        QString prev = m.value("action").toString();
        m["action"] = action;
        if (prev != "keyboard" && prev != "multimedia") {
            m["modifier"] = 0;
            m["keycode"] = 0;
        }
    } else if (action == "touchpad") {
        m["action"] = "touchpad";
        m["modifier"] = 0;
        int cur = m.value("keycode").toInt();
        m["keycode"] = (cur >= 1 && cur <= 6) ? cur : 1;
    } else if (action == "none") {
        m["action"] = "none";
        m["modifier"] = 0;
        m["keycode"] = 0;
    } else {
        return;
    }
    if (m == ecKeyMapFor(gesture))
        return;
    setEcKeyMap(gesture, m);
    setStatus(QString("%1 已更改，写入后生效").arg(ecKeyName(gesture)));
}

void KeyConfigManager::setEcKeyKey(int gesture, int modifier, int keycode)
{
    QVariantMap m = ecKeyMapFor(gesture);
    m["action"] = "keyboard";
    m["modifier"] = modifier & 0xFF;
    m["keycode"] = keycode & 0xFF;
    setEcKeyMap(gesture, m);
    setStatus(QString("%1 快捷键已更改，写入后生效").arg(ecKeyName(gesture)));
}

void KeyConfigManager::setEcKeyMultimedia(int gesture, int keycode)
{
    QVariantMap m = ecKeyMapFor(gesture);
    m["action"] = "multimedia";
    m["modifier"] = 0;
    m["keycode"] = keycode & 0xFF;
    setEcKeyMap(gesture, m);
    setStatus(QString("%1 多媒体键已更改，写入后生效").arg(ecKeyName(gesture)));
}

void KeyConfigManager::setEcKeyTouchpad(int gesture, int tpGesture)
{
    if (tpGesture < 1 || tpGesture > 6)
        return;
    QVariantMap m = ecKeyMapFor(gesture);
    m["action"] = "touchpad";
    m["modifier"] = 0;
    m["keycode"] = tpGesture;
    setEcKeyMap(gesture, m);
    setStatus(QString("%1 已更改，写入后生效").arg(ecKeyName(gesture)));
}

void KeyConfigManager::setLKeyMultimedia(int which, int keycode)
{
    QVariantMap m = lKeyMapFor(which);
    m["action"] = "multimedia";
    m["modifier"] = 0;
    m["keycode"] = keycode & 0xFF;
    setLKeyMap(which, m);
    setStatus(QString("%1 已更改，写入后生效").arg(lKeyName(which)));
}

/* ===================== 09-07: L1/L2/L3 模式 + 三手势 ===================== */

/* 手势存储前缀(与固件 l*_tap/dbl/lng_key 块一致): 0=单击 tap_ 1=双击 dbl_ 2=长按 lng_ */
QString KeyConfigManager::lGesturePrefix(int gesture)
{
    switch (gesture) {
    case 1:  return QStringLiteral("dbl_");
    case 2:  return QStringLiteral("lng_");
    default: return QStringLiteral("tap_");
    }
}

/* which(0=L2 1=L3 2=L1) -> li(0=L1 1=L2 2=L3), 捕获索引 = base + li*3 + gesture */
int KeyConfigManager::lGestureOrdinalFromWhich(int which)
{
    switch (which) {
    case 2:  return 0;   /* L1 第一序 */
    case 0:  return 1;   /* L2 第二序 */
    default: return 2;   /* L3 第三序 */
    }
}

void KeyConfigManager::setLKeyMode(int which, int mode)
{
    if (which < 0 || which > 2)
        return;
    const int v = (mode == 1) ? 1 : 0;
    QVariantMap m = lKeyMapFor(which);
    /* QVariant::toInt 无默认值形参(那是 QJsonValue::toInt 才有的), 缺字段按 -1 处理
     * (=与 0/1 均不等 → 照常落盘, 语义与 C 键 setKeyMode 的 toInt(-1) 一致)。 */
    const int cur = m.contains(QStringLiteral("l_mode"))
            ? m.value(QStringLiteral("l_mode")).toInt() : -1;
    if (cur == v)
        return;   /* 值与现值一致, 不重复落盘 */
    m["l_mode"] = v;
    setLKeyMap(which, m);
    /* 语义同 C 键: 切换不清空手势内容 —— 常规模式手势存而不用, 切回原样恢复 */
    setStatus(QString("%1 已设为%2模式，写入后生效")
              .arg(lKeyName(which)).arg(v == 0 ? "常规(直通)" : "手势"));
}

void KeyConfigManager::setLKeyGestureAction(int which, int gesture, const QString &action)
{
    if (which < 0 || which > 2 || gesture < 0 || gesture > 2)
        return;
    QVariantMap m = lKeyMapFor(which);
    const QString pfx = lGesturePrefix(gesture);
    QString act = action;
    /* 12-21: 固件 key_config_lgesture_valid 统一允许 L1/L2/L3 手势配 AIRMOUSE */
    if (act != "none" && act != "keyboard" && act != "mouse" &&
        act != "multimedia" && act != "airmouse" && act != "touchpad")
        return;   /* 未知动作值忽略 */
    m[pfx + "action"] = act;
    if (act == "mouse") {
        m[pfx + "modifier"] = 0;
        /* 已处鼠标族则保留现键码(1..6), 否则默认左键; 细分由 setLKeyGestureKeycode 覆盖 */
        int cur = m.value(pfx + "keycode").toInt();
        m[pfx + "keycode"] = (cur >= 1 && cur <= 6) ? cur : 1;
    } else if (act == "keyboard") {
        m[pfx + "modifier"] = 0;
        m[pfx + "keycode"] = 0;   /* 待捕获后置组合键 */
    } else if (act == "multimedia") {
        m[pfx + "modifier"] = 0;
        m[pfx + "keycode"] = 0xE9;   /* 默认音量+, 细分下拉可改 */
    } else if (act == "touchpad") {
        m[pfx + "modifier"] = 0;
        int cur = m.value(pfx + "keycode").toInt();
        m[pfx + "keycode"] = (cur >= 1 && cur <= 6) ? cur : 1;
    } else {
        m[pfx + "modifier"] = 0;
        m[pfx + "keycode"] = 0;      /* none / airmouse */
    }
    setLKeyMap(which, m);
}

void KeyConfigManager::setLKeyGestureKeycode(int which, int gesture, int keycode)
{
    if (which < 0 || which > 2 || gesture < 0 || gesture > 2)
        return;
    QVariantMap m = lKeyMapFor(which);
    m[lGesturePrefix(gesture) + "keycode"] = keycode & 0xFF;
    setLKeyMap(which, m);
}

/* ===================== 09-07: EC 按下 模式 + 三手势 ===================== */

/* 手势存储前缀(与固件 ec_press_tap/dbl/lng_key 块一致): 0=单击 tap_ 1=双击 dbl_ 2=长按 lng_ */
QString KeyConfigManager::ecPressGesturePrefix(int gesture)
{
    switch (gesture) {
    case 1:  return QStringLiteral("dbl_");
    case 2:  return QStringLiteral("lng_");
    default: return QStringLiteral("tap_");
    }
}

/* EC 按下显式模式(0=常规/直通 1=手势)。模式字节 ec_mode 存于 ec_press_key map,
 * 随配置落盘 —— 固件按此判定, 不再由双击/长按是否设置派生。
 * 切换不清空手势内容(常规模式手势存而不用, 切回原样恢复, 与 C/L 键同语义)。 */
void KeyConfigManager::setEcPressKeyMode(int mode)
{
    const int v = (mode == 1) ? 1 : 0;
    QVariantMap m = ecKeyMapFor(1);   /* 1 = press */
    const int cur = m.contains(QStringLiteral("ec_mode"))
            ? m.value(QStringLiteral("ec_mode")).toInt() : -1;
    if (cur == v)
        return;   /* 值与现值一致, 不重复落盘 */
    m["ec_mode"] = v;
    setEcKeyMap(1, m);
    setStatus(QStringLiteral("EC 按下已设为%1模式，写入后生效")
              .arg(v == 0 ? "常规(直通)" : "手势"));
}

/* EC 按下手势动作(gesture 0=单击 1=双击 2=长按)。合法动作(与固件
 * key_config_ecpressgesture_valid = eckey_valid 一致): none/keyboard/mouse/
 * multimedia/airmouse —— EC 常规键本就允许空中鼠标, 手势每触发切换一次。
 * mouse 默认左键(键码 1), 细分由 setEcPressGestureKeycode 覆盖。 */
void KeyConfigManager::setEcPressGestureAction(int gesture, const QString &action)
{
    if (gesture < 0 || gesture > 2)
        return;
    QVariantMap m = ecKeyMapFor(1);
    const QString pfx = ecPressGesturePrefix(gesture);
    QString act = action;
    if (act != "none" && act != "keyboard" && act != "mouse" &&
        act != "multimedia" && act != "airmouse" && act != "touchpad")
        return;   /* 未知动作值忽略 */
    m[pfx + "action"] = act;
    if (act == "mouse") {
        m[pfx + "modifier"] = 0;
        int cur = m.value(pfx + "keycode").toInt();
        m[pfx + "keycode"] = (cur >= 1 && cur <= 6) ? cur : 1;
    } else if (act == "keyboard") {
        m[pfx + "modifier"] = 0;
        m[pfx + "keycode"] = 0;   /* 待捕获后置组合键 */
    } else if (act == "multimedia") {
        m[pfx + "modifier"] = 0;
        m[pfx + "keycode"] = 0xE9;   /* 默认音量+, 细分下拉可改 */
    } else if (act == "touchpad") {
        m[pfx + "modifier"] = 0;
        int cur = m.value(pfx + "keycode").toInt();
        m[pfx + "keycode"] = (cur >= 1 && cur <= 6) ? cur : 1;
    } else {
        m[pfx + "modifier"] = 0;
        m[pfx + "keycode"] = 0;      /* none / airmouse */
    }
    setEcKeyMap(1, m);
}

void KeyConfigManager::setEcPressGestureKeycode(int gesture, int keycode)
{
    if (gesture < 0 || gesture > 2)
        return;
    QVariantMap m = ecKeyMapFor(1);
    m[ecPressGesturePrefix(gesture) + "keycode"] = keycode & 0xFF;
    setEcKeyMap(1, m);
}

void KeyConfigManager::setEcPressGestureMultimedia(int gesture, int keycode)
{
    if (gesture < 0 || gesture > 2)
        return;
    QVariantMap m = ecKeyMapFor(1);
    const QString pfx = ecPressGesturePrefix(gesture);
    m[pfx + "action"] = QStringLiteral("multimedia");
    m[pfx + "modifier"] = 0;
    m[pfx + "keycode"] = keycode & 0xFF;
    setEcKeyMap(1, m);
}

/* EC 按下三手势捕获(gesture 0=单击 1=双击 2=长按)。
 * 捕获索引 = kEcPressGestureBase + gesture。 */
void KeyConfigManager::startEcPressGestureCapture(int gesture)
{
    if (gesture < 0 || gesture > 2)
        return;
    const int target = kEcPressGestureBase + gesture;
    qDebug() << "[Capture] startEcPressGestureCapture gesture=" << gesture << "target=" << target;
    beginCapture(target);
}

