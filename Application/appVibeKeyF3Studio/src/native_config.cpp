#include "native_config.h"
#include "native_config_core.h"
#include "native_serial.h"
#include "native_worker_io.h"

#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QSerialPort>
#include <QString>

using namespace native_io;

namespace native_cfg {

/* ---- 协议常量（与 config_worker.py 保持一致） ---- */
const quint32 CONF_MAGIC = 0x434F4E46u;
const quint32 KEYC_MAGIC = 0x4B455943u;

const int ACT_NONE = 0;
const int ACT_KEYBOARD = 1;
const int ACT_MOUSE = 2;
const int ACT_MULTIMEDIA = 3;
const int ACT_AIRMOUSE = 4;
const int ACT_TOUCHPAD = 5;   /* 触摸板手势: keycode 1上滑 2下滑 3左滑 4右滑 5点击 6自定义轨迹 */

const int CFG_READ_LEN_NEW = 348;   /* 12-20: +tp 参数 12B +hid_mode 1B +3B 对齐, sizeof 332->348 */
const int CFG_READ_LEN_1031 = 324;
const int CFG_READ_LEN_OLD = 40;

QString actionName(int id)
{
    switch (id) {
    case 0: return QStringLiteral("none");
    case 1: return QStringLiteral("keyboard");
    case 2: return QStringLiteral("mouse");
    case 3: return QStringLiteral("multimedia");
    case 4: return QStringLiteral("airmouse");
    case 5: return QStringLiteral("touchpad");
    default: return QString();
    }
}

/* KEY_ACTION_IDS.get(str, def) */
int actionIdOr(const QJsonValue &v, int def)
{
    if (!v.isString())
        return def;
    const QString s = v.toString();
    if (s == QLatin1String("none")) return 0;
    if (s == QLatin1String("keyboard")) return 1;
    if (s == QLatin1String("mouse")) return 2;
    if (s == QLatin1String("multimedia")) return 3;
    if (s == QLatin1String("airmouse")) return 4;
    if (s == QLatin1String("touchpad")) return 5;
    return def;
}

/* 手势/侧键字段：k.get(field + "_action", "none") 后查表，默认 -1。
 * 字段缺失 -> "none" -> 0；字段存在但非法 -> -1。 */
int actionForField(const QJsonObject &k, const QString &field)
{
    if (!k.contains(field))
        return ACT_NONE;
    return actionIdOr(k.value(field), -1);
}

/* 模拟 Python int(v)：数字截断、布尔 0/1、数字字符串解析；其余失败。 */
bool tryInt(const QJsonValue &v, qint64 *out)
{
    if (v.isDouble()) {
        *out = qint64(v.toDouble());
        return true;
    }
    if (v.isBool()) {
        *out = v.toBool() ? 1 : 0;
        return true;
    }
    if (v.isString()) {
        bool ok = false;
        const qint64 x = v.toString().trimmed().toLongLong(&ok);
        if (ok) {
            *out = x;
            return true;
        }
    }
    return false;
}

int intOr(const QJsonValue &v, int def)
{
    qint64 x = 0;
    return tryInt(v, &x) ? int(x) : def;
}

bool inSet(int v, std::initializer_list<int> s)
{
    for (int x : s) {
        if (x == v)
            return true;
    }
    return false;
}

quint8 byteAt(const QByteArray &b, int off)
{
    return static_cast<quint8>(b.at(off));
}

quint16 le16At(const QByteArray &b, int off)
{
    return quint16(byteAt(b, off)) | (quint16(byteAt(b, off + 1)) << 8);
}

quint32 le32At(const QByteArray &b, int off)
{
    return quint32(byteAt(b, off))
         | (quint32(byteAt(b, off + 1)) << 8)
         | (quint32(byteAt(b, off + 2)) << 16)
         | (quint32(byteAt(b, off + 3)) << 24);
}

void putLe16(QByteArray &b, quint16 v)
{
    b.append(char(v & 0xFF));
    b.append(char((v >> 8) & 0xFF));
}

void putLe32(QByteArray &b, quint32 v)
{
    b.append(char(v & 0xFF));
    b.append(char((v >> 8) & 0xFF));
    b.append(char((v >> 16) & 0xFF));
    b.append(char((v >> 24) & 0xFF));
}

void appendByte(QByteArray &b, int v)
{
    b.append(char(v & 0xFF));
}

void append9(QByteArray &b, int action, int modifier, int keycode)
{
    appendByte(b, action);
    appendByte(b, modifier);
    appendByte(b, keycode);
    appendByte(b, 0);
    appendByte(b, 0);
    appendByte(b, 0);
    appendByte(b, 0);
    appendByte(b, 0);
    appendByte(b, 0);
}

void appendFF9(QByteArray &b)
{
    for (int i = 0; i < 9; ++i)
        b.append(char(0xFF));
}

QJsonObject makeKeyTriple(const QString &action, int modifier, int keycode)
{
    QJsonObject o;
    o[QStringLiteral("action")] = action;
    o[QStringLiteral("modifier")] = modifier;
    o[QStringLiteral("keycode")] = keycode;
    return o;
}

/* ===================== build_write_payload ===================== */

bool buildWritePayload(const QJsonObject &config, QByteArray &payload, QString *err)
{
    payload.clear();
    const bool hasKeys = config.contains(QStringLiteral("keys"));
    const QJsonArray keys = hasKeys ? config.value(QStringLiteral("keys")).toArray() : QJsonArray();
    if (!hasKeys || !config.value(QStringLiteral("keys")).isArray() || keys.size() != 3) {
        *err = QStringLiteral("Config must have exactly 3 keys");
        return false;
    }

    int mode = 0;
    bool hasTouchpad = false;
    {
        const QString s = config.value(QStringLiteral("air_mouse_mode")).toString(QStringLiteral("toggle"));
        if (s == QLatin1String("hold")) mode = 1;
        else if (s == QLatin1String("tap_hold")) mode = 2;
        else if (s == QLatin1String("toggle")) mode = 0;
        else mode = 0;   // 未知 -> 默认 toggle(0)
    }
    int speed = 1;
    {
        const QString s = config.value(QStringLiteral("air_mouse_speed")).toString(QStringLiteral("medium"));
        if (s == QLatin1String("slow")) speed = 0;
        else if (s == QLatin1String("fast")) speed = 2;
        else if (s == QLatin1String("medium")) speed = 1;
        else speed = 1;
    }
    appendByte(payload, mode);
    appendByte(payload, speed);

    /* keys[3] 每键 9B：action, modifier, keycode, 0, rgb_en, r, g, b, bri */
    for (int i = 0; i < 3; ++i) {
        const QJsonObject k = keys.at(i).toObject();
        const int actionId = actionIdOr(k.value(QStringLiteral("action")), 0);   // 默认 none
        if (actionId == ACT_TOUCHPAD) hasTouchpad = true;
        const int modifier = intOr(k.value(QStringLiteral("modifier")), 0);
        const int keycode = intOr(k.value(QStringLiteral("keycode")), 0);
        const int rgbEn = intOr(k.value(QStringLiteral("rgb_enabled")), 1);
        const int color = intOr(k.value(QStringLiteral("rgb_color")), 0xFFFFFF);
        const int r = (color >> 16) & 0xFF;
        const int g = (color >> 8) & 0xFF;
        const int b = color & 0xFF;
        const int bri = intOr(k.value(QStringLiteral("rgb_brightness")), 100);
        appendByte(payload, actionId);
        appendByte(payload, modifier);
        appendByte(payload, keycode);
        appendByte(payload, 0);
        appendByte(payload, rgbEn);
        appendByte(payload, r);
        appendByte(payload, g);
        appendByte(payload, b);
        appendByte(payload, bri);
    }

    /* sleep_min (LE16) */
    {
        qint64 v = 45;
        const QJsonValue sv = config.value(QStringLiteral("sleep_min"));
        if (!config.contains(QStringLiteral("sleep_min")) || !tryInt(sv, &v))
            v = intOr(sv, 45);
        if (v <= 0) v = 0;
        else if (v < 45) v = 45;
        putLe16(payload, quint16(v & 0xFFFF));
    }

    /* air_mouse_dir */
    {
        int d = 0xFF;
        qint64 x = 0;
        if (config.contains(QStringLiteral("air_mouse_dir"))
            && tryInt(config.value(QStringLiteral("air_mouse_dir")), &x)) {
            d = int(x);
            if (d < 0 || d > 3) d = 0xFF;
        }
        appendByte(payload, d);
    }

    /* shake_enabled */
    {
        int en = 0xFF;
        qint64 x = 0;
        if (config.contains(QStringLiteral("shake_enabled"))
            && tryInt(config.value(QStringLiteral("shake_enabled")), &x)
            && (x == 0 || x == 1))
            en = int(x);
        appendByte(payload, en);
    }
    /* shake_sens */
    {
        int sens = 0xFF;
        qint64 x = 0;
        if (config.contains(QStringLiteral("shake_sens"))
            && tryInt(config.value(QStringLiteral("shake_sens")), &x)
            && inSet(int(x), {0, 1, 2}))
            sens = int(x);
        appendByte(payload, sens);
    }
    /* shake_key: 只认 none/keyboard/multimedia */
    {
        const QJsonValue skv = config.value(QStringLiteral("shake_key"));
        const bool isObj = skv.isObject();
        const QJsonObject sk = skv.toObject();
        const int skAction = isObj ? actionIdOr(sk.value(QStringLiteral("action")), 0) : -1;
        if (inSet(skAction, {ACT_NONE, ACT_KEYBOARD, ACT_MULTIMEDIA})) {
            const int skMod = intOr(sk.value(QStringLiteral("modifier")), 0) & 0xFF;
            const int skKc = intOr(sk.value(QStringLiteral("keycode")), 0) & 0xFF;
            append9(payload, skAction, skMod, skKc);
        } else {
            appendFF9(payload);
        }
    }

    /* L2/L3/L1 侧键：12-21 起三者均允许 airmouse；mouse 键码合法集 LKEY_MOUSE_KEYCODES */
    const QStringList lNames = {QStringLiteral("l2_key"), QStringLiteral("l3_key"), QStringLiteral("l1_key")};
    for (const QString &name : lNames) {
        const QJsonValue lkv = config.value(name);
        const bool isObj = lkv.isObject();
        const QJsonObject lk = lkv.toObject();
        /* 注意：Python 侧 lk.get("action","none")——键存在但缺 action 字段时按 none(0) 处理 */
        const int lkAction = isObj ? actionForField(lk, QStringLiteral("action")) : -1;
        bool valid = false;
        int mod = 0, kc = 0;
        if (lkAction == ACT_AIRMOUSE) {
            valid = true;
        } else if (lkAction == ACT_TOUCHPAD) {
            kc = intOr(lk.value(QStringLiteral("keycode")), 0);
            valid = inSet(kc, {1, 2, 3, 4, 5, 6});
            if (valid) hasTouchpad = true;
        } else if (lkAction == ACT_MOUSE) {
            kc = intOr(lk.value(QStringLiteral("keycode")), 0);
            valid = inSet(kc, {1, 2, 4, 5, 6});
        } else if (lkAction == ACT_KEYBOARD || lkAction == ACT_MULTIMEDIA) {
            mod = intOr(lk.value(QStringLiteral("modifier")), 0) & 0xFF;
            kc = intOr(lk.value(QStringLiteral("keycode")), 0) & 0xFF;
            valid = true;
        } else if (lkAction == ACT_NONE) {
            valid = true;
        }
        if (valid) append9(payload, lkAction, mod, kc);
        else appendFF9(payload);
    }

    /* EC 三手势：cw / press / ccw（python 侧三者的合法鼠标键码集均为 1/2/4/5/6） */
    for (const QString &name : {QStringLiteral("ec_cw_key"), QStringLiteral("ec_press_key"),
                                QStringLiteral("ec_ccw_key")}) {
        const QJsonValue lkv = config.value(name);
        const bool isObj = lkv.isObject();
        const QJsonObject lk = lkv.toObject();
        const int lkAction = isObj ? actionForField(lk, QStringLiteral("action")) : -1;
        bool valid = false;
        int mod = 0, kc = 0;
        if (lkAction == ACT_AIRMOUSE) {
            valid = true;
        } else if (lkAction == ACT_TOUCHPAD) {
            kc = intOr(lk.value(QStringLiteral("keycode")), 0);
            valid = inSet(kc, {1, 2, 3, 4, 5, 6});
            if (valid) hasTouchpad = true;
        } else if (lkAction == ACT_MOUSE) {
            kc = intOr(lk.value(QStringLiteral("keycode")), 0);
            valid = inSet(kc, {1, 2, 4, 5, 6});
        } else if (lkAction == ACT_KEYBOARD || lkAction == ACT_MULTIMEDIA) {
            mod = intOr(lk.value(QStringLiteral("modifier")), 0) & 0xFF;
            kc = intOr(lk.value(QStringLiteral("keycode")), 0) & 0xFF;
            valid = true;
        } else if (lkAction == ACT_NONE) {
            valid = true;
        }
        if (valid) append9(payload, lkAction, mod, kc);
        else appendFF9(payload);
    }

    /* C 键三手势（双击 dbl / 长按 lng），每键两块 */
    for (int ki = 0; ki < 3; ++ki) {
        for (const QString &gname : {QStringLiteral("dbl"), QStringLiteral("lng")}) {
            const QJsonObject k = keys.at(ki).toObject();
            const int lkAction = actionForField(k, gname + QStringLiteral("_action"));
            bool valid = false;
            int mod = 0, kc = 0;
            if (lkAction == ACT_AIRMOUSE) {
                valid = true;   /* 12-21: C 键手势允许空中鼠标 */
            } else if (lkAction == ACT_TOUCHPAD) {
                kc = intOr(k.value(gname + QStringLiteral("_keycode")), 0);
                valid = inSet(kc, {1, 2, 3, 4, 5, 6});
                if (valid) hasTouchpad = true;
            } else if (lkAction == ACT_MOUSE) {
                kc = intOr(k.value(gname + QStringLiteral("_keycode")), 0);
                valid = inSet(kc, {1, 2, 4, 5, 6});
            } else if (lkAction == ACT_KEYBOARD || lkAction == ACT_MULTIMEDIA) {
                mod = intOr(k.value(gname + QStringLiteral("_modifier")), 0) & 0xFF;
                kc = intOr(k.value(gname + QStringLiteral("_keycode")), 0) & 0xFF;
                valid = true;
            } else if (lkAction == ACT_NONE) {
                valid = true;
            }
            if (valid) append9(payload, lkAction, mod, kc);
            else appendFF9(payload);
        }
    }

    /* C 键显式模式（reserved_tail 占位 2B + 3 字节模式） */
    payload.append(char(0xFF));
    payload.append(char(0xFF));
    for (int ki = 0; ki < 3; ++ki) {
        const QJsonObject k = keys.at(ki).toObject();
        int m = 0xFF;
        qint64 x = 0;
        if (k.contains(QStringLiteral("c_mode")) && tryInt(k.value(QStringLiteral("c_mode")), &x)
            && (x == 0 || x == 1))
            m = int(x);
        appendByte(payload, m);
    }

    /* C 键手势"单击"独立块（reserved_mode_pad 占位 1B + 3 块） */
    payload.append(char(0xFF));
    for (int ki = 0; ki < 3; ++ki) {
        const QJsonObject k = keys.at(ki).toObject();
        const int lkAction = actionForField(k, QStringLiteral("tap_action"));
        bool valid = false;
        int mod = 0, kc = 0;
        if (lkAction == ACT_AIRMOUSE) {
            valid = true;   /* 12-21: C 键手势单击允许空中鼠标 */
        } else if (lkAction == ACT_TOUCHPAD) {
            kc = intOr(k.value(QStringLiteral("tap_keycode")), 0);
            valid = inSet(kc, {1, 2, 3, 4, 5, 6});
            if (valid) hasTouchpad = true;
        } else if (lkAction == ACT_MOUSE) {
            kc = intOr(k.value(QStringLiteral("tap_keycode")), 0);
            valid = inSet(kc, {1, 2, 4, 5, 6});
        } else if (lkAction == ACT_KEYBOARD || lkAction == ACT_MULTIMEDIA) {
            mod = intOr(k.value(QStringLiteral("tap_modifier")), 0) & 0xFF;
            kc = intOr(k.value(QStringLiteral("tap_keycode")), 0) & 0xFF;
            valid = true;
        } else if (lkAction == ACT_NONE) {
            valid = true;
        }
        if (valid) append9(payload, lkAction, mod, kc);
        else appendFF9(payload);
    }

    /* L 键显式模式（reserved_tap_pad 占位 1B + l1/l2/l3_mode） */
    payload.append(char(0xFF));
    for (const QString &name : {QStringLiteral("l1_key"), QStringLiteral("l2_key"), QStringLiteral("l3_key")}) {
        const QJsonValue lkv = config.value(name);
        int m = 0xFF;
        if (lkv.isObject()) {
            const QJsonObject lk = lkv.toObject();
            qint64 x = 0;
            if (lk.contains(QStringLiteral("l_mode")) && tryInt(lk.value(QStringLiteral("l_mode")), &x)
                && (x == 0 || x == 1))
                m = int(x);
        }
        appendByte(payload, m);
    }

    /* L 键三手势（dbl / lng），按 l1,l2,l3 顺序，各 6 块 */
    for (int li = 0; li < 3; ++li) {
        const QString name = (li == 0) ? QStringLiteral("l1_key")
                            : (li == 1) ? QStringLiteral("l2_key") : QStringLiteral("l3_key");
        const QJsonValue lkv = config.value(name);
        const QJsonObject lk = lkv.toObject();
        const bool allowAm = true;   /* 12-21: L1/L2/L3 手势均允许空中鼠标 */
        for (const QString &gname : {QStringLiteral("dbl"), QStringLiteral("lng")}) {
            const int lkAction = actionForField(lk, gname + QStringLiteral("_action"));
            bool valid = false;
            int mod = 0, kc = 0;
            if (lkAction == ACT_AIRMOUSE) {
                valid = allowAm;
            } else if (lkAction == ACT_TOUCHPAD) {
                kc = intOr(lk.value(gname + QStringLiteral("_keycode")), 0);
                valid = inSet(kc, {1, 2, 3, 4, 5, 6});
                if (valid) hasTouchpad = true;
            } else if (lkAction == ACT_MOUSE) {
                kc = intOr(lk.value(gname + QStringLiteral("_keycode")), 0);
                valid = inSet(kc, {1, 2, 3, 4, 5, 6});
            } else if (lkAction == ACT_KEYBOARD || lkAction == ACT_MULTIMEDIA) {
                mod = intOr(lk.value(gname + QStringLiteral("_modifier")), 0) & 0xFF;
                kc = intOr(lk.value(gname + QStringLiteral("_keycode")), 0) & 0xFF;
                valid = true;
            } else if (lkAction == ACT_NONE) {
                valid = true;
            }
            if (valid) append9(payload, lkAction, mod, kc);
            else appendFF9(payload);
        }
    }

    /* L 键三手势"单击"，按 l1,l2,l3 顺序 */
    for (int li = 0; li < 3; ++li) {
        const QString name = (li == 0) ? QStringLiteral("l1_key")
                            : (li == 1) ? QStringLiteral("l2_key") : QStringLiteral("l3_key");
        const QJsonValue lkv = config.value(name);
        const QJsonObject lk = lkv.toObject();
        const bool allowAm = true;   /* 12-21: L1/L2/L3 手势单击均允许空中鼠标 */
        const int lkAction = actionForField(lk, QStringLiteral("tap_action"));
        bool valid = false;
        int mod = 0, kc = 0;
        if (lkAction == ACT_AIRMOUSE) {
            valid = allowAm;
        } else if (lkAction == ACT_TOUCHPAD) {
            kc = intOr(lk.value(QStringLiteral("tap_keycode")), 0);
            valid = inSet(kc, {1, 2, 3, 4, 5, 6});
            if (valid) hasTouchpad = true;
        } else if (lkAction == ACT_MOUSE) {
            kc = intOr(lk.value(QStringLiteral("tap_keycode")), 0);
            valid = inSet(kc, {1, 2, 3, 4, 5, 6});
        } else if (lkAction == ACT_KEYBOARD || lkAction == ACT_MULTIMEDIA) {
            mod = intOr(lk.value(QStringLiteral("tap_modifier")), 0) & 0xFF;
            kc = intOr(lk.value(QStringLiteral("tap_keycode")), 0) & 0xFF;
            valid = true;
        } else if (lkAction == ACT_NONE) {
            valid = true;
        }
        if (valid) append9(payload, lkAction, mod, kc);
        else appendFF9(payload);
    }

    /* EC 按下显式模式 + 三手势（tap/dbl/lng） */
    {
        const QJsonValue epv = config.value(QStringLiteral("ec_press_key"));
        int m = 0xFF;
        if (epv.isObject()) {
            const QJsonObject ep = epv.toObject();
            qint64 x = 0;
            if (ep.contains(QStringLiteral("ec_mode")) && tryInt(ep.value(QStringLiteral("ec_mode")), &x)
                && (x == 0 || x == 1))
                m = int(x);
        }
        appendByte(payload, m);
    }
    {
        const QJsonObject ep = config.value(QStringLiteral("ec_press_key")).toObject();
        for (const QString &gname : {QStringLiteral("dbl"), QStringLiteral("lng"), QStringLiteral("tap")}) {
            const int lkAction = actionForField(ep, gname + QStringLiteral("_action"));
            bool valid = false;
            int mod = 0, kc = 0;
            if (lkAction == ACT_AIRMOUSE) {
                valid = true;
            } else if (lkAction == ACT_TOUCHPAD) {
                kc = intOr(ep.value(gname + QStringLiteral("_keycode")), 0);
                valid = inSet(kc, {1, 2, 3, 4, 5, 6});
                if (valid) hasTouchpad = true;
            } else if (lkAction == ACT_MOUSE) {
                kc = intOr(ep.value(gname + QStringLiteral("_keycode")), 0);
                valid = inSet(kc, {1, 2, 4, 5, 6});
            } else if (lkAction == ACT_KEYBOARD || lkAction == ACT_MULTIMEDIA) {
                mod = intOr(ep.value(gname + QStringLiteral("_modifier")), 0) & 0xFF;
                kc = intOr(ep.value(gname + QStringLiteral("_keycode")), 0) & 0xFF;
                valid = true;
            } else if (lkAction == ACT_NONE) {
                valid = true;
            }
            if (valid) append9(payload, lkAction, mod, kc);
            else appendFF9(payload);
        }
    }

    /* EC 按压滚动上/下（字段缺失 -> 9x0xFF 保持现值） */
    for (const QString &pname : {QStringLiteral("ec_cw_press_key"), QStringLiteral("ec_ccw_press_key")}) {
        const QJsonValue rawv = config.value(pname);
        if (!rawv.isObject() || !rawv.toObject().contains(QStringLiteral("action"))) {
            appendFF9(payload);
            continue;
        }
        const QJsonObject raw = rawv.toObject();
        const int pkAction = actionIdOr(raw.value(QStringLiteral("action")), -1);
        bool valid = false;
        int mod = 0, kc = 0;
        if (pkAction == ACT_AIRMOUSE) {
            valid = true;
        } else if (pkAction == ACT_TOUCHPAD) {
            kc = intOr(raw.value(QStringLiteral("keycode")), 0);
            valid = inSet(kc, {1, 2, 3, 4, 5, 6});
            if (valid) hasTouchpad = true;
        } else if (pkAction == ACT_MOUSE) {
            kc = intOr(raw.value(QStringLiteral("keycode")), 0);
            valid = inSet(kc, {1, 2, 4, 5, 6});
        } else if (pkAction == ACT_KEYBOARD || pkAction == ACT_MULTIMEDIA) {
            mod = intOr(raw.value(QStringLiteral("modifier")), 0) & 0xFF;
            kc = intOr(raw.value(QStringLiteral("keycode")), 0) & 0xFF;
            valid = true;
        } else if (pkAction == ACT_NONE) {
            valid = true;
        }
        if (valid) append9(payload, pkAction, mod, kc);
        else appendFF9(payload);
    }

    /* HID 通道（payload[315]） */
    {
        int ht = 0xFF;
        qint64 x = 0;
        if (config.contains(QStringLiteral("hid_transport"))
            && tryInt(config.value(QStringLiteral("hid_transport")), &x)
            && (x == 0 || x == 1))
            ht = int(x);
        appendByte(payload, ht);
    }
    /* 蓝牙开关（payload[316]） */
    {
        int bf = 0xFF;
        qint64 x = 0;
        if (config.contains(QStringLiteral("bt_en_flags"))
            && tryInt(config.value(QStringLiteral("bt_en_flags")), &x)
            && x >= 0 && x <= 3)
            bf = int(x);
        appendByte(payload, bf);
    }
    /* 12-20: 触摸板模拟参数块（payload[317..328]，固件 data_len>=329 才进入解析）。
     * 上位机没有其它 tp 参数 UI —— 除 tp_enabled 外 11 字节全填 0xFF 保持设备现值。
     * 配置中用到 touchpad 动作时必须把 tp_enabled(payload[317]) 置 1，否则固件忽略该手势。 */
    appendByte(payload, hasTouchpad ? 1 : 0xFF);
    for (int i = 1; i < 12; ++i)
        appendByte(payload, 0xFF);
    /* 12-20: HID 模式（payload[329]，固件 data_len>=330 才解析）。0=键鼠 1=触摸板；
     * 缺字段/非法 -> 0xFF = 设备保持现值（旧固件也忽略）。 */
    {
        int hm = 0xFF;
        qint64 x = 0;
        if (config.contains(QStringLiteral("hid_mode"))
            && tryInt(config.value(QStringLiteral("hid_mode")), &x)
            && (x == 0 || x == 1))
            hm = int(x);
        appendByte(payload, hm);
    }

    Q_UNUSED(CFG_READ_LEN_1031)
    Q_UNUSED(CFG_READ_LEN_NEW)
    return true;
}

/* ===================== parse_read_response ===================== */

struct Gesture3 {
    QString action;
    int modifier = 0;
    int keycode = 0;
};

Gesture3 gestureOneC(const QByteArray &resp, int off)
{
    Gesture3 g;
    g.action = QStringLiteral("none");
    if (resp.size() < off + 9)
        return g;
    const int a = byteAt(resp, off);
    const int m = byteAt(resp, off + 1);
    const int kc = byteAt(resp, off + 2);
    QString act = actionName(a);
    if (act.isEmpty()) act = QStringLiteral("none");
    if (act == QLatin1String("mouse") && !inSet(kc, {1, 2, 4, 5, 6}))
        act = QStringLiteral("none");
    if (act == QLatin1String("touchpad") && !inSet(kc, {1, 2, 3, 4, 5, 6}))
        act = QStringLiteral("none");
    if (!(act == QLatin1String("keyboard") || act == QLatin1String("multimedia")
          || act == QLatin1String("mouse") || act == QLatin1String("none")
          || act == QLatin1String("airmouse") || act == QLatin1String("touchpad")))
        act = QStringLiteral("none");
    g.action = act;
    g.modifier = (act == QLatin1String("keyboard") || act == QLatin1String("multimedia")) ? m : 0;
    g.keycode = (act == QLatin1String("keyboard") || act == QLatin1String("multimedia")
                 || act == QLatin1String("mouse") || act == QLatin1String("touchpad")) ? kc : 0;
    return g;
}

void addGestureFields(QJsonObject &o, const QString &prefix, const Gesture3 &g)
{
    o[prefix + QStringLiteral("_action")] = g.action;
    o[prefix + QStringLiteral("_modifier")] = g.modifier;
    o[prefix + QStringLiteral("_keycode")] = g.keycode;
}

void parseCGestures(const QByteArray &resp, int off, QJsonObject &o)
{
    addGestureFields(o, QStringLiteral("dbl"), gestureOneC(resp, off));
    addGestureFields(o, QStringLiteral("lng"), gestureOneC(resp, off + 9));
}

QJsonObject parseCTap(const QByteArray &resp, int off)
{
    QJsonObject o;
    const Gesture3 g = gestureOneC(resp, off);
    o[QStringLiteral("tap_action")] = g.action;
    o[QStringLiteral("tap_modifier")] = g.modifier;
    o[QStringLiteral("tap_keycode")] = g.keycode;
    return o;
}

Gesture3 gestureOneL(const QByteArray &resp, int off, bool allowAirMouse)
{
    Gesture3 g;
    g.action = QStringLiteral("none");
    if (resp.size() < off + 9)
        return g;
    const int a = byteAt(resp, off);
    const int m = byteAt(resp, off + 1);
    const int kc = byteAt(resp, off + 2);
    QString act = actionName(a);
    if (act.isEmpty()) act = QStringLiteral("none");
    if (act == QLatin1String("airmouse")) {
        act = allowAirMouse ? QStringLiteral("airmouse") : QStringLiteral("none");
    } else if (act == QLatin1String("mouse") && !inSet(kc, {1, 2, 3, 4, 5, 6})) {
        act = QStringLiteral("none");
    } else if (act == QLatin1String("touchpad") && !inSet(kc, {1, 2, 3, 4, 5, 6})) {
        act = QStringLiteral("none");
    }
    if (!(act == QLatin1String("keyboard") || act == QLatin1String("multimedia")
          || act == QLatin1String("mouse") || act == QLatin1String("none")
          || act == QLatin1String("airmouse") || act == QLatin1String("touchpad")))
        act = QStringLiteral("none");
    g.action = act;
    g.modifier = (act == QLatin1String("keyboard") || act == QLatin1String("multimedia")) ? m : 0;
    g.keycode = (act == QLatin1String("keyboard") || act == QLatin1String("multimedia")
                 || act == QLatin1String("mouse") || act == QLatin1String("touchpad")) ? kc : 0;
    return g;
}

QJsonObject parseLGestureBlock(const QByteArray &resp, int off, bool allowAirMouse)
{
    QJsonObject o;
    addGestureFields(o, QStringLiteral("dbl"), gestureOneL(resp, off, allowAirMouse));
    addGestureFields(o, QStringLiteral("lng"), gestureOneL(resp, off + 9, allowAirMouse));
    return o;
}

QJsonObject parseLTap(const QByteArray &resp, int off, bool allowAirMouse)
{
    QJsonObject o;
    const Gesture3 g = gestureOneL(resp, off, allowAirMouse);
    o[QStringLiteral("tap_action")] = g.action;
    o[QStringLiteral("tap_modifier")] = g.modifier;
    o[QStringLiteral("tap_keycode")] = g.keycode;
    return o;
}

/* EC 按下手势：允许 NONE/键盘/多媒体 + MOUSE 键码 1/2/4/5/6 + AIRMOUSE */
Gesture3 gestureOneEcPress(const QByteArray &resp, int off)
{
    Gesture3 g;
    g.action = QStringLiteral("none");
    if (resp.size() < off + 9)
        return g;
    const int a = byteAt(resp, off);
    const int m = byteAt(resp, off + 1);
    const int kc = byteAt(resp, off + 2);
    QString act = actionName(a);
    if (act.isEmpty()) act = QStringLiteral("none");
    if (act == QLatin1String("mouse") && !inSet(kc, {1, 2, 4, 5, 6}))
        act = QStringLiteral("none");
    if (act == QLatin1String("touchpad") && !inSet(kc, {1, 2, 3, 4, 5, 6}))
        act = QStringLiteral("none");
    if (!(act == QLatin1String("keyboard") || act == QLatin1String("multimedia")
          || act == QLatin1String("mouse") || act == QLatin1String("none")
          || act == QLatin1String("airmouse") || act == QLatin1String("touchpad")))
        act = QStringLiteral("none");
    g.action = act;
    g.modifier = (act == QLatin1String("keyboard") || act == QLatin1String("multimedia")) ? m : 0;
    g.keycode = (act == QLatin1String("keyboard") || act == QLatin1String("multimedia")
                 || act == QLatin1String("mouse") || act == QLatin1String("touchpad")) ? kc : 0;
    return g;
}

QJsonObject parseEcPressGestures(const QByteArray &resp, int off)
{
    QJsonObject o;
    addGestureFields(o, QStringLiteral("dbl"), gestureOneEcPress(resp, off));
    addGestureFields(o, QStringLiteral("lng"), gestureOneEcPress(resp, off + 9));
    return o;
}

QJsonObject parseEcPressTap(const QByteArray &resp, int off)
{
    QJsonObject o;
    const Gesture3 g = gestureOneEcPress(resp, off);
    o[QStringLiteral("tap_action")] = g.action;
    o[QStringLiteral("tap_modifier")] = g.modifier;
    o[QStringLiteral("tap_keycode")] = g.keycode;
    return o;
}

bool parseReadResponse(const QByteArray &resp, QJsonObject &out, QString *err)
{
    out = QJsonObject();
    if (resp.size() < 16) {
        *err = QStringLiteral("No response (got %1 bytes)").arg(resp.size());
        return false;
    }
    const quint32 magic = le32At(resp, 0);
    if (magic != KEYC_MAGIC) {
        *err = QStringLiteral("Invalid response magic");
        return false;
    }
    const int numKeys = byteAt(resp, 5);
    const int amMode = byteAt(resp, 6);
    const int amSpeed = byteAt(resp, 7);

    QJsonArray keys;
    for (int i = 0; i < numKeys; ++i) {
        const int off = 8 + i * 9;
        if (off + 9 > resp.size()) {
            *err = QStringLiteral("Invalid response magic");
            return false;
        }
        const int action = byteAt(resp, off);
        const int modifier = byteAt(resp, off + 1);
        const int keycode = byteAt(resp, off + 2);
        const int rgbEn = byteAt(resp, off + 4);
        const int r = byteAt(resp, off + 5);
        const int g = byteAt(resp, off + 6);
        const int b = byteAt(resp, off + 7);
        const int bri = byteAt(resp, off + 8);
        QJsonObject key;
        key[QStringLiteral("id")] = i;
        key[QStringLiteral("name")] = (i == 0) ? QStringLiteral("KEY3")
                                    : (i == 1) ? QStringLiteral("KEY4")
                                    : (i == 2) ? QStringLiteral("KEY5")
                                               : QStringLiteral("KEY%1").arg(i);
        const QString an = actionName(action);
        key[QStringLiteral("action")] = an.isEmpty() ? QStringLiteral("unknown") : an;
        key[QStringLiteral("modifier")] = modifier;
        key[QStringLiteral("keycode")] = keycode;
        key[QStringLiteral("rgb_enabled")] = rgbEn;
        key[QStringLiteral("rgb_color")] = (r << 16) | (g << 8) | b;
        key[QStringLiteral("rgb_brightness")] = bri;
        keys.append(key);
    }

    int sleepMin = 45;
    if (resp.size() >= 38) {
        sleepMin = le16At(resp, 36);
        if (sleepMin == 0xFFFF)
            sleepMin = 45;
    }

    int airMouseDir = 0;
    if (resp.size() >= 39) {
        const int d = byteAt(resp, 38);
        airMouseDir = (d <= 3) ? d : 0;
    }

    int shakeEnabled = 0;
    int shakeSens = 1;
    QJsonObject shakeKey = makeKeyTriple(QStringLiteral("none"), 0, 0);
    if (resp.size() >= 52) {
        const int en = byteAt(resp, 39);
        const int sens = byteAt(resp, 40);
        shakeEnabled = (en == 1) ? 1 : 0;
        if (inSet(sens, {0, 1, 2}))
            shakeSens = sens;
        const int a = byteAt(resp, 41);
        const int m = byteAt(resp, 42);
        const int kc = byteAt(resp, 43);
        const QString act = actionName(a);
        if (act == QLatin1String("keyboard") || act == QLatin1String("multimedia"))
            shakeKey = makeKeyTriple(act, m, kc);
    }

    /* 默认：L2=鼠标左键 L3=鼠标右键 L1=空中鼠标；EC 默认滚轮/中键/滚轮 */
    struct LSpec {
        const char *name;
        int off;
        int defKc;
        const char *defAct;
        int kcMask;   // 0=ROT/PRESS 共用集合(1,2,4,5,6)
    };
    static const LSpec lSpecs[] = {
        {"l2_key", 50, 1, "mouse", 0},
        {"l3_key", 59, 2, "mouse", 0},
        {"l1_key", 68, 0, "airmouse", 0},
        {"ec_cw_key", 77, 5, "mouse", 0},
        {"ec_press_key", 86, 4, "mouse", 0},
        {"ec_ccw_key", 95, 6, "mouse", 0},
        {"ec_cw_press_key", 304, 5, "mouse", 0},
        {"ec_ccw_press_key", 313, 6, "mouse", 0},
    };
    QHash<QString, QJsonObject> lKeys;
    for (const LSpec &spec : lSpecs) {
        const QString name = QString::fromLatin1(spec.name);
        QString action = QString::fromLatin1(spec.defAct);
        int modifier = 0;
        int keycode = spec.defKc;
        if (resp.size() >= spec.off + 9) {
            const int a = byteAt(resp, spec.off);
            const int m = byteAt(resp, spec.off + 1);
            const int kc = byteAt(resp, spec.off + 2);
            QString act = actionName(a);
            if (act.isEmpty()) act = QStringLiteral("unknown");
            if (act == QLatin1String("mouse")) {
                action = QStringLiteral("mouse");
                keycode = inSet(kc, {1, 2, 4, 5, 6}) ? kc : spec.defKc;
            } else if (act == QLatin1String("airmouse")) {
                /* 12-21: L1/L2/L3 及 EC 均可为空中鼠标 */
                action = QStringLiteral("airmouse");
                modifier = 0;
                keycode = 0;
            } else if (act == QLatin1String("touchpad")) {
                action = QStringLiteral("touchpad");
                modifier = 0;
                keycode = inSet(kc, {1, 2, 3, 4, 5, 6}) ? kc : 1;
            } else if (act == QLatin1String("keyboard") || act == QLatin1String("multimedia")
                       || act == QLatin1String("none")) {
                action = act;
                modifier = m;
                keycode = kc;
            }
        }
        lKeys.insert(name, makeKeyTriple(action, modifier, keycode));
    }

    /* 把 C 键手势并入 keys[i] */
    const int nKeys = qMin(3, keys.size());
    for (int i = 0; i < nKeys; ++i) {
        QJsonObject ko = keys.at(i).toObject();
        parseCGestures(resp, 104 + i * 18, ko);
        keys.replace(i, ko);
    }
    for (int i = 0; i < nKeys; ++i) {
        QJsonObject ko = keys.at(i).toObject();
        const QJsonObject tap = parseCTap(resp, 164 + i * 9);
        for (auto it = tap.constBegin(); it != tap.constEnd(); ++it)
            ko[it.key()] = it.value();
        keys.replace(i, ko);
    }
    for (int i = 0; i < nKeys; ++i) {
        QJsonObject ko = keys.at(i).toObject();
        int mode = 0xFF;
        if (resp.size() >= 163)
            mode = byteAt(resp, 160 + i);
        if (mode != 0 && mode != 1) {
            const bool hasGesture = ko.value(QStringLiteral("dbl_action")).toString() != QLatin1String("none")
                    || ko.value(QStringLiteral("lng_action")).toString() != QLatin1String("none");
            mode = hasGesture ? 1 : 0;
        }
        ko[QStringLiteral("c_mode")] = mode;
        keys.replace(i, ko);
    }

    /* L 键模式 + 三手势并入 l1_key/l2_key/l3_key */
    const QStringList lOrder = {QStringLiteral("l1_key"), QStringLiteral("l2_key"), QStringLiteral("l3_key")};
    for (int li = 0; li < 3; ++li) {
        const QString name = lOrder.at(li);
        QJsonObject lk = lKeys.value(name);
        const bool allowAm = true;   /* 12-21: L1/L2/L3 手势解析统一允许空中鼠标 */
        const QJsonObject ges = parseLGestureBlock(resp, 195 + li * 18, allowAm);
        const QJsonObject tap = parseLTap(resp, 249 + li * 9, allowAm);
        int mode = 0xFF;
        if (resp.size() >= 193 + li)
            mode = byteAt(resp, 192 + li);
        if (mode != 0 && mode != 1) {
            const bool hasGesture = ges.value(QStringLiteral("dbl_action")).toString() != QLatin1String("none")
                    || ges.value(QStringLiteral("lng_action")).toString() != QLatin1String("none");
            mode = hasGesture ? 1 : 0;
        }
        lk[QStringLiteral("l_mode")] = mode;
        for (auto it = ges.constBegin(); it != ges.constEnd(); ++it)
            lk[it.key()] = it.value();
        for (auto it = tap.constBegin(); it != tap.constEnd(); ++it)
            lk[it.key()] = it.value();
        lKeys.insert(name, lk);
    }

    /* EC 按下模式 + 三手势并入 ec_press_key */
    {
        QJsonObject ep = lKeys.value(QStringLiteral("ec_press_key"));
        const QJsonObject eges = parseEcPressGestures(resp, 277);
        const QJsonObject etap = parseEcPressTap(resp, 295);
        int emode = 0xFF;
        if (resp.size() >= 277)
            emode = byteAt(resp, 276);
        if (emode != 0 && emode != 1) {
            const bool hasGesture = eges.value(QStringLiteral("dbl_action")).toString() != QLatin1String("none")
                    || eges.value(QStringLiteral("lng_action")).toString() != QLatin1String("none");
            emode = hasGesture ? 1 : 0;
        }
        ep[QStringLiteral("ec_mode")] = emode;
        for (auto it = eges.constBegin(); it != eges.constEnd(); ++it)
            ep[it.key()] = it.value();
        for (auto it = etap.constBegin(); it != etap.constEnd(); ++it)
            ep[it.key()] = it.value();
        lKeys.insert(QStringLiteral("ec_press_key"), ep);
    }

    int hidTransport = (resp.size() > 324) ? byteAt(resp, 324) : 1;
    if (hidTransport != 0 && hidTransport != 1)
        hidTransport = 1;
    int btEnFlags = (resp.size() > 328) ? byteAt(resp, 328) : 3;
    if (btEnFlags > 3)
        btEnFlags = 3;
    /* 12-20: HID 模式 @344（READ 回包 348）；旧固件回包不含 -> 0=键鼠，与旧行为一致 */
    int hidMode = (resp.size() > 344) ? byteAt(resp, 344) : 0;
    if (hidMode != 1)
        hidMode = 0;

    out[QStringLiteral("keys")] = keys;
    out[QStringLiteral("hid_transport")] = hidTransport;
    out[QStringLiteral("bt_en_flags")] = btEnFlags;
    out[QStringLiteral("hid_mode")] = hidMode;
    out[QStringLiteral("air_mouse_mode")] = (amMode == 1) ? QStringLiteral("hold")
                                         : (amMode == 2) ? QStringLiteral("tap_hold")
                                                         : QStringLiteral("toggle");
    out[QStringLiteral("air_mouse_speed")] = (amSpeed == 0) ? QStringLiteral("slow")
                                           : (amSpeed == 2) ? QStringLiteral("fast")
                                                            : QStringLiteral("medium");
    out[QStringLiteral("sleep_min")] = sleepMin;
    out[QStringLiteral("air_mouse_dir")] = airMouseDir;
    out[QStringLiteral("shake_enabled")] = shakeEnabled;
    out[QStringLiteral("shake_sens")] = shakeSens;
    out[QStringLiteral("shake_key")] = shakeKey;
    out[QStringLiteral("l2_key")] = lKeys.value(QStringLiteral("l2_key"));
    out[QStringLiteral("l3_key")] = lKeys.value(QStringLiteral("l3_key"));
    out[QStringLiteral("l1_key")] = lKeys.value(QStringLiteral("l1_key"));
    out[QStringLiteral("ec_cw_key")] = lKeys.value(QStringLiteral("ec_cw_key"));
    out[QStringLiteral("ec_press_key")] = lKeys.value(QStringLiteral("ec_press_key"));
    out[QStringLiteral("ec_ccw_key")] = lKeys.value(QStringLiteral("ec_ccw_key"));
    out[QStringLiteral("ec_cw_press_key")] = lKeys.value(QStringLiteral("ec_cw_press_key"));
    out[QStringLiteral("ec_ccw_press_key")] = lKeys.value(QStringLiteral("ec_ccw_press_key"));
    return true;
}

/* ===================== 串口事务 ===================== */

QByteArray buildConfFrame(int cmd, int slot, const QByteArray &payload)
{
    QByteArray frame;
    putLe32(frame, CONF_MAGIC);
    frame.append(char(cmd & 0xFF));
    frame.append(char(slot & 0xFF));
    putLe16(frame, quint16(payload.size() & 0xFFFF));
    frame.append(payload);
    return frame;
}

/* ---- 01-01: 旧固件写入兼容（实现见 native_config_core.h 注释） ---- */
bool fwVersionAtLeast(const QString &version, int major, int minor, int patch)
{
    if (version.isEmpty()) return false;
    const QStringList seg = version.split('.');
    if (seg.isEmpty()) return false;
    const int n0 = seg.value(0).toInt();
    const int n1 = seg.value(1).toInt();
    const int n2 = seg.value(2).toInt();
    if (n0 != major) return n0 > major;
    if (n1 != minor) return n1 > minor;
    return n2 >= patch;
}

bool fwSupportsTpProfiles(const QString &version)
{
    if (version.isEmpty()) return true;   /* 未知版本先按支持走，回包超时自行降级 */
    return fwVersionAtLeast(version, 1, 4, 5);
}

int writePayloadLenForVersion(const QString &version)
{
    if (version.isEmpty()) return 0;
    if (fwVersionAtLeast(version, 1, 4, 5)) return 494;
    if (fwVersionAtLeast(version, 1, 3, 40)) return 330;
    return 317;
}

bool sendWriteCompat(const QByteArray &payload, int startLen,
                     const std::function<QByteArray(int)> &sendOne,
                     int *usedLen, QByteArray *lastResp)
{
    static const int kLadder[] = {494, 330, 317};
    int idx = 0;
    for (int i = 0; i < 3; ++i) {
        if (startLen == kLadder[i]) { idx = i; break; }
    }
    int tried = -1;
    QByteArray resp;
    for (int li = idx; li < 3; ++li) {
        const int len = qMin(kLadder[li], int(payload.size()));
        if (len == tried)
            continue;                      /* payload 不足 494 时跳过重复档 */
        tried = len;
        resp = sendOne(len);               /* 调用方按 len 自行切片组帧发送 */
        if (resp.size() >= 1 && quint8(resp.at(0)) == 0x00) {
            if (usedLen) *usedLen = len;
            if (lastResp) *lastResp = resp;
            return true;
        }
        if (resp.size() >= 1) {
            /* 明确拒绝：非包长问题(安全模式/OTA 中/参数非法)，降级没有意义 */
            if (usedLen) *usedLen = len;
            if (lastResp) *lastResp = resp;
            return false;
        }
        /* 无回包：多半是旧固件 CONF_PKT_MAX 较小把超长帧静默丢弃，降级重试 */
    }
    if (usedLen) *usedLen = 0;
    if (lastResp) *lastResp = resp;
    return false;
}

/* 等价 config_worker.open_port：打开 + 清空收发缓冲 + 等 0.5s + 排空残留输入。 */
bool openPort(QSerialPort &ser, const QString &port, QString *err)
{
    if (!native_serial::open(ser, port, err))
        return false;
    ser.clear(QSerialPort::Input);
    ser.clear(QSerialPort::Output);
    native_serial::sleepMs(500);
    while (ser.bytesAvailable() > 0) {
        const qint64 n = ser.bytesAvailable();
        ser.read(n);
        native_serial::sleepMs(100);
    }
    return true;
}

/* 等价 send_and_receive：发送（帧长为 64 整数倍时补 1 字节垫尾防 ZLP），
 * 循环读到 expectLen 字节或超时；有数据就把超时窗口续期。 */
QByteArray sendAndReceive(QSerialPort &ser, QByteArray data, int expectLen, int timeoutMs)
{
    if (data.size() > 0 && data.size() % 64 == 0)
        data.append('\0');
    QString werr;
    const qint64 n = native_serial::writeAll(ser, data, qMax(timeoutMs, 1000), &werr);
    Q_UNUSED(n)

    QElapsedTimer t;
    t.start();
    qint64 deadline = timeoutMs;
    QByteArray resp;
    while (resp.size() < expectLen) {
        if (t.elapsed() > deadline)
            break;
        if (ser.bytesAvailable() <= 0) {
            const qint64 remain = deadline - t.elapsed();
            if (remain <= 0)
                break;
            ser.waitForReadyRead(int(qMin<qint64>(remain, 20)));
            continue;
        }
        const int need = expectLen - resp.size();
        const qint64 avail = ser.bytesAvailable();
        const QByteArray chunk = ser.read(qMin<qint64>(need, avail));
        if (!chunk.isEmpty()) {
            resp += chunk;
            deadline = t.elapsed() + timeoutMs;
        }
        if (resp.size() >= expectLen)
            break;
    }
    return resp;
}

/* 12-28: USB 通道的每卡触摸板 profile 读写（与 BLE native_ble.cpp 同协议） */
static int tpIntOr(int v, int lo, int hi, int def)
{
    return (v < lo || v > hi) ? def : v;
}
static QJsonObject parseTpProfileBytesUsb(const QByteArray &b)
{
    QJsonObject o;
    if (b.size() < 176)
        return o;
    auto u8 = [&](int i) { return int(quint8(b.at(i))); };
    auto u16 = [&](int i) { return int(quint8(b.at(i)) | (quint8(b.at(i + 1)) << 8)); };
    o["tp_enabled"] = 1;
    o["tp_travel_pct"] = tpIntOr(u8(1), 10, 80, 45);
    o["tp_start_pct"] = tpIntOr(u8(2), 50, 90, 75);
    o["tp_step_ms"] = tpIntOr(u8(3), 4, 50, 10);
    o["tp_duration_ms"] = tpIntOr(u16(4), 60, 1000, 200);
    o["tp_tap_ms"] = tpIntOr(u16(6), 20, 400, 60);
    o["tp_cooldown_ms"] = tpIntOr(u16(8), 0, 2000, 120);
    o["tp_hold_ms"] = tpIntOr(u16(10), 0, 200, 20);
    int cnt = u8(12);
    if (cnt > 40) cnt = 0;
    o["tp_custom_count"] = cnt;
    o["tp_custom_interval_ms"] = tpIntOr(u8(13), 4, 100, 10);
    QJsonArray pts;
    for (int i = 0; i < cnt * 2; ++i)
        pts.append(u16(16 + i * 2));
    o["tp_custom_pts"] = pts;
    return o;
}
static QByteArray buildTpProfilePayloadUsb(int card, const QJsonObject &p)
{
    QByteArray out(177, '\0');
    auto put8 = [&](int idx, int v) { out[idx] = char(v & 0xFF); };
    auto put16 = [&](int idx, int v) { out[idx] = char(v & 0xFF); out[idx + 1] = char((v >> 8) & 0xFF); };
    put8(0, card);
    put8(1, 1);
    put8(2, tpIntOr(p.value("tp_travel_pct").toInt(45), 10, 80, 45));
    put8(3, tpIntOr(p.value("tp_start_pct").toInt(75), 50, 90, 75));
    put8(4, tpIntOr(p.value("tp_step_ms").toInt(10), 4, 50, 10));
    put16(5, tpIntOr(p.value("tp_duration_ms").toInt(200), 60, 1000, 200));
    put16(7, tpIntOr(p.value("tp_tap_ms").toInt(60), 20, 400, 60));
    put16(9, tpIntOr(p.value("tp_cooldown_ms").toInt(120), 0, 2000, 120));
    put16(11, tpIntOr(p.value("tp_hold_ms").toInt(20), 0, 200, 20));
    QJsonArray pts = p.value("tp_custom_pts").toArray();
    int cnt = p.value("tp_custom_count").toInt(0);
    cnt = qBound(0, qMin(cnt, int(pts.size() / 2)), 40);
    int iv = tpIntOr(p.value("tp_custom_interval_ms").toInt(10), 4, 100, 10);
    put8(13, cnt);
    put8(14, iv);
    put8(15, 0xA5);
    put8(16, 0);
    for (int i = 0; i < cnt; ++i) {
        int x = qBound(0, pts.at(i * 2).toInt(0), 32767);
        int y = qBound(0, pts.at(i * 2 + 1).toInt(0), 32767);
        put16(17 + i * 4, x);
        put16(17 + i * 4 + 2, y);
    }
    return out;
}

bool readConfigDict(const QString &port, int slot, QJsonObject &cfg, QString *err)
{
    QSerialPort ser;
    if (!openPort(ser, port, err))
        return false;
    const QByteArray header = buildConfFrame(CONF_CMD_READ, slot, QByteArray());
    QByteArray resp = sendAndReceive(ser, header, CFG_READ_LEN_OLD, 1000);
    if (resp.size() >= CFG_READ_LEN_OLD) {
        /* 短超时补读新固件多出的尾部（52B/68B/.../348B） */
        const int expectTail = CFG_READ_LEN_NEW - CFG_READ_LEN_OLD;
        QByteArray tail;
        QElapsedTimer t;
        t.start();
        qint64 deadline = 1000;
        while (tail.size() < expectTail) {
            if (t.elapsed() > deadline)
                break;
            if (ser.bytesAvailable() <= 0) {
                const qint64 remain = deadline - t.elapsed();
                if (remain > 0)
                    ser.waitForReadyRead(int(qMin<qint64>(remain, 20)));
                continue;
            }
            const int need = expectTail - tail.size();
            const qint64 avail = ser.bytesAvailable();
            const QByteArray chunk = ser.read(qMin<qint64>(need, avail));
            if (!chunk.isEmpty()) {
                tail += chunk;
                deadline = t.elapsed() + 250;
            }
        }
        if (!tail.isEmpty())
            resp += tail;
        /* 12-28: USB 新固件 CMD_READ 实际回 512B，这里只用了前 348B；
         * 先排空剩余字节，避免被后续 CMD_TP_GET 当成 176B profile 误读。 */
        QElapsedTimer drainT;
        drainT.start();
        while (drainT.elapsed() < 60) {
            if (ser.bytesAvailable() > 0)
                ser.readAll();
            else
                ser.waitForReadyRead(10);
        }
    }
    QJsonArray tpArr;
    bool baseOk = true;
    for (int card = 0; card < 15; ++card) {
        QByteArray tpPay(1, char(card));
        const QByteArray tr = sendAndReceive(ser, buildConfFrame(0x09, slot, tpPay), 176, 500);
        if (tr.size() < 176) {
            if (card < 7) baseOk = false;
            break;                       /* 旧固件 card=7 起不支持：保留前 7 张 */
        }
        tpArr.append(parseTpProfileBytesUsb(tr));
    }
    native_serial::close(ser);
    if (!parseReadResponse(resp, cfg, err))
        return false;
    if (baseOk && tpArr.size() >= 7)
        cfg["tp_profiles"] = tpArr;
    return true;
}

bool writeConfigDict(const QString &port, const QJsonObject &config, int slot, QString *err)
{
    QByteArray payload;
    if (!buildWritePayload(config, payload, err))
        return false;
    QSerialPort ser;
    if (!openPort(ser, port, err))
        return false;
    /* 12-28: 先写 15 张卡片触摸板 profile（7..14 为 EC 各动作块独立轨迹），再写主配置落盘 */
    const QJsonArray tpProfs = config.value(QStringLiteral("tp_profiles")).toArray();
    if (tpProfs.size() >= 7) {
        const int nCards = qMin(tpProfs.size(), 15);
        for (int card = 0; card < nCards; ++card) {
            const QByteArray tpPay = buildTpProfilePayloadUsb(card, tpProfs.at(card).toObject());
            const QByteArray tr = sendAndReceive(ser, buildConfFrame(0x0A, slot, tpPay), 8, 500);
            if (tr.isEmpty()) {
                if (card == 0 || card >= 7) break;   /* 旧固件：不支持扩展卡号，跳过剩余项 */
                *err = QStringLiteral("触摸板参数写入超时（卡片 %1）").arg(card);
                native_serial::close(ser);
                return false;
            }
            if (byteAt(tr, 0) != 0x00) {
                if (card >= 7) break;
                *err = QStringLiteral("触摸板参数写入被拒绝（卡片 %1, resp=%2）").arg(card).arg(byteAt(tr, 0));
                native_serial::close(ser);
                return false;
            }
        }
    }
    /* 01-01: 旧固件包长兼容 —— payload 330 对 <1.3.40 固件超长被静默丢弃(无回包)，
     * 按 [494,330,317] 阶梯降级重试(USB 通道版本未知，从全量开始)。 */
    int usedLen = 0;
    QByteArray resp;
    const bool ok = sendWriteCompat(payload, 0,
        [&ser, &slot, &payload](int len) {
            return sendAndReceive(ser, buildConfFrame(CONF_CMD_WRITE, slot, payload.left(len)), 8, 1000);
        }, &usedLen, &resp);
    native_serial::close(ser);
    if (!ok) {
        *err = QStringLiteral("Device rejected config");
        return false;
    }
    if (usedLen > 0 && usedLen < payload.size())
        native_io::err(QStringLiteral("NOTE: legacy firmware compat, write payload %1/%2 bytes")
                .arg(usedLen).arg(payload.size()));
    return true;
}

QJsonObject mergeSlotConfig(const QJsonObject &src, const QJsonObject &dst)
{
    QJsonObject out = src;
    if (dst.contains(QStringLiteral("sleep_min")))
        out[QStringLiteral("sleep_min")] = dst.value(QStringLiteral("sleep_min"));
    out.remove(QStringLiteral("hid_transport"));
    out.remove(QStringLiteral("bt_en_flags"));
    out.remove(QStringLiteral("hid_mode"));
    return out;
}

int confRead(const QString &port, int slot)
{
    QJsonObject cfg;
    QString err;
    if (!readConfigDict(port, slot, cfg, &err)) {
        out(QStringLiteral("ERROR:") + err);
        return 1;
    }
    out(QString::fromUtf8(QJsonDocument(cfg).toJson(QJsonDocument::Compact)));
    out(QStringLiteral("DONE"));
    return 0;
}

int confWrite(const QString &port, const QString &configPath, int slot)
{
    QFile f(configPath);
    if (!f.open(QIODevice::ReadOnly)) {
        out(QStringLiteral("ERROR:") + f.errorString());
        return 1;
    }
    QJsonParseError perr;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &perr);
    f.close();
    if (perr.error != QJsonParseError::NoError || !doc.isObject()) {
        out(QStringLiteral("ERROR:") + perr.errorString());
        return 1;
    }
    QString err;
    if (!writeConfigDict(port, doc.object(), slot, &err)) {
        out(QStringLiteral("ERROR:") + err);
        return 1;
    }
    out(QStringLiteral("DONE"));
    return 0;
}

int confReset(const QString &port, int slot)
{
    QSerialPort ser;
    QString err;
    if (!openPort(ser, port, &err)) {
        out(QStringLiteral("ERROR:") + err);
        return 1;
    }
    const QByteArray header = buildConfFrame(CONF_CMD_RESET, slot, QByteArray());
    const QByteArray resp = sendAndReceive(ser, header, 8, 1000);
    native_serial::close(ser);
    if (resp.size() >= 1 && byteAt(resp, 0) == 0x00) {
        out(QStringLiteral("DONE"));
        return 0;
    }
    out(QStringLiteral("ERROR:Device rejected reset"));
    return 1;
}

int confCopy(const QString &port, int srcSlot, int dstSlot)
{
    QJsonObject src, dst;
    QString err;
    if (!readConfigDict(port, srcSlot, src, &err)) {
        out(QStringLiteral("ERROR:") + err);
        return 1;
    }
    if (srcSlot == dstSlot) {
        dst = src;
    } else if (!readConfigDict(port, dstSlot, dst, &err)) {
        out(QStringLiteral("ERROR:") + err);
        return 1;
    }
    const QJsonObject merged = mergeSlotConfig(src, dst);
    if (!writeConfigDict(port, merged, dstSlot, &err)) {
        out(QStringLiteral("ERROR:") + err);
        return 1;
    }
    out(QStringLiteral("DONE"));
    return 0;
}

int confLed(const QString &port, int state)
{
    QSerialPort ser;
    QString err;
    if (!openPort(ser, port, &err)) {
        out(QStringLiteral("ERROR:") + err);
        return 1;
    }
    QByteArray payload;
    appendByte(payload, state);
    const QByteArray header = buildConfFrame(CONF_CMD_LED, 0, payload);
    const QByteArray resp = sendAndReceive(ser, header, 8, 1000);
    native_serial::close(ser);
    if (resp.size() >= 1 && byteAt(resp, 0) == 0x00) {
        out(QStringLiteral("DONE"));
        return 0;
    }
    out(QStringLiteral("ERROR:Device rejected LED command"));
    return 1;
}

int confRgb(const QString &port, int keyIndex, int enabled, int r, int g, int b, int brightness)
{
    QSerialPort ser;
    QString err;
    if (!openPort(ser, port, &err)) {
        out(QStringLiteral("ERROR:") + err);
        return 1;
    }
    QByteArray payload;
    appendByte(payload, keyIndex);
    appendByte(payload, enabled);
    appendByte(payload, r);
    appendByte(payload, g);
    appendByte(payload, b);
    appendByte(payload, brightness);
    const QByteArray header = buildConfFrame(CONF_CMD_RGB_APPLY, 0, payload);
    const QByteArray resp = sendAndReceive(ser, header, 2, 1000);
    native_serial::close(ser);
    if (resp.size() >= 1 && byteAt(resp, 0) == 0x00) {
        const int eff = (resp.size() >= 2) ? int(byteAt(resp, 1)) : -1;
        out(QStringLiteral("DONE eff_bri=%1").arg(eff));
        return 0;
    }
    if (resp.isEmpty()) {
        out(QStringLiteral("ERROR:no response from device (cmd not delivered?)"));
        return 1;
    }
    out(QStringLiteral("ERROR:Device rejected RGB command (code=%1 len=%2)")
            .arg(int(byteAt(resp, 0))).arg(resp.size()));
    return 1;
}

/* 12-20: 设备级设置（USB 音频模式）。
 * mode < 0 = GET；mode 0/1 = SET。成功输出一行：
 *   USB_AUDIO <version> <caps> <mode> <result>
 * 旧固件不识别 0x08、不回包 -> 输出 USB_AUDIO_UNSUPPORTED 并返回 3（UI 置灰提示升级）。 */
int confDevSettings(const QString &port, int mode)
{
    QSerialPort ser;
    QString err;
    if (!openPort(ser, port, &err)) {
        out(QStringLiteral("ERROR:") + err);
        return 1;
    }
    QByteArray payload;
    if (mode >= 0)
        appendByte(payload, mode & 0xFF);
    const QByteArray header = buildConfFrame(CONF_CMD_DEV_SETTINGS, 0, payload);
    const QByteArray resp = sendAndReceive(ser, header, 8, 1200);
    native_serial::close(ser);

    if (resp.size() < 4 || byteAt(resp, 0) < 1) {
        out(QStringLiteral("USB_AUDIO_UNSUPPORTED"));
        if (resp.isEmpty())
            out(QStringLiteral("ERROR:USB audio settings command no response (old firmware?)"));
        else
            out(QStringLiteral("ERROR:Unexpected USB audio settings reply (len=%1)").arg(resp.size()));
        return 3;
    }
    out(QStringLiteral("USB_AUDIO %1 %2 %3 %4")
            .arg(int(byteAt(resp, 0)))
            .arg(int(byteAt(resp, 1)))
            .arg(int(byteAt(resp, 2)))
            .arg(int(byteAt(resp, 3))));
    return 0;
}

/* 12-28: 空中鼠标陀螺仪校准（0x0B）。
 *   op 0=查询状态 1=开始(静止→右划→上划) 2=中止 3=清除手动校准(恢复自动基)
 * 回包 8B: [0]=结果 [1]=状态 [2]=当前动作(0右/1上) [3]=profile [4]=校准有效
 *          [5]=模式(0重力/自动 1校准基) [6]=上次结果(0无/1成功/2失败) [7]=保留
 * 输出一行: GYRO_CAL <result> <state> <stroke> <profile> <valid> <mode> <last>
 * old firmware -> GYRO_CAL_UNSUPPORTED + exit 3 */
int confAirCal(const QString &port, const QString &opName)
{
    bool watch = false;
    int op = -1;
    if (opName == QLatin1String("status")) op = 0;
    else if (opName == QLatin1String("run")) watch = true;
    else if (opName == QLatin1String("abort")) op = 2;
    else if (opName == QLatin1String("clear")) op = 3;
    else {
        out(QStringLiteral("ERROR:bad aircal op (expect run|status|abort|clear)"));
        return 1;
    }

    QSerialPort ser;
    QString err;
    if (!openPort(ser, port, &err)) {
        out(QStringLiteral("ERROR:") + err);
        return 1;
    }

    auto exchange = [&](int o, QByteArray *resp) {
        QByteArray payload;
        appendByte(payload, o);
        const QByteArray header = buildConfFrame(CONF_CMD_AIR_CAL, 0, payload);
        *resp = sendAndReceive(ser, header, 8, 1200);
    };
    auto printStatus = [&](const QByteArray &resp) {
        out(QStringLiteral("GYRO_CAL %1 %2 %3 %4 %5 %6 %7")
                .arg(int(byteAt(resp, 0)))
                .arg(int(byteAt(resp, 1)))
                .arg(int(byteAt(resp, 2)))
                .arg(int(byteAt(resp, 3)))
                .arg(int(byteAt(resp, 4)))
                .arg(int(byteAt(resp, 5)))
                .arg(int(byteAt(resp, 6))));
    };

    QByteArray resp;
    if (watch) {
        exchange(1, &resp);
        if (resp.size() < 8) {
            native_serial::close(ser);
            out(QStringLiteral("GYRO_CAL_UNSUPPORTED"));
            if (resp.isEmpty())
                out(QStringLiteral("ERROR:air calibration command no response (old firmware?)"));
            else
                out(QStringLiteral("ERROR:Unexpected air calibration reply (len=%1)").arg(resp.size()));
            return 3;
        }
        printStatus(resp);
        if (byteAt(resp, 0) == 1) {
            native_serial::close(ser);
            out(QStringLiteral("ERROR:IMU init failed"));
            return 1;
        }
        QElapsedTimer t;
        t.start();
        while (byteAt(resp, 1) != 0 && t.elapsed() < 60000) {
            native_serial::sleepMs(300);
            exchange(0, &resp);
            if (resp.size() < 8)
                continue;
            printStatus(resp);
        }
        native_serial::close(ser);
        return 0;
    }

    exchange(op, &resp);
    native_serial::close(ser);
    if (resp.size() < 8) {
        out(QStringLiteral("GYRO_CAL_UNSUPPORTED"));
        if (resp.isEmpty())
            out(QStringLiteral("ERROR:air calibration command no response (old firmware?)"));
        else
            out(QStringLiteral("ERROR:Unexpected air calibration reply (len=%1)").arg(resp.size()));
        return 3;
    }
    printStatus(resp);
    return (byteAt(resp, 0) == 0 || byteAt(resp, 0) == 2) ? 0 : 1;
}

} // namespace native_cfg

namespace native_config {

using namespace native_cfg;

int run(const QStringList &args)
{
    if (args.size() < 2) {
        out(QStringLiteral("ERROR:Usage: config_worker.py <COM port> read|write|reset|copy|led|rgb ..."));
        return 1;
    }
    const QString port = args.at(0);
    const QString cmd = args.at(1);
    int slot = 0;

    if (cmd == QLatin1String("read") || cmd == QLatin1String("reset")) {
        if (args.size() >= 3)
            slot = args.at(2).toInt();
        if (cmd == QLatin1String("read"))
            return confRead(port, slot);
        return confReset(port, slot);
    }
    if (cmd == QLatin1String("write")) {
        if (args.size() < 3) {
            out(QStringLiteral("ERROR:Usage: config_worker.py <COM port> write <config.json> [slot]"));
            return 1;
        }
        if (args.size() >= 4)
            slot = args.at(3).toInt();
        return confWrite(port, args.at(2), slot);
    }
    if (cmd == QLatin1String("copy")) {
        if (args.size() < 4) {
            out(QStringLiteral("ERROR:Usage: config_worker.py <COM port> copy <src_slot> <dst_slot>"));
            return 1;
        }
        return confCopy(port, args.at(2).toInt(), args.at(3).toInt());
    }
    if (cmd == QLatin1String("settings")) {
        return confDevSettings(port, -1);
    }
    if (cmd == QLatin1String("set-usb-audio")) {
        if (args.size() < 3) {
            out(QStringLiteral("ERROR:Usage: config_worker.py <COM port> set-usb-audio <0|1>"));
            return 1;
        }
        bool ok = false;
        const int mode = args.at(2).toInt(&ok);
        if (!ok || (mode != 0 && mode != 1)) {
            out(QStringLiteral("ERROR:bad usb audio mode (expect 0 or 1)"));
            return 1;
        }
        return confDevSettings(port, mode);
    }
    if (cmd == QLatin1String("aircal")) {
        if (args.size() < 3) {
            out(QStringLiteral("ERROR:Usage: config_worker.py <COM port> aircal run|status|abort|clear"));
            return 1;
        }
        return confAirCal(port, args.at(2));
    }
    if (cmd == QLatin1String("led")) {
        if (args.size() < 3) {
            out(QStringLiteral("ERROR:Usage: config_worker.py <COM port> led <state>"));
            return 1;
        }
        return confLed(port, args.at(2).toInt());
    }
    if (cmd == QLatin1String("rgb")) {
        if (args.size() < 8) {
            out(QStringLiteral("ERROR:Usage: config_worker.py <COM port> rgb <key> <on> <r> <g> <b> <bri>"));
            return 1;
        }
        return confRgb(port, args.at(2).toInt(), args.at(3).toInt(),
                       args.at(4).toInt(), args.at(5).toInt(),
                       args.at(6).toInt(), args.at(7).toInt());
    }
    out(QStringLiteral("ERROR:Unknown command: %1").arg(cmd));
    return 1;
}

} // namespace native_config
