#include "native_ble.h"
#include "native_config_core.h"
#include "native_worker_io.h"

#ifdef Q_OS_WIN

#ifndef NOMINMAX
#  define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Storage.Streams.h>

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QProcess>
#include <QSaveFile>
#include <QString>
#include <QStringList>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

using namespace native_io;

namespace {

using namespace winrt::Windows::Devices::Bluetooth;
using namespace winrt::Windows::Devices::Bluetooth::GenericAttributeProfile;
using namespace winrt::Windows::Storage::Streams;

using GattServices = winrt::Windows::Foundation::Collections::IVectorView<GattDeviceService>;
using GattChars = winrt::Windows::Foundation::Collections::IVectorView<GattCharacteristic>;

/* ---- UUID 规范化键（32 位十六进制小写、无连字符） ---- */
const QString kLedSvcKey  = QStringLiteral("0000ff0000001000800000805f9b34fb");
const QString kLedCharKey = QStringLiteral("0000ff0100001000800000805f9b34fb");
const QString kCfgCharKey = QStringLiteral("0000ff0300001000800000805f9b34fb");
const QString kCfgTxKey   = QStringLiteral("0000ff0300001000800000805f9b34fb");
const QString kCfgRxKey   = QStringLiteral("0000ff0400001000800000805f9b34fb");
const QString kBattSvcKey = QStringLiteral("0000180f00001000800000805f9b34fb");
const QString kBattCharKey = QStringLiteral("00002a1900001000800000805f9b34fb");

QString guidKey(const winrt::guid &g)
{
    return QString::asprintf("%08x%04x%04x%02x%02x%02x%02x%02x%02x%02x%02x",
                             g.Data1, g.Data2, g.Data3,
                             g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
                             g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
}

QString exStr(const winrt::hresult_error &e)
{
    return QString::fromWCharArray(e.message().c_str());
}

void sleepMs(int ms)
{
    if (ms > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

QString appDirPath()
{
    return QCoreApplication::applicationDirPath();
}

QString cacheFile() { return appDirPath() + QStringLiteral("/.vibekey_ble_addr.json"); }
QString enumStampFile() { return appDirPath() + QStringLiteral("/.vibekey_ble_enum_ts"); }
QString stateFile() { return appDirPath() + QStringLiteral("/state.json"); }

double monotonicNow();

/* PnP 重新枚举（查找"新换上来/之前没用上位机连过"的另一台 VibeKey）较慢
 * （PowerShell 实测数秒），在缓存设备全都没连上时最多每 12s 枚举一次：
 *   · 12s 内重复 status/重连轮询直接回退缓存地址，不反复拉起 PowerShell；
 *   · 换了一台设备并关掉旧设备后，下一轮（≤10s 状态轮询）就能发现新设备已连接。 */
double lastEnumTs()
{
    QFile f(enumStampFile());
    if (!f.open(QIODevice::ReadOnly))
        return 0.0;
    bool ok = false;
    const double v = QString::fromLatin1(f.readAll()).trimmed().toDouble(&ok);
    /* 时间戳来自上一次开机(GetTickCount64 已回绕)时 v 会大于当前 uptime，
     * 若原样返回会让 now - v 为负、限频永远判定"刚枚举过"而不再枚举新设备。 */
    if (!ok || v < 0.0 || v > monotonicNow())
        return 0.0;
    return v;
}

void markEnumTs()
{
    QFile f(enumStampFile());
    if (f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        f.write(QByteArray::number(monotonicNow(), 'f', 3));
}

/* 与 Python time.monotonic() 在 Windows 上同为开机毫秒计数（GetTickCount64），
 * 保证 Python 写的 .vibekey_ble_addr.json 缓存 ts 与原生侧互相兼容。 */
double monotonicNow()
{
    return double(GetTickCount64()) / 1000.0;
}

void initWinrtOnce()
{
    static std::once_flag flag;
    std::call_once(flag, []() {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
        } catch (const winrt::hresult_error &) {
            /* 已初始化（RPC_E_CHANGED_MODE 等）：继续用当前 apartment */
        }
    });
}

/* ===================== PowerShell 辅助（与旧 worker 完全同命令） ===================== */

bool runPowerShell(const QString &script, int timeoutMs, QString *out, QString *errText)
{
    QProcess p;
    p.start(QStringLiteral("powershell"),
            QStringList() << QStringLiteral("-NoProfile") << QStringLiteral("-Command") << script);
    if (!p.waitForFinished(timeoutMs)) {
        p.kill();
        p.waitForFinished(1000);
        if (errText)
            *errText = QStringLiteral("timeout");
        return false;
    }
    if (out)
        *out = QString::fromLocal8Bit(p.readAllStandardOutput());
    if (errText)
        *errText = QString::fromLocal8Bit(p.readAllStandardError());
    return p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
}

QList<quint64> findVibeKeyAddresses()
{
    const QString psCmd = QStringLiteral(
        "Get-PnpDevice -FriendlyName \"*VibeKey*\" -ErrorAction SilentlyContinue"
        " | Select-Object -ExpandProperty InstanceId");
    QList<quint64> addrs;
    QString lastErr;
    bool hadError = false;
    for (int attempt = 0; attempt < 3; ++attempt) {
        QString out, errText;
        if (!runPowerShell(psCmd, 10000, &out, &errText)) {
            hadError = true;
            lastErr = errText;
            if (errText == QLatin1String("timeout")) {
                err(QStringLiteral("WARN: find_vibekey_addresses powershell timed out (attempt %1)")
                        .arg(attempt + 1));
            }
            continue;
        }
        const QStringList lines = out.trimmed().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        for (const QString &raw : lines) {
            const QString line = raw.trimmed();
            if (!line.contains(QStringLiteral("BTHLE\\DEV_")))
                continue;
            const int iDev = line.indexOf(QStringLiteral("DEV_"));
            if (iDev < 0)
                continue;
            const QString rest = line.mid(iDev + 4);
            const int slash = rest.indexOf(QLatin1Char('\\'));
            const QString hexStr = (slash >= 0) ? rest.left(slash) : rest;
            bool ok = false;
            const quint64 addr = hexStr.toULongLong(&ok, 16);
            if (ok && !addrs.contains(addr))
                addrs.append(addr);
        }
        if (!addrs.isEmpty())
            return addrs;
        if (attempt < 2)
            sleepMs(200);
    }
    if (hadError) {
        err(QStringLiteral("WARN: find_vibekey_addresses failed after retries: %1").arg(lastErr));
    }
    return addrs;
}

quint64 cacheLoad()
{
    QFile f(cacheFile());
    if (!f.open(QIODevice::ReadOnly))
        return 0;
    QJsonParseError perr;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &perr);
    if (perr.error != QJsonParseError::NoError || !doc.isObject())
        return 0;
    const QJsonObject o = doc.object();
    const qint64 addr = qint64(o.value(QStringLiteral("addr")).toDouble());
    const double ts = o.value(QStringLiteral("ts")).toDouble();
    /* ts 来自上次开机的 uptime：重启后 now - ts 为负，不能当成"刚写入的新缓存"，
     * 否则会一直拿旧槽位地址去判断连接、把当前已连的新设备误报为未连接。 */
    const double age = monotonicNow() - ts;
    if (addr != 0 && age >= 0.0 && age < 300.0)
        return quint64(addr);
    return 0;
}

QList<quint64> cacheLoadKnownAddrs()
{
    QList<quint64> list;
    QFile f(cacheFile());
    if (!f.open(QIODevice::ReadOnly))
        return list;
    QJsonParseError perr;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &perr);
    if (perr.error != QJsonParseError::NoError || !doc.isObject())
        return list;
    const QJsonObject o = doc.object();
    const QJsonArray arr = o.value(QStringLiteral("addrs")).toArray();
    for (const QJsonValue &v : arr) {
        const qint64 a = qint64(v.toDouble());
        if (a != 0 && !list.contains(quint64(a)))
            list.append(quint64(a));
    }
    const qint64 addr = qint64(o.value(QStringLiteral("addr")).toDouble());
    if (addr != 0 && !list.contains(quint64(addr)))
        list.prepend(quint64(addr));
    return list;
}

void cacheSave(quint64 addr, QList<quint64> all = {})
{
    if (addr != 0 && !all.contains(addr))
        all.prepend(addr);
    for (quint64 a : cacheLoadKnownAddrs()) {
        if (a != 0 && !all.contains(a))
            all.append(a);
    }
    QJsonObject o;
    o[QStringLiteral("addr")] = qint64(addr);
    o[QStringLiteral("ts")] = monotonicNow();
    QJsonArray arr;
    for (quint64 a : all)
        arr.append(double(a));
    o[QStringLiteral("addrs")] = arr;
    QFile f(cacheFile());
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return;
    f.write(QJsonDocument(o).toJson(QJsonDocument::Compact));
}

BluetoothLEDevice openDevice(quint64 addr)
{
    try {
        BluetoothLEDevice dev = BluetoothLEDevice::FromBluetoothAddressAsync(addr).get();
        return dev;
    } catch (const winrt::hresult_error &) {
        return nullptr;
    } catch (...) {
        return nullptr;
    }
}

bool isConnected(const BluetoothLEDevice &dev)
{
    try {
        return dev && dev.ConnectionStatus() == BluetoothConnectionStatus::Connected;
    } catch (...) {
        return false;
    }
}

/* 经典蓝牙（BR/EDR）链路是否已连接。
 * 双模设备的 HID 常走 BR/EDR，BLE 侧只承载配置/灯控 GATT；
 * 切槽回来时 Windows 会连回经典 HID，但不会自动重建 BLE ACL，
 * 因此仅看 BluetoothLEDevice.ConnectionStatus 会误判“未连接”。
 * BluetoothDevice 查询是本地 WinRT 调用，耗时通常 <50ms，
 * 不能靠每次拉起 PowerShell Get-PnpDeviceProperty（实测 >20s，8s 超时必失败）。 */
bool isClassicConnected(quint64 addr)
{
    try {
        BluetoothDevice dev = BluetoothDevice::FromBluetoothAddressAsync(addr).get();
        return dev && dev.ConnectionStatus() == BluetoothConnectionStatus::Connected;
    } catch (...) {
        return false;
    }
}

void closeDevice(BluetoothLEDevice &dev)
{
    if (dev) {
        try {
            dev.Close();
        } catch (...) {
        }
        dev = nullptr;
    }
}

/* 与 ble_led_worker.resolve_vibekey_address 同逻辑：缓存 -> 验证；PNP 枚举；
 * 多候选逐个开设备看 ConnectionStatus；空结果回退旧缓存；最后兜底首个候选。 */
quint64 resolveVibeKeyAddress()
{
    auto isAddrConnected = [](quint64 addr) -> bool {
        BluetoothLEDevice dev = openDevice(addr);
        if (dev) {
            const bool ok = isConnected(dev);
            closeDevice(dev);
            if (ok)
                return true;
        }
        /* BLE ACL 没连，但同地址经典 HID 已连回来（切槽回来最常见）。 */
        return isClassicConnected(addr);
    };

    const quint64 cached = cacheLoad();
    QList<quint64> known = cacheLoadKnownAddrs();
    if (cached && !known.contains(cached))
        known.prepend(cached);

    /* 先在本机已记录的多个槽位地址里找当前连接的那一个，全部用本地 WinRT 查询，
     * 不拉起 PowerShell。 */
    for (quint64 addr : known) {
        if (isAddrConnected(addr)) {
            if (addr != cached) {
                err(QStringLiteral("DEBUG: %1 cached VibeKey entries, selected CONNECTED %2")
                        .arg(known.size()).arg(QString::number(addr, 16)));
                cacheSave(addr, known);
            }
            return addr;
        }
    }

    /* 已知候选都没连：不能直接返回旧缓存——用户可能已经换连了另一台 VibeKey
     * （新设备的 BLE 地址不在 known 里）。限频重新枚举 Windows 已配对设备，
     * 看看有没有"connected 的新设备"；没发现再回退旧缓存（断线期间维持原行为）。 */
    const double now = monotonicNow();
    const bool canEnum = (now - lastEnumTs()) >= 12.0;
    if (canEnum) {
        markEnumTs();   /* 先记时间：即使 PowerShell 失败也不会每轮重复拉起 */
        const QList<quint64> addrs = findVibeKeyAddresses();
        for (quint64 addr : addrs) {
            if (known.contains(addr))
                continue;   /* 上面已逐个验证过未连接 */
            if (isAddrConnected(addr)) {
                err(QStringLiteral("DEBUG: %1 VibeKey entries, switched to CONNECTED %2")
                        .arg(addrs.size()).arg(QString::number(addr, 16)));
                QList<quint64> all = addrs;
                for (quint64 k : known)
                    if (!all.contains(k)) all.append(k);
                cacheSave(addr, all);
                return addr;
            }
        }
        if (cached)
            return cached;

        if (addrs.isEmpty()) {
            err(QStringLiteral("DEBUG: pnp enumeration empty"));
            return 0;
        }
        for (quint64 addr : addrs) {
            if (isAddrConnected(addr)) {
                err(QStringLiteral("DEBUG: %1 VibeKey entries, selected CONNECTED %2")
                        .arg(addrs.size()).arg(QString::number(addr, 16)));
                cacheSave(addr, addrs);
                return addr;
            }
        }
        err(QStringLiteral("WARN: %1 VibeKey entries but none reports CONNECTED, falling back to first")
                .arg(addrs.size()));
        cacheSave(addrs.at(0), addrs);
        return addrs.at(0);
    }

    /* 枚举限频窗口内：保持旧缓存回退，避免每次 2s/10s 轮询都跑 PowerShell。 */
    if (cached)
        return cached;
    return 0;
}

/* PnP "系统认为已连接" 兜底（BLE HID 设备只连经典链路时 BLE 视图会显示未连接）。 */
bool isVibeKeyConnectedPnp()
{
    /* 只枚举当前在场设备：历史配对/USB 残留可多达几十条，
     * 逐条 Get-PnpDeviceProperty 会让整条命令耗时 20s+，超过超时直接失败。 */
    const QString ps = QStringLiteral(
        "$k='{83DA6326-97A6-4088-9453-A1923F573B29} 15';"
        "$devs = Get-PnpDevice -PresentOnly -FriendlyName '*VibeKey*' -ErrorAction SilentlyContinue | "
        "Where-Object { $_.Class -eq 'Bluetooth' -or $_.Class -eq 'HIDClass' -or $_.Class -eq 'MEDIA' };"
        "$vals = foreach($d in $devs){"
        "  (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName $k -ErrorAction SilentlyContinue).Data"
        "};"
        "if ($vals -contains $true) { 'CONNECTED' } else { 'DISCONNECTED' }");
    QString out, errText;
    if (!runPowerShell(ps, 20000, &out, &errText))
        return false;
    return out.trimmed().toUpper() == QLatin1String("CONNECTED");
}

/* ===================== GATT 写（带写类型回退，对齐 Python 的 1 参/显式选项策略） ===================== */

enum class WriteOpt { NoOption = 0, WithResponse = 1, WithoutResponse = 2 };

bool writeCharWithOpt(const GattCharacteristic &ch, const QByteArray &bytes, WriteOpt opt)
{
    DataWriter w;
    w.WriteBytes(winrt::array_view<const uint8_t>(
        reinterpret_cast<const uint8_t *>(bytes.constData()),
        reinterpret_cast<const uint8_t *>(bytes.constData()) + bytes.size()));
    IBuffer buf = w.DetachBuffer();
    GattCommunicationStatus res;
    if (opt == WriteOpt::NoOption)
        res = ch.WriteValueAsync(buf).get();
    else if (opt == WriteOpt::WithResponse)
        res = ch.WriteValueAsync(buf, GattWriteOption::WriteWithResponse).get();
    else
        res = ch.WriteValueAsync(buf, GattWriteOption::WriteWithoutResponse).get();
    return res == GattCommunicationStatus::Success;
}

/* 与 ble_led_worker.write_led_char / write_cfg_bytes 一致：
 * 先试 1 参形式；失败再按特征属性（或属性为 0 时两种都试）尝试显式写类型。
 *
 * ★ 12-19 整改（拖动亮度条 BLE 延迟次因）：preferNoResponse=true 时把
 *   WriteWithoutResponse 提到最前。1 参 WriteValueAsync(buf) 在 Windows 上对
 *   同时支持 WRITE_REQ/WRITE_COMMAND 的 0xFF03 默认走 with-response —— 每条
 *   rgb 帧都要等一个 ATT ACK（一个连接间隔，实测可见拖影）；固件 att_db 已
 *   同时启用 WRITE_COMMAND，用 WRITE_COMMAND 发预览帧免 ACK，拖动不排队。
 *   仅用于"发完即覆盖、不关心送达回执"的 RGB 预览/全灭；LED 状态灯与配置
 *   写入仍用默认顺序（保持其可靠性语义）。 */
bool writeCharLedStyle(const GattCharacteristic &ch, const QByteArray &bytes,
                       const QString &failLabel, bool preferNoResponse = false)
{
    if (!ch)
        return false;
    QString last;
    uint32_t props = 0;
    try {
        props = static_cast<uint32_t>(ch.CharacteristicProperties());
    } catch (...) {
        props = 0;
    }
    std::vector<WriteOpt> opts;
    if (preferNoResponse)
        opts.push_back(WriteOpt::WithoutResponse);   /* 预览帧首选：无 ACK 往返 */
    opts.push_back(WriteOpt::NoOption);
    if (props) {
        if (props & static_cast<uint32_t>(GattCharacteristicProperties::WriteWithoutResponse))
            opts.push_back(WriteOpt::WithoutResponse);
        if (props & static_cast<uint32_t>(GattCharacteristicProperties::Write))
            opts.push_back(WriteOpt::WithResponse);
    } else {
        opts.push_back(WriteOpt::WithoutResponse);
        opts.push_back(WriteOpt::WithResponse);
    }
    for (WriteOpt opt : opts) {
        try {
            if (writeCharWithOpt(ch, bytes, opt))
                return true;
            last = QStringLiteral("status");
        } catch (const winrt::hresult_error &e) {
            last = QStringLiteral("exc=") + exStr(e);
        } catch (...) {
            last = QStringLiteral("exc=unknown");
        }
    }
    err(QStringLiteral("ERROR: %1 (%2)").arg(failLabel, last));
    return false;
}

/* 与 ble_config_worker._write_conf_frame 一致：每次重发新建 DataWriter/buffer，
 * 选项顺序固定 [无选项, WITH_RESPONSE, WITHOUT_RESPONSE]。 */
bool writeCfgFrame(const GattCharacteristic &ch, const QByteArray &bytes)
{
    if (!ch)
        return false;
    QString last;
    const WriteOpt opts[] = {WriteOpt::NoOption, WriteOpt::WithResponse, WriteOpt::WithoutResponse};
    for (WriteOpt opt : opts) {
        try {
            if (writeCharWithOpt(ch, bytes, opt))
                return true;
            last = QStringLiteral("status");
        } catch (const winrt::hresult_error &e) {
            last = QStringLiteral("exc=") + exStr(e);
        } catch (...) {
            last = QStringLiteral("exc=unknown");
        }
    }
    err(QStringLiteral("ERROR: cmd write failed (%1)").arg(last));
    return false;
}

/* ===================== ble_led_worker 逻辑 ===================== */

struct LedLink {
    BluetoothLEDevice dev{nullptr};
    GattCharacteristic led{nullptr};
    GattCharacteristic cfg{nullptr};
    GattCharacteristic rx{nullptr};   /* 0xFF04：配置命令回包 notify */
    bool valid() const { return static_cast<bool>(dev) && static_cast<bool>(led); }
};

/* serve 内复用同一条 GATT 链路转发配置命令：0xFF04 notify 回包缓冲。
 * (config worker 走文件桥时由 serve 等这里，不再另开一个 GATT 客户端) */
std::mutex g_srvRxMutex;
std::condition_variable g_srvRxCond;
QByteArray g_srvRxData;
bool g_srvRxGot = false;

BluetoothLEDevice g_bleDev{nullptr};   // 当前握住的设备（连接成功后设置，用于看门狗/退出清理）
std::atomic<bool> g_serveStop{false};

/* 与 connect_led_char 同流程；stop 非空时在轮次间检查提前放弃。 */
LedLink connectLedChar(const std::atomic<bool> *stop)
{
    LedLink out;
    const quint64 addr = resolveVibeKeyAddress();
    if (!addr) {
        err(QStringLiteral("ERROR: VibeKey not found in paired devices"));
        return out;
    }
    BluetoothLEDevice dev = openDevice(addr);
    if (!dev) {
        err(QStringLiteral("ERROR: cannot open device from address %1").arg(QString::number(addr, 16)));
        return out;
    }
    g_bleDev = dev;

    sleepMs(400);

    for (int attempt = 0; attempt < 4; ++attempt) {
        if (stop && stop->load()) {
            g_bleDev = nullptr;
            closeDevice(dev);
            return out;
        }
        GattDeviceServicesResult result{nullptr};
        bool got = false;
        try {
            if (attempt < 2)
                result = dev.GetGattServicesAsync().get();
            else
                result = dev.GetGattServicesAsync(BluetoothCacheMode::Uncached).get();
            got = true;
        } catch (const winrt::hresult_error &e1) {
            try {
                result = dev.GetGattServicesAsync(BluetoothCacheMode::Uncached).get();
                got = true;
            } catch (const winrt::hresult_error &e2) {
                err(QStringLiteral("WARN: get_gatt_services_async failed, retry (%1 / %2)")
                        .arg(exStr(e1), exStr(e2)));
                sleepMs(300);
                continue;
            } catch (...) {
                err(QStringLiteral("WARN: get_gatt_services_async failed, retry"));
                sleepMs(300);
                continue;
            }
        } catch (...) {
            err(QStringLiteral("WARN: get_gatt_services_async failed, retry"));
            sleepMs(300);
            continue;
        }
        if (!got || !result || result.Services().Size() == 0) {
            err(QStringLiteral("WARN: no GATT services returned (attempt %1)").arg(attempt + 1));
            sleepMs(300);
            continue;
        }

        const auto services = result.Services();
        err(QStringLiteral("DEBUG: discovered %1 service(s)").arg(services.Size()));
        for (const GattDeviceService &svc : services) {
            const QString svcKey = guidKey(svc.Uuid());
            if (svcKey != kLedSvcKey)
                continue;

            GattChars chars{nullptr};
            int lastStatus = -1;
            for (int charTry = 0; charTry < 3 && !chars; ++charTry) {
                for (int ui = 0; ui < 2 && !chars; ++ui) {
                    const bool uncached = (ui == 1);
                    try {
                        GattCharacteristicsResult cr = uncached
                                ? svc.GetCharacteristicsAsync(BluetoothCacheMode::Uncached).get()
                                : svc.GetCharacteristicsAsync().get();
                        if (cr) {
                            lastStatus = int(cr.Status());
                            if (cr.Characteristics().Size() > 0)
                                chars = cr.Characteristics();
                        }
                    } catch (...) {
                    }
                }
                if (!chars)
                    sleepMs(200);
            }
            if (!chars || chars.Size() == 0) {
                if (lastStatus == 3) {
                    err(QStringLiteral("WARN: service %1 denied (BLE 链路未加密, 配对状态可能"
                                       "失效 —— 重启设备电源, 无效则删除设备重新配对)").arg(svcKey));
                } else {
                    err(QStringLiteral("WARN: service %1 has no characteristics (after retries)").arg(svcKey));
                }
                continue;
            }

            GattCharacteristic ledCh{nullptr};
            GattCharacteristic cfgCh{nullptr};
            GattCharacteristic rxCh{nullptr};
            GattCharacteristic fallback{nullptr};
            for (const GattCharacteristic &ch : chars) {
                const QString chKey = guidKey(ch.Uuid());
                uint32_t props = 0;
                try {
                    props = static_cast<uint32_t>(ch.CharacteristicProperties());
                } catch (...) {
                    props = 0;
                }
                if (chKey == kLedCharKey) {
                    ledCh = ch;
                    continue;
                }
                if (chKey == kCfgCharKey) {
                    cfgCh = ch;
                    continue;
                }
                if (chKey == kCfgRxKey) {
                    rxCh = ch;
                    continue;
                }
                if (!ledCh
                    && ((props & static_cast<uint32_t>(GattCharacteristicProperties::Write))
                        || (props & static_cast<uint32_t>(GattCharacteristicProperties::WriteWithoutResponse)))) {
                    if (!fallback)
                        fallback = ch;
                }
            }
            if (!ledCh)
                ledCh = fallback;
            if (ledCh) {
                out.dev = dev;
                out.led = ledCh;
                out.cfg = cfgCh;
                out.rx = rxCh;
                /* 订阅 0xFF04 notify，供配置命令走 serve 文件桥时收回包。
                 * 失败不致命：老固件/未加密时 0xFF04 可能缺失，配置操作会单独报错。 */
                if (rxCh) {
                    bool subOk = false;
                    try {
                        auto rspHandler = [](const GattCharacteristic &, const GattValueChangedEventArgs &evArgs) {
                            try {
                                IBuffer buf = evArgs.CharacteristicValue();
                                if (!buf)
                                    return;
                                DataReader rd = DataReader::FromBuffer(buf);
                                const uint32_t len = buf.Length();
                                std::vector<uint8_t> bytes(len);
                                if (len > 0)
                                    rd.ReadBytes(winrt::array_view<uint8_t>(bytes.data(), bytes.size()));
                                {
                                    std::lock_guard<std::mutex> lk(g_srvRxMutex);
                                    g_srvRxData = QByteArray(reinterpret_cast<const char *>(bytes.data()), int(bytes.size()));
                                    g_srvRxGot = true;
                                }
                                g_srvRxCond.notify_all();
                            } catch (...) {
                            }
                        };
                        rxCh.ValueChanged(rspHandler);
                        const GattCommunicationStatus st =
                            rxCh.WriteClientCharacteristicConfigurationDescriptorAsync(
                                GattClientCharacteristicConfigurationDescriptorValue::Notify).get();
                        subOk = (st == GattCommunicationStatus::Success);
                    } catch (...) {
                        subOk = false;
                    }
                    if (!subOk)
                        err(QStringLiteral("WARN: subscribe cfg rsp (0xFF04) failed; conf bridge unavailable"));
                }
                return out;
            }
            if (chars.Size() > 0) {
                err(QStringLiteral("WARN: no writable char matched, falling back to first char"));
                out.dev = dev;
                out.led = chars.GetAt(0);
                out.cfg = nullptr;
                return out;
            }
        }
        if (attempt < 2)
            sleepMs(300);
    }
    /* 失败退出必须释放本次打开的 BluetoothLEDevice：
     * 否则 serve 的 3 次连接重试会各自留下未关闭的 GATT 会话，后续 Uncached 发现
     * 全部失败（灾难性故障）甚至把 Windows GATT 缓存拖坏。 */
    g_bleDev = nullptr;
    closeDevice(dev);
    err(QStringLiteral("ERROR: LED service not found"));
    return out;
}

QByteArray buildRgbCmdFrame(int keyIndex, int enabled, int r, int g, int b, int brightness)
{
    QByteArray payload;
    payload.append(char(keyIndex & 0xFF));
    payload.append(char(enabled & 0xFF));
    payload.append(char(r & 0xFF));
    payload.append(char(g & 0xFF));
    payload.append(char(b & 0xFF));
    payload.append(char(brightness & 0xFF));
    return native_cfg::buildConfFrame(native_cfg::CONF_CMD_RGB_APPLY, 0, payload);
}

void closeGlobalDev()
{
    if (g_bleDev) {
        closeDevice(g_bleDev);
        g_bleDev = nullptr;
    }
}

/* 单次连接 + 写 state（led / monitor 命令用）。
 * 返回 -1=连接失败（与旧 write_led 一致：不打印任何 stdout、monitor 下秒重试），
 *       0=已连上但写失败（打印 ERROR: write failed），1=成功（打印 OK state=N）。 */
int writeLedAttempt(int state)
{
    LedLink link = connectLedChar(nullptr);
    if (!link.valid()) {
        closeGlobalDev();
        return -1;
    }
    QByteArray one;
    one.append(char(state & 0xFF));
    const bool ok = writeCharLedStyle(link.led, one, QStringLiteral("write failed"));
    closeGlobalDev();
    return ok ? 1 : 0;
}

int runStatus()
{
    initWinrtOnce();
    const quint64 addr = resolveVibeKeyAddress();
    if (!addr) {
        const bool pnp = isVibeKeyConnectedPnp();
        err(QStringLiteral("DEBUG: no addr resolved (pnp empty) -> pnp_status=%1").arg(pnp ? "True" : "False"));
        out(pnp ? QStringLiteral("CONNECTED -1") : QStringLiteral("DISCONNECTED"));
        return 0;
    }

    BluetoothLEDevice dev{nullptr};
    try {
        dev = BluetoothLEDevice::FromBluetoothAddressAsync(addr).get();
    } catch (...) {
        dev = nullptr;
    }
    if (!dev) {
        if (isClassicConnected(addr)) {
            out(QStringLiteral("CONNECTED -1"));
            return 0;
        }
        /* 固件同一槽位的经典/BLE 共用 BD_ADDR，已知地址时经典+BLE 两条链路都查过即可；
         * 不再为每次断线轮询跑 PowerShell PnP 兜底（会拖慢切槽回来后的状态恢复）。 */
        out(QStringLiteral("DISCONNECTED"));
        return 0;
    }

    if (!isConnected(dev)) {
        /* BLE 视图未连：可能只走了经典链路（切槽回来最常见），
         * 查同地址经典蓝牙连接状态即可得到权威结论。 */
        if (isClassicConnected(addr)) {
            closeDevice(dev);
            out(QStringLiteral("CONNECTED -1"));
            return 0;
        }
        closeDevice(dev);
        out(QStringLiteral("DISCONNECTED"));
        return 0;
    }

    /* 已连：读标准 Battery Service 电量（失败 -1） */
    int battery = -1;
    try {
        GattServices services{nullptr};
        for (int ui = 0; ui < 2 && !services; ++ui) {
            try {
                GattDeviceServicesResult r = (ui == 0)
                        ? dev.GetGattServicesAsync().get()
                        : dev.GetGattServicesAsync(BluetoothCacheMode::Uncached).get();
                if (r && r.Services().Size() > 0)
                    services = r.Services();
            } catch (...) {
            }
        }
        if (services) {
            for (const GattDeviceService &svc : services) {
                if (guidKey(svc.Uuid()) != kBattSvcKey)
                    continue;
                GattChars chars{nullptr};
                for (int ui = 0; ui < 2 && !chars; ++ui) {
                    try {
                        GattCharacteristicsResult r = (ui == 0)
                                ? svc.GetCharacteristicsAsync().get()
                                : svc.GetCharacteristicsAsync(BluetoothCacheMode::Uncached).get();
                        if (r && r.Characteristics().Size() > 0)
                            chars = r.Characteristics();
                    } catch (...) {
                    }
                }
                if (!chars)
                    continue;
                for (const GattCharacteristic &ch : chars) {
                    if (guidKey(ch.Uuid()) != kBattCharKey)
                        continue;
                    try {
                        GattReadResult rr = ch.ReadValueAsync().get();
                        if (rr && rr.Status() == GattCommunicationStatus::Success && rr.Value()) {
                            DataReader rd = DataReader::FromBuffer(rr.Value());
                            const uint8_t val = rd.ReadByte();
                            if (val <= 100)
                                battery = int(val);
                        }
                    } catch (...) {
                    }
                    break;
                }
                break;
            }
        }
    } catch (...) {
    }
    closeDevice(dev);
    out(QStringLiteral("CONNECTED %1").arg(battery));
    return 0;
}

int runMonitor()
{
    initWinrtOnce();
    static const QHash<QString, int> stateMap = {
        {QStringLiteral("idle"), 0}, {QStringLiteral("busy"), 1}, {QStringLiteral("waiting"), 2},
        {QStringLiteral("done"), 3}, {QStringLiteral("error"), 4},
    };
    int last = -1;
    for (;;) {
        try {
            QFile f(stateFile());
            if (f.exists() && f.open(QIODevice::ReadOnly)) {
                const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
                const QString s = doc.object().value(QStringLiteral("state")).toString(QStringLiteral("idle"));
                const int code = stateMap.value(s, 0);
                if (code != last) {
                    const int r = writeLedAttempt(code);
                    if (r >= 0) {
                        out(r == 1 ? QStringLiteral("OK state=%1").arg(code)
                                   : QStringLiteral("ERROR: write failed"));
                        last = code;
                    }
                }
            }
        } catch (...) {
        }
        sleepMs(1000);
    }
}

int runServe()
{
    initWinrtOnce();
    g_serveStop.store(false);
    g_bleDev = nullptr;
    {
        QDir dir(QStringLiteral("."));
        const QStringList stale = dir.entryList(
            {QStringLiteral(".vibekey_ble_bridge.req"), QStringLiteral(".vibekey_ble_bridge.rsp"),
             QStringLiteral(".vibekey_ble_bridge.*.req"), QStringLiteral(".vibekey_ble_bridge.*.rsp")},
            QDir::Files);
        for (const QString &name : stale)
            QFile::remove(name);
    }

    std::mutex qMutex;
    std::condition_variable qCv;
    std::deque<QString> queue;
    bool qeof = false;

    std::thread reader([&]() {
        char buf[1024];
        while (fgets(buf, sizeof(buf), stdin)) {
            const QString line = QString::fromUtf8(buf).trimmed();
            /* 与旧脚本一致：exit 立刻置 stop（初始连接轮次间检查），不再读后续行 */
            if (line == QLatin1String("exit")) {
                g_serveStop.store(true);
                qCv.notify_one();
                break;
            }
            {
                std::lock_guard<std::mutex> lk(qMutex);
                queue.push_back(line);
            }
            qCv.notify_one();
        }
        {
            std::lock_guard<std::mutex> lk(qMutex);
            qeof = true;
        }
        qCv.notify_one();
    });
    reader.detach();

    LedLink link;
    for (int attempt = 1; attempt <= 3; ++attempt) {
        if (g_serveStop.load())
            break;
        err(QStringLiteral("DEBUG: serve connect attempt %1/3").arg(attempt));
        link = connectLedChar(&g_serveStop);
        if (link.valid())
            break;
        /* 失败间隔 2s（可被 exit 打断）；连接就绪前的其它命令直接丢弃（上层收到 READY 才发） */
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
        std::unique_lock<std::mutex> lk(qMutex);
        while (!g_serveStop.load()) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
                break;
            qCv.wait_for(lk, deadline - now, [&]() {
                return g_serveStop.load() || !queue.empty();
            });
            while (!queue.empty())
                queue.pop_front();   // 连接就绪前的命令直接丢弃（上层收到 READY 才发）
        }
    }

    if (!link.valid()) {
        if (g_serveStop.load()) {
            closeGlobalDev();
            return 0;
        }
        err(QStringLiteral("ERROR: LED service connect failed"));
        closeGlobalDev();
        return 1;
    }
    if (g_serveStop.load()) {
        closeGlobalDev();
        return 0;
    }
    out(QStringLiteral("READY"));

    auto handleLed = [&](int state) {
        QByteArray one;
        one.append(char(state & 0xFF));
        bool ok = writeCharLedStyle(link.led, one, QStringLiteral("write failed"));
        if (!ok) {
            link = LedLink{};
            closeGlobalDev();
            sleepMs(300);
            LedLink nl = connectLedChar(&g_serveStop);
            if (nl.valid()) {
                link = nl;
                ok = writeCharLedStyle(link.led, one, QStringLiteral("write failed"));
            }
        }
        out(ok ? QStringLiteral("OK state=%1").arg(state) : QStringLiteral("ERROR: write failed"));
    };

    auto handleRgb = [&](int idx, int en, int r, int g, int b, int bri) {
        GattCharacteristic target = link.cfg ? link.cfg : link.led;
        if (!target) {
            out(QStringLiteral("ERROR: no cfg char for rgb"));
            return;
        }
        const QByteArray frame = buildRgbCmdFrame(idx, en, r, g, b, bri);
        bool ok = writeCharLedStyle(target, frame, QStringLiteral("cfg write failed"), true /*preferNoResponse*/);
        if (!ok && link.cfg) {
            link = LedLink{};
            closeGlobalDev();
            sleepMs(300);
            LedLink nl = connectLedChar(&g_serveStop);
            if (nl.valid() && nl.cfg) {
                link = nl;
                ok = writeCharLedStyle(link.cfg, frame, QStringLiteral("cfg write failed"), true /*preferNoResponse*/);
            }
        }
        out(ok ? QStringLiteral("OK rgb") : QStringLiteral("ERROR: rgb write failed"));
    };

    auto handleClearAll = [&]() {
        /* 12-19 B 方案：CONF_CMD_RGB_CLEAR_ALL(0x07) 空 payload，固件一帧全灭三颗 */
        GattCharacteristic target = link.cfg ? link.cfg : link.led;
        if (!target) {
            out(QStringLiteral("ERROR: no cfg char for clearall"));
            return;
        }
        const QByteArray frame = native_cfg::buildConfFrame(
            native_cfg::CONF_CMD_RGB_CLEAR_ALL, 0, QByteArray());
        bool ok = writeCharLedStyle(target, frame, QStringLiteral("cfg write failed"), true /*preferNoResponse*/);
        if (!ok && link.cfg) {
            link = LedLink{};
            closeGlobalDev();
            sleepMs(300);
            LedLink nl = connectLedChar(&g_serveStop);
            if (nl.valid() && nl.cfg) {
                link = nl;
                ok = writeCharLedStyle(link.cfg, frame, QStringLiteral("cfg write failed"), true /*preferNoResponse*/);
            }
        }
        out(ok ? QStringLiteral("OK clearall") : QStringLiteral("ERROR: clearall write failed"));
    };

    /* 配置命令文件桥：config worker 不再自己开 GATT 客户端（那会逼 serve 退出、
     * 丢掉唯一的 BLE 链路，固件侧表现为 conn timeout 断连）。worker 写 .req，
     * serve 用已持有的 0xFF03/0xFF04 转发并把回包写到 .rsp。 */
    auto writeBridgeRsp = [&](const QString &rspPath, const QByteArray &content) {
        QSaveFile sf(rspPath);
        if (sf.open(QIODevice::WriteOnly)) {
            sf.write(content);
            sf.commit();
        }
    };
    auto processBridgeReq = [&]() {
        QDir dir(QStringLiteral("."));
        const QStringList reqs = dir.entryList(
            {QStringLiteral(".vibekey_ble_bridge.*.req")}, QDir::Files);
        for (const QString &reqName : reqs) {
            if (g_serveStop.load())
                return;
            QString rspName = reqName;
            rspName.replace(QStringLiteral(".req"), QStringLiteral(".rsp"));
            QByteArray hex;
            QFile rf(reqName);
            if (rf.open(QIODevice::ReadOnly)) {
                hex = rf.readAll().trimmed();
                rf.close();
            }
            QFile::remove(reqName);
            const QByteArray frame = QByteArray::fromHex(hex);
            if (frame.isEmpty()) {
                writeBridgeRsp(rspName, QByteArrayLiteral("err empty bridge request"));
                continue;
            }
            if (!link.cfg || !link.rx) {
                writeBridgeRsp(rspName, QByteArrayLiteral("err cfg/rx characteristic unavailable"));
                continue;
            }
            const auto t0 = std::chrono::steady_clock::now();
            QByteArray resp;
            bool got = false;
            /* 12-25: serve 连接空闲后(设备进 sniff)第一条 0xFF03 写即使 ATT ACK 成功，
             * 也可能收不到 0xFF04 notify；紧接着的第二条才恢复。配置命令本身幂等
             * (READ/INFO/WRITE/RESET/COPY/SETTINGS)，超时短重发一次即可，总耗时 < 6s。 */
            for (int attempt = 0; attempt < 2 && !got; ++attempt) {
                {
                    std::lock_guard<std::mutex> lk(g_srvRxMutex);
                    g_srvRxGot = false;
                    g_srvRxData.clear();
                }
                if (!writeCharLedStyle(link.cfg, frame, QStringLiteral("bridge cfg write failed"), true /*preferNoResponse*/)) {
                    err(QStringLiteral("WARN: bridge cfg write failed (attempt=%1)").arg(attempt + 1));
                    if (attempt == 0)
                        sleepMs(150);
                    continue;
                }
                std::unique_lock<std::mutex> lk(g_srvRxMutex);
                /* 活跃链路回包典型 15~150ms；空闲(设备 sniff)首帧已知会丢，
                 * 首等 900ms 就重发，第二次给足 2500ms，总等待上限 3.4s。 */
                const int waitMs = (attempt == 0) ? 900 : 2500;
                got = g_srvRxCond.wait_for(lk, std::chrono::milliseconds(waitMs),
                                           []() { return g_srvRxGot; });
                if (got)
                    resp = g_srvRxData;
                else if (attempt == 0)
                    err(QStringLiteral("DEBUG: bridge notify timeout, retry"));
            }
            const qint64 waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count();
            if (!got) {
                err(QStringLiteral("WARN: bridge notify timeout after %1ms").arg(waited));
                writeBridgeRsp(rspName, QByteArrayLiteral("err no notify response within 6000ms"));
                continue;
            }
            writeBridgeRsp(rspName, QByteArrayLiteral("ok ") + resp.toHex());
        }
    };

    int discStreak = 0;
    bool linkLost = false;
    while (!g_serveStop.load()) {
        processBridgeReq();
        QString cmd;
        bool haveCmd = false;
        {
            std::unique_lock<std::mutex> lk(qMutex);
            qCv.wait_for(lk, std::chrono::milliseconds(50), [&]() {
                return !queue.empty() || qeof || g_serveStop.load();
            });
            if (g_serveStop.load())
                break;
            if (!queue.empty()) {
                cmd = queue.front();
                queue.pop_front();
                haveCmd = true;
            } else if (qeof) {
                g_serveStop.store(true);
                break;
            }
        }
        if (haveCmd) {
            if (cmd == QLatin1String("exit")) {
                g_serveStop.store(true);
                break;
            }
            if (cmd == QLatin1String("clearall")) {
                handleClearAll();
            } else if (cmd.startsWith(QLatin1String("rgb "))) {
                const QStringList parts = cmd.split(QLatin1Char(' '), Qt::SkipEmptyParts);
                bool okAll = (parts.size() >= 7);
                int vals[6] = {0, 0, 0, 0, 0, 0};
                for (int i = 0; okAll && i < 6; ++i) {
                    bool ok = false;
                    vals[i] = parts.at(i + 1).toInt(&ok);
                    if (!ok)
                        okAll = false;
                }
                if (!okAll) {
                    out(QStringLiteral("ERROR: bad rgb args"));
                } else {
                    handleRgb(vals[0], vals[1], vals[2], vals[3], vals[4], vals[5]);
                }
            } else if (cmd.startsWith(QLatin1String("led "))) {
                const QStringList parts = cmd.split(QLatin1Char(' '), Qt::SkipEmptyParts);
                bool ok = false;
                int state = (parts.size() >= 2) ? parts.at(1).toInt(&ok) : 0;
                if (!ok) {
                    out(QStringLiteral("ERROR: bad state"));
                } else {
                    handleLed(state);
                }
            }
            continue;
        }

        /* 断连看门狗：连续 20 次(50ms×20≈1s) 非 CONNECTED 才上报 LOST。
         * 12-19: 避免空闲瞬时闪烁；改为 50ms 轮询以尽快响应配置文件桥请求。 */
        if (g_bleDev) {
            bool lost = false;
            try {
                if (g_bleDev) {
                    const BluetoothConnectionStatus st = g_bleDev.ConnectionStatus();
                    lost = (st != BluetoothConnectionStatus::Connected);
                }
            } catch (...) {
                lost = false;
            }
            if (lost) {
                ++discStreak;
                if (discStreak >= 20) {
                    out(QStringLiteral("LOST"));
                    linkLost = true;
                    g_serveStop.store(true);
                    break;
                }
            } else {
                discStreak = 0;
            }
        }
    }

    closeGlobalDev();
    out(QStringLiteral("BYE"));
    return linkLost ? 2 : 0;
}

} // namespace

namespace native_ble {

int runLed(const QStringList &args)
{
    if (args.isEmpty()) {
        out(QStringLiteral("Usage: ble_led_worker.py led|monitor|status [state]"));
        return 0;
    }
    const QString cmd = args.at(0);
    if (cmd == QLatin1String("serve"))
        return runServe();
    if (cmd == QLatin1String("status"))
        return runStatus();
    if (cmd == QLatin1String("monitor"))
        return runMonitor();
    if (cmd == QLatin1String("led")) {
        if (args.size() < 2)
            return 0;
        bool ok = false;
        const int state = args.at(1).toInt(&ok);
        if (!ok)
            return 1;
        initWinrtOnce();
        const int r = writeLedAttempt(state);
        if (r >= 0)
            out(r == 1 ? QStringLiteral("OK state=%1").arg(state) : QStringLiteral("ERROR: write failed"));
        return 0;   /* 与旧脚本一致：write 失败/连不上仍以 0 退出（结果看 stdout） */
    }
    if (cmd == QLatin1String("diag")) {
        err(QStringLiteral("ERROR: diag 未在原生 BLE worker 中实现（保留给 Python 版手工 IMU 诊断）"));
        return 1;
    }
    out(QStringLiteral("Usage: ble_led_worker.py led|monitor|status [state]"));
    return 0;
}

/* ===================== ble_config_worker 逻辑 ===================== */

namespace {

struct CfgLink {
    BluetoothLEDevice dev{nullptr};
    GattCharacteristic tx{nullptr};
    GattCharacteristic rx{nullptr};
    int mtu = 0;
    bool bridge = false;   /* true: 经 serve 文件桥转发 CONF 帧，不自己握 GATT */
    bool valid() const { return bridge || (static_cast<bool>(dev) && static_cast<bool>(tx) && static_cast<bool>(rx)); }
};

struct DeviceInfo {
    bool valid = false;
    QString model;
    QString version;
    int battery = 0;
    int slot = 0;
};

std::mutex g_rxMutex;
std::condition_variable g_rxCond;
QByteArray g_rxData;
bool g_rxGot = false;

/* 进程内 30s 地址缓存（与 Python 侧 _cached_addr 一致） */
quint64 g_cfgCachedAddr = 0;
double g_cfgCachedTs = 0.0;

DeviceInfo parseInfoResponse(const QByteArray &resp)
{
    DeviceInfo info;
    const QString text = QString::fromUtf8(resp).trimmed();
    const QStringList parts = text.split(QLatin1Char('|'));
    if (parts.size() < 4)
        return info;
    bool okBat = false, okSlot = false;
    const int bat = parts.at(2).trimmed().toInt(&okBat);
    const int slot = parts.at(3).trimmed().toInt(&okSlot);
    if (!okBat || !okSlot)
        return info;
    info.valid = true;
    info.model = parts.at(0);
    info.version = parts.at(1);
    info.battery = bat;
    info.slot = slot;
    return info;
}

CfgLink connectCfgChars(int maxAttempts = 10)
{
    CfgLink link;
    quint64 addr = 0;
    if (g_cfgCachedAddr && (monotonicNow() - g_cfgCachedTs) <= 30.0)
        addr = g_cfgCachedAddr;
    if (!addr) {
        addr = resolveVibeKeyAddress();
        g_cfgCachedAddr = addr;
        g_cfgCachedTs = monotonicNow();
    }
    if (!addr) {
        err(QStringLiteral("ERROR: VibeKey not found in paired devices"));
        return link;
    }

    BluetoothLEDevice dev = openDevice(addr);
    if (!dev) {
        err(QStringLiteral("ERROR: cannot open device from address %1").arg(QString::number(addr, 16)));
        return link;
    }

    GattCharacteristic tx{nullptr};
    GattCharacteristic rx{nullptr};
    int lastStatus = -1;
    int attemptsMade = 0;
    for (int attempt = 0; attempt < maxAttempts; ++attempt) {
        attemptsMade = attempt + 1;
        if (attempt == 1)
            sleepMs(1200);
        GattDeviceServicesResult result{nullptr};
        try {
            if (attempt < 2)
                result = dev.GetGattServicesAsync().get();
            else
                result = dev.GetGattServicesAsync(BluetoothCacheMode::Uncached).get();
        } catch (const winrt::hresult_error &e) {
            err(QStringLiteral("WARN: get_gatt_services_async failed (%1)").arg(exStr(e)));
            sleepMs(500);
            continue;
        } catch (...) {
            err(QStringLiteral("WARN: get_gatt_services_async failed"));
            sleepMs(500);
            continue;
        }
        if (!result || result.Services().Size() == 0) {
            sleepMs(500);
            continue;
        }
        for (const GattDeviceService &svc : result.Services()) {
            if (guidKey(svc.Uuid()) != kLedSvcKey)
                continue;
            GattChars chars{nullptr};
            for (int ui = 0; ui < 2 && !chars; ++ui) {
                try {
                    GattCharacteristicsResult cr = (ui == 0)
                            ? svc.GetCharacteristicsAsync().get()
                            : svc.GetCharacteristicsAsync(BluetoothCacheMode::Uncached).get();
                    if (cr) {
                        lastStatus = int(cr.Status());
                        if (cr.Characteristics().Size() > 0)
                            chars = cr.Characteristics();
                    }
                } catch (...) {
                }
            }
            if (!chars)
                continue;
            for (const GattCharacteristic &ch : chars) {
                const QString u = guidKey(ch.Uuid());
                if (u == kCfgTxKey)
                    tx = ch;
                else if (u == kCfgRxKey)
                    rx = ch;
            }
            if (tx && rx)
                break;
        }
        if (tx && rx)
            break;
        sleepMs(300);
    }
    Q_UNUSED(attemptsMade)
    if (!tx || !rx) {
        if (lastStatus == 3) {
            err(QStringLiteral("ERROR: 无法访问 BLE 配置服务（链路未加密或配对记录失效）；"
                               "请等待设备回连 BLE 后重试，仍失败则在 Windows 蓝牙设置中"
                               "删除 VibeKey-F3 后重新配对"));
        } else {
            err(QStringLiteral("ERROR: 未找到 BLE 配置服务（设备可能尚未回连 BLE 或已切到其他槽位；"
                               "tx=%1 rx=%2 status=%3）。请等待设备回连后重试")
                    .arg(tx ? QLatin1String("True") : QLatin1String("False"))
                    .arg(rx ? QLatin1String("True") : QLatin1String("False"))
                    .arg(lastStatus));
        }
        closeDevice(dev);
        return link;
    }

    int mtu = 0;
    try {
        GattSession session = GattSession::FromDeviceIdAsync(dev.BluetoothDeviceId()).get();
        if (session) {
            mtu = int(session.MaxPduSize());
            session.Close();
        }
    } catch (const winrt::hresult_error &e) {
        err(QStringLiteral("WARN: mtu probe failed: %1").arg(exStr(e)));
        mtu = 0;
    } catch (...) {
        mtu = 0;
    }
    err(QStringLiteral("DEBUG: cfg link up (mtu=%1)").arg(mtu));

    link.dev = dev;
    link.tx = tx;
    link.rx = rx;
    link.mtu = mtu;
    return link;
}

/* 写一条 CONF 命令帧并等待 notify 回包（每命令一帧，超时 6s）。空 = 失败/超时。 */
QByteArray doCmd(const CfgLink &link, const QByteArray &cmdBytes, int timeoutMs = 6000)
{
    if (link.bridge) {
        const QString id = QStringLiteral("%1_%2")
                .arg(QCoreApplication::applicationPid())
                .arg(QDateTime::currentMSecsSinceEpoch());
        const QString req = QStringLiteral(".vibekey_ble_bridge.%1.req").arg(id);
        const QString rsp = QStringLiteral(".vibekey_ble_bridge.%1.rsp").arg(id);
        QFile::remove(req);
        QFile::remove(rsp);
        QSaveFile sf(req);
        if (!sf.open(QIODevice::WriteOnly)) {
            err(QStringLiteral("ERROR: cannot write BLE bridge request"));
            return QByteArray();
        }
        sf.write(cmdBytes.toHex());
        if (!sf.commit()) {
            err(QStringLiteral("ERROR: cannot commit BLE bridge request"));
            return QByteArray();
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
            if (QFile::exists(rsp)) {
                QByteArray text;
                QFile f(rsp);
                if (f.open(QIODevice::ReadOnly)) {
                    text = f.readAll().trimmed();
                    f.close();
                }
                QFile::remove(rsp);
                QFile::remove(req);
                if (text.startsWith(QByteArrayLiteral("ok ")))
                    return QByteArray::fromHex(text.mid(3).trimmed());
                if (text.startsWith(QByteArrayLiteral("err ")))
                    err(QStringLiteral("ERROR: %1").arg(QString::fromUtf8(text.mid(4))));
                else
                    err(QStringLiteral("ERROR: bad bridge response"));
                return QByteArray();
            }
            sleepMs(15);
        }
        QFile::remove(req);
        QFile::remove(rsp);
        err(QStringLiteral("ERROR: no notify response within %1ms (bridge timeout)").arg(timeoutMs));
        return QByteArray();
    }
    {
        std::lock_guard<std::mutex> lk(g_rxMutex);
        g_rxGot = false;
        g_rxData.clear();
    }
    if (!writeCfgFrame(link.tx, cmdBytes))
        return QByteArray();
    std::unique_lock<std::mutex> lk(g_rxMutex);
    if (!g_rxCond.wait_for(lk, std::chrono::milliseconds(timeoutMs), []() { return g_rxGot; })) {
        err(QStringLiteral("ERROR: no notify response within %1ms (mtu=%2)").arg(timeoutMs).arg(link.mtu));
        return QByteArray();
    }
    return g_rxData;
}

DeviceInfo getDeviceInfo(const CfgLink &link)
{
    const QByteArray resp = doCmd(link, native_cfg::buildConfFrame(native_cfg::CONF_CMD_INFO, 0, QByteArray()));
    if (resp.isEmpty())
        return DeviceInfo();
    return parseInfoResponse(resp);
}

bool cmdRead(const CfgLink &link, int slot)
{
    const QByteArray resp = doCmd(link, native_cfg::buildConfFrame(native_cfg::CONF_CMD_READ, slot, QByteArray()));
    if (resp.isEmpty()) {
        err(QStringLiteral("ERROR: READ 回包未收到 —— 回包 324B 需固件 ATT MTU>=327 "
                           "(实测协商 mtu=%1)。请确认固件 proj.conf 含 CONFIG_BT_L2CAP_TX_MTU=340 "
                           "并删除固件 build 目录重新编译烧录").arg(link.mtu));
        return false;
    }
    QJsonObject cfg;
    QString perr;
    if (!native_cfg::parseReadResponse(resp, cfg, &perr)) {
        out(QStringLiteral("ERROR:") + perr);
        return false;
    }
    out(QString::fromUtf8(QJsonDocument(cfg).toJson(QJsonDocument::Compact)));
    out(QStringLiteral("DONE"));
    return true;
}

bool cmdWrite(const CfgLink &link, const QString &configPath, int slot)
{
    QFile f(configPath);
    if (!f.open(QIODevice::ReadOnly)) {
        out(QStringLiteral("ERROR:") + f.errorString());
        return false;
    }
    QJsonParseError jerr;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &jerr);
    f.close();
    if (jerr.error != QJsonParseError::NoError || !doc.isObject()) {
        out(QStringLiteral("ERROR:") + jerr.errorString());
        return false;
    }
    QByteArray payload;
    QString werr;
    if (!native_cfg::buildWritePayload(doc.object(), payload, &werr)) {
        out(QStringLiteral("ERROR:") + werr);
        return false;
    }
    const QByteArray resp = doCmd(link, native_cfg::buildConfFrame(native_cfg::CONF_CMD_WRITE, slot, payload));
    if (resp.isEmpty())
        return false;
    if (resp.size() >= 1 && quint8(resp.at(0)) == 0x00) {
        out(QStringLiteral("DONE"));
        return true;
    }
    out(QStringLiteral("ERROR:Device rejected config"));
    return false;
}

bool cmdCopy(const CfgLink &link, int srcSlot, int dstSlot)
{
    auto readSlot = [&](int s, QJsonObject *obj, QString *errOut) -> bool {
        const QByteArray resp = doCmd(link, native_cfg::buildConfFrame(native_cfg::CONF_CMD_READ, s, QByteArray()));
        if (resp.isEmpty()) {
            err(QStringLiteral("ERROR: READ 回包未收到 —— 回包需固件 ATT MTU>=327 (实测 mtu=%1)").arg(link.mtu));
            *errOut = QStringLiteral("no READ response for slot %1").arg(s + 1);
            return false;
        }
        return native_cfg::parseReadResponse(resp, *obj, errOut);
    };
    QJsonObject src, dst;
    QString perr;
    if (!readSlot(srcSlot, &src, &perr)) {
        out(QStringLiteral("ERROR:") + perr);
        return false;
    }
    if (srcSlot == dstSlot) {
        dst = src;
    } else if (!readSlot(dstSlot, &dst, &perr)) {
        out(QStringLiteral("ERROR:") + perr);
        return false;
    }
    QByteArray payload;
    if (!native_cfg::buildWritePayload(native_cfg::mergeSlotConfig(src, dst), payload, &perr)) {
        out(QStringLiteral("ERROR:") + perr);
        return false;
    }
    const QByteArray resp = doCmd(link, native_cfg::buildConfFrame(native_cfg::CONF_CMD_WRITE, dstSlot, payload));
    if (resp.isEmpty())
        return false;
    if (resp.size() >= 1 && quint8(resp.at(0)) == 0x00) {
        out(QStringLiteral("DONE"));
        return true;
    }
    out(QStringLiteral("ERROR:Device rejected config"));
    return false;
}

bool cmdReset(const CfgLink &link, int slot)
{
    const QByteArray resp = doCmd(link, native_cfg::buildConfFrame(native_cfg::CONF_CMD_RESET, slot, QByteArray()));
    if (resp.isEmpty())
        return false;
    if (resp.size() >= 1 && quint8(resp.at(0)) == 0x00) {
        out(QStringLiteral("DONE"));
        return true;
    }
    out(QStringLiteral("ERROR:Device rejected reset"));
    return false;
}

bool cmdRgb(const CfgLink &link, int keyIndex, int enabled, int r, int g, int b, int brightness)
{
    QByteArray payload;
    payload.append(char(keyIndex & 0xFF));
    payload.append(char(enabled & 0xFF));
    payload.append(char(r & 0xFF));
    payload.append(char(g & 0xFF));
    payload.append(char(b & 0xFF));
    payload.append(char(brightness & 0xFF));
    const QByteArray resp = doCmd(link, native_cfg::buildConfFrame(native_cfg::CONF_CMD_RGB_APPLY, 0, payload));
    if (resp.isEmpty()) {
        out(QStringLiteral("ERROR:no response from device (cmd not delivered?)"));
        return false;
    }
    if (resp.size() >= 1 && quint8(resp.at(0)) == 0x00) {
        const int eff = (resp.size() >= 2) ? int(quint8(resp.at(1))) : -1;
        out(QStringLiteral("DONE eff_bri=%1").arg(eff));
        return true;
    }
    out(QStringLiteral("ERROR:Device rejected RGB command (code=%1 len=%2)")
            .arg(int(quint8(resp.at(0)))).arg(resp.size()));
    return false;
}

/* 12-20: 设备级设置（USB 音频模式）经 BLE 0xFF03/0xFF04 通道。 */
bool cmdDevSettings(const CfgLink &link, int mode)
{
    QByteArray payload;
    if (mode >= 0)
        payload.append(char(mode & 0xFF));
    /* BLE serve 桥内部首轮等 900ms、超时后重发再等 2500ms（空闲 sniff 下第一帧写
     * 可能收不到 notify，第二帧才恢复），总耗时最长约 3.4s。这里必须覆盖完整重试
     * 窗口，原先 1500ms 会在 serve 第二次等待期间提前判超时，把可读的固件误判成旧固件。 */
    const QByteArray resp = doCmd(link, native_cfg::buildConfFrame(native_cfg::CONF_CMD_DEV_SETTINGS, 0, payload), 6000);
    if (resp.size() < 4 || quint8(resp.at(0)) < 1) {
        out(QStringLiteral("USB_AUDIO_UNSUPPORTED"));
        if (resp.isEmpty())
            err(QStringLiteral("ERROR:USB audio settings command no response (old firmware?)"));
        else
            err(QStringLiteral("ERROR:Unexpected USB audio settings reply (len=%1)").arg(resp.size()));
        return false;
    }
    out(QStringLiteral("USB_AUDIO %1 %2 %3 %4")
            .arg(int(quint8(resp.at(0))))
            .arg(int(quint8(resp.at(1))))
            .arg(int(quint8(resp.at(2))))
            .arg(int(quint8(resp.at(3)))));
    return true;
}

/* 12-28: 空中鼠标陀螺仪校准（0x0B），经 BLE 0xFF03/0xFF04 通道。
 * 输出协议与 USB 原生 worker 一致：GYRO_CAL <result> <state> <stroke> <profile> <valid> <mode> <last> */
bool cmdAirCal(const CfgLink &link, const QString &opName)
{
    bool watch = false;
    int op = -1;
    if (opName == QLatin1String("status")) op = 0;
    else if (opName == QLatin1String("run")) watch = true;
    else if (opName == QLatin1String("abort")) op = 2;
    else if (opName == QLatin1String("clear")) op = 3;
    else {
        out(QStringLiteral("ERROR:bad aircal op (expect run|status|abort|clear)"));
        return false;
    }

    auto exchange = [&](int o) -> QByteArray {
        QByteArray payload;
        payload.append(char(o & 0xFF));
        return doCmd(link, native_cfg::buildConfFrame(native_cfg::CONF_CMD_AIR_CAL, 0, payload), 6000);
    };
    auto printStatus = [&](const QByteArray &resp) {
        out(QStringLiteral("GYRO_CAL %1 %2 %3 %4 %5 %6 %7")
                .arg(int(quint8(resp.at(0))))
                .arg(int(quint8(resp.at(1))))
                .arg(int(quint8(resp.at(2))))
                .arg(int(quint8(resp.at(3))))
                .arg(int(quint8(resp.at(4))))
                .arg(int(quint8(resp.at(5))))
                .arg(int(quint8(resp.at(6)))));
    };

    if (watch) {
        QByteArray resp = exchange(1);
        if (resp.size() < 8) {
            out(QStringLiteral("GYRO_CAL_UNSUPPORTED"));
            if (resp.isEmpty())
                err(QStringLiteral("ERROR:air calibration command no response (old firmware?)"));
            else
                err(QStringLiteral("ERROR:Unexpected air calibration reply (len=%1)").arg(resp.size()));
            return false;
        }
        printStatus(resp);
        if (quint8(resp.at(0)) == 1) {
            out(QStringLiteral("ERROR:IMU init failed"));
            return false;
        }
        QElapsedTimer t;
        t.start();
        while (quint8(resp.at(1)) != 0 && t.elapsed() < 60000) {
            sleepMs(300);
            resp = exchange(0);
            if (resp.size() < 8)
                continue;
            printStatus(resp);
        }
        return true;
    }

    const QByteArray resp = exchange(op);
    if (resp.size() < 8) {
        out(QStringLiteral("GYRO_CAL_UNSUPPORTED"));
        if (resp.isEmpty())
            err(QStringLiteral("ERROR:air calibration command no response (old firmware?)"));
        else
            err(QStringLiteral("ERROR:Unexpected air calibration reply (len=%1)").arg(resp.size()));
        return false;
    }
    printStatus(resp);
    return quint8(resp.at(0)) == 0 || quint8(resp.at(0)) == 2;
}

/* ===================== ble OTA (GATT 0xFF10 服务) 逻辑 =====================
 * 协议与 tools/ble_ota_test.py 一致（见 Firmware/src/ble_ota_service.h）:
 *   0xFF11 (WRITE_REQ + notify): START [0x01][u32 body_size][u32 crc32] / ABORT [0x02]
 *   0xFF12 (WRITE_COMMAND):      [u32 offset][payload]  (固件流 = body + 末 4B CRC32 小端)
 *   设备 notify: ACK(0x81) / CREDIT(0x82) / RESYNC(0x83) / DONE(0x84) / ERROR(0x8F)
 * 信用窗口: 仅发送 offset < window_end(acked + 64KB); 64KB 在途，设备每落盘一块回 CREDIT。 */

const QString kOtaSvcKey  = QStringLiteral("0000ff1000001000800000805f9b34fb");
const QString kOtaCtrlKey = QStringLiteral("0000ff1100001000800000805f9b34fb");
const QString kOtaDataKey = QStringLiteral("0000ff1200001000800000805f9b34fb");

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
quint16 otaLe16(const QByteArray &b, int off)
{
    return quint16(quint8(b.at(off))) | (quint16(quint8(b.at(off + 1))) << 8);
}
quint32 otaLe32(const QByteArray &b, int off)
{
    return quint32(quint8(b.at(off)))
         | (quint32(quint8(b.at(off + 1))) << 8)
         | (quint32(quint8(b.at(off + 2))) << 16)
         | (quint32(quint8(b.at(off + 3))) << 24);
}
quint32 otaCrc32(const QByteArray &data)
{
    static quint32 table[256];
    static bool inited = false;
    if (!inited) {
        for (quint32 i = 0; i < 256; ++i) {
            quint32 c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        inited = true;
    }
    quint32 c = 0xFFFFFFFFu;
    const uchar *p = reinterpret_cast<const uchar *>(data.constData());
    for (int i = 0; i < data.size(); ++i)
        c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}
bool otaValidFwImage(const QByteArray &fw)
{
    if (fw.size() < 8)
        return false;
    const quint32 sp = otaLe32(fw, 0);
    const quint32 reset = otaLe32(fw, 4);
    if (!(sp >= 0x20000000u && sp <= 0x30000000u))
        return false;
    const quint32 rst = reset & ~1u;
    return rst >= 0x12000000u && rst <= 0x13FFFFFFu;
}
QString otaErrName(int code)
{
    switch (code) {
    case 0x01: return QStringLiteral("设备忙(可能正在 USB 升级或会话未结束)");
    case 0x02: return QStringLiteral("固件大小非法");
    case 0x03: return QStringLiteral("设备电量过低(需 >=20%)");
    case 0x04: return QStringLiteral("链路未加密");
    case 0x05: return QStringLiteral("设备 flash 擦写失败");
    case 0x06: return QStringLiteral("CRC 校验失败");
    case 0x07: return QStringLiteral("固件型号不匹配");
    case 0x08: return QStringLiteral("设备空闲超时，会话已回收");
    case 0x09: return QStringLiteral("蓝牙 ATT MTU 过小");
    case 0x0A: return QStringLiteral("数据流协议错误");
    default: return QStringLiteral("错误码 0x%1").arg(code, 2, 16, QLatin1Char('0'));
    }
}

struct OtaBleLink {
    BluetoothLEDevice dev{nullptr};
    GattCharacteristic ctrl{nullptr};
    GattCharacteristic data{nullptr};
    int mtu = 0;
    bool valid() const { return static_cast<bool>(dev) && static_cast<bool>(ctrl) && static_cast<bool>(data); }
};

std::mutex g_otaMutex;
std::condition_variable g_otaCond;
std::deque<QByteArray> g_otaEvents;
winrt::event_token g_otaCtrlToken{};
bool g_otaCtrlSubscribed = false;

/* 打开 0xFF10 服务并定位 0xFF11(ctrl) / 0xFF12(data) */
OtaBleLink connectOtaChars()
{
    OtaBleLink link;
    const quint64 addr = resolveVibeKeyAddress();
    if (!addr) {
        out(QStringLiteral("ERROR:未找到已配对的 VibeKey 蓝牙设备（请先在 Windows 蓝牙设置中连接 VibeKey-F3）"));
        return link;
    }
    BluetoothLEDevice dev = openDevice(addr);
    if (!dev) {
        out(QStringLiteral("ERROR:无法打开蓝牙设备 (%1)").arg(QString::number(addr, 16)));
        return link;
    }
    GattCharacteristic ctrl{nullptr};
    GattCharacteristic data{nullptr};
    for (int attempt = 0; attempt < 10 && (!ctrl || !data); ++attempt) {
        if (attempt == 1)
            sleepMs(1200);
        GattDeviceServicesResult result{nullptr};
        try {
            result = (attempt < 2)
                    ? dev.GetGattServicesAsync().get()
                    : dev.GetGattServicesAsync(BluetoothCacheMode::Uncached).get();
        } catch (const winrt::hresult_error &e) {
            err(QStringLiteral("WARN: get_gatt_services_async failed (%1)").arg(exStr(e)));
            sleepMs(400);
            continue;
        } catch (...) {
            sleepMs(400);
            continue;
        }
        if (!result || result.Services().Size() == 0) {
            sleepMs(400);
            continue;
        }
        for (const GattDeviceService &svc : result.Services()) {
            if (guidKey(svc.Uuid()) != kOtaSvcKey)
                continue;
            GattChars chars{nullptr};
            for (int ui = 0; ui < 2 && !chars; ++ui) {
                try {
                    GattCharacteristicsResult cr = (ui == 0)
                            ? svc.GetCharacteristicsAsync().get()
                            : svc.GetCharacteristicsAsync(BluetoothCacheMode::Uncached).get();
                    if (cr && cr.Characteristics().Size() > 0)
                        chars = cr.Characteristics();
                } catch (...) {
                }
            }
            if (!chars)
                continue;
            for (const GattCharacteristic &ch : chars) {
                const QString u = guidKey(ch.Uuid());
                if (u == kOtaCtrlKey)
                    ctrl = ch;
                else if (u == kOtaDataKey)
                    data = ch;
            }
            if (ctrl && data)
                break;
        }
        if (!ctrl || !data)
            sleepMs(300);
    }
    if (!ctrl || !data) {
        out(QStringLiteral("ERROR:未找到蓝牙 OTA 服务 0xFF10（设备固件需 >=1.4.7 且蓝牙已连接）"));
        closeDevice(dev);
        return link;
    }
    int mtu = 0;
    try {
        GattSession session = GattSession::FromDeviceIdAsync(dev.BluetoothDeviceId()).get();
        if (session) {
            mtu = int(session.MaxPduSize());
            session.Close();
        }
    } catch (...) {
        mtu = 0;
    }
    link.dev = dev;
    link.ctrl = ctrl;
    link.data = data;
    link.mtu = mtu;
    return link;
}

bool subscribeOtaCtrl(OtaBleLink &lnk)
{
    auto handler = [](const GattCharacteristic &, const GattValueChangedEventArgs &evArgs) {
        try {
            IBuffer buf = evArgs.CharacteristicValue();
            if (!buf)
                return;
            DataReader rd = DataReader::FromBuffer(buf);
            const uint32_t len = buf.Length();
            std::vector<uint8_t> bytes(len);
            if (len > 0)
                rd.ReadBytes(winrt::array_view<uint8_t>(bytes.data(), bytes.size()));
            {
                std::lock_guard<std::mutex> lk(g_otaMutex);
                g_otaEvents.emplace_back(reinterpret_cast<const char *>(bytes.data()), int(bytes.size()));
            }
            g_otaCond.notify_all();
        } catch (...) {
        }
    };
    bool handlerOk = false;
    bool cccdOk = false;
    try {
        g_otaCtrlToken = lnk.ctrl.ValueChanged(handler);
        g_otaCtrlSubscribed = true;
        handlerOk = true;
    } catch (const winrt::hresult_error &e) {
        err(QStringLiteral("WARN: register ota notify handler failed: %1").arg(exStr(e)));
    }
    try {
        cccdOk = lnk.ctrl.WriteClientCharacteristicConfigurationDescriptorAsync(
                     GattClientCharacteristicConfigurationDescriptorValue::Notify).get()
                 == GattCommunicationStatus::Success;
    } catch (const winrt::hresult_error &e) {
        err(QStringLiteral("WARN: enable ota notify failed: %1").arg(exStr(e)));
    } catch (...) {
    }
    if (!handlerOk || !cccdOk) {
        if (g_otaCtrlSubscribed) {
            try { lnk.ctrl.ValueChanged(g_otaCtrlToken); } catch (...) {
            }
            g_otaCtrlSubscribed = false;
        }
        return false;
    }
    return true;
}

void unsubscribeOtaCtrl(OtaBleLink &lnk)
{
    if (g_otaCtrlSubscribed && lnk.ctrl) {
        try { lnk.ctrl.ValueChanged(g_otaCtrlToken); } catch (...) {
        }
    }
    g_otaCtrlSubscribed = false;
    std::lock_guard<std::mutex> lk(g_otaMutex);
    g_otaEvents.clear();
}

bool waitOtaEvent(QByteArray *ev, int timeoutMs)
{
    std::unique_lock<std::mutex> lk(g_otaMutex);
    if (!g_otaCond.wait_for(lk, std::chrono::milliseconds(timeoutMs), []() { return !g_otaEvents.empty(); }))
        return false;
    *ev = g_otaEvents.front();
    g_otaEvents.pop_front();
    return true;
}

bool popOtaEvent(QByteArray *ev)
{
    std::lock_guard<std::mutex> lk(g_otaMutex);
    if (g_otaEvents.empty())
        return false;
    *ev = g_otaEvents.front();
    g_otaEvents.pop_front();
    return true;
}

/* 经 0xFF03/0xFF04 读一次设备 INFO 版本串（蓝牙 OTA 升级前后比对用）。 */
bool bleReadInfoVersion(QString *versionOut, int cfgAttempts = 10)
{
    CfgLink lnk = connectCfgChars(cfgAttempts);
    if (!lnk.valid())
        return false;
    bool subscribed = false;
    winrt::event_token tok{};
    auto handler = [](const GattCharacteristic &, const GattValueChangedEventArgs &evArgs) {
        try {
            IBuffer buf = evArgs.CharacteristicValue();
            if (!buf)
                return;
            DataReader rd = DataReader::FromBuffer(buf);
            const uint32_t len = buf.Length();
            std::vector<uint8_t> bytes(len);
            if (len > 0)
                rd.ReadBytes(winrt::array_view<uint8_t>(bytes.data(), bytes.size()));
            {
                std::lock_guard<std::mutex> lk(g_rxMutex);
                g_rxData = QByteArray(reinterpret_cast<const char *>(bytes.data()), int(bytes.size()));
                g_rxGot = true;
            }
            g_rxCond.notify_all();
        } catch (...) {
        }
    };
    bool subOk = false;
    try {
        tok = lnk.rx.ValueChanged(handler);
        subscribed = true;
        subOk = lnk.rx.WriteClientCharacteristicConfigurationDescriptorAsync(
                    GattClientCharacteristicConfigurationDescriptorValue::Notify).get()
                == GattCommunicationStatus::Success;
    } catch (...) {
        subOk = false;
    }
    bool got = false;
    if (subOk) {
        const DeviceInfo info = getDeviceInfo(lnk);
        if (info.valid) {
            got = true;
            if (versionOut)
                *versionOut = info.version;
        }
    }
    try {
        if (subscribed)
            lnk.rx.ValueChanged(tok);
    } catch (...) {
    }
    closeDevice(lnk.dev);
    return got;
}

int otaBleUpgrade(const QString &firmwarePath)
{
    QFile fwFile(firmwarePath);
    if (!fwFile.open(QIODevice::ReadOnly)) {
        out(QStringLiteral("ERROR:无法读取固件文件: ") + fwFile.errorString());
        return 1;
    }
    const QByteArray fwData = fwFile.readAll();
    fwFile.close();
    const qint64 totalSize = fwData.size();
    out(QStringLiteral("SIZE:%1").arg(totalSize));

    const qint64 OTA_REGION_LIMIT = 0x12C00000LL - 0x12680000LL;
    if (totalSize + 8 + 4 > OTA_REGION_LIMIT) {
        out(QStringLiteral("ERROR:固件过大 (%1 字节) 超过 OTA 分区上限 %2 字节")
                .arg(totalSize).arg(OTA_REGION_LIMIT));
        return 3;
    }
    if (!otaValidFwImage(fwData)) {
        out(QStringLiteral("ERROR:所选文件不是有效的固件镜像(向量表校验失败)，请选择正确的 .bin 固件"));
        return 5;
    }
    if (!fwData.contains(QByteArrayLiteral("VIBEKEYF3-FWIMG-7F3A9C21"))) {
        out(QStringLiteral("ERROR:固件文件不含本设备型号标识，可能不是 VibeKey-F3 固件"));
        return 4;
    }

    initWinrtOnce();
    sleepMs(200);

    /* 升级前读当前版本（失败跳过版本比对） */
    QString oldVersion;
    bool haveOld = false;
    {
        QString v;
        if (bleReadInfoVersion(&v)) {
            oldVersion = v;
            haveOld = true;
        } else {
            out(QStringLiteral("STATUS:升级前读取设备版本失败(将跳过版本比对)"));
        }
    }

    OtaBleLink link = connectOtaChars();
    if (!link.valid())
        return 1;
    if (link.mtu > 0 && link.mtu < 247) {
        out(QStringLiteral("ERROR:蓝牙 ATT MTU=%1 过小(需 >=247)，无法蓝牙升级").arg(link.mtu));
        closeDevice(link.dev);
        return 1;
    }
    if (!subscribeOtaCtrl(link)) {
        out(QStringLiteral("ERROR:无法订阅蓝牙 OTA 控制通知(0xFF11 CCCD 写入失败)"));
        closeDevice(link.dev);
        return 1;
    }
    err(QStringLiteral("DEBUG: ble ota link up (mtu=%1)").arg(link.mtu));

    QByteArray stream = fwData;
    const quint32 fwCrc = otaCrc32(fwData);
    putLe32(stream, fwCrc);
    const int total = stream.size();

    /* ---- START ---- */
    {
        QByteArray f;
        f.append(char(0x01));
        putLe32(f, quint32(totalSize));
        putLe32(f, fwCrc);
        bool wok = false;
        try { wok = writeCharWithOpt(link.ctrl, f, WriteOpt::WithResponse); } catch (...) { wok = false; }
        if (!wok) {
            out(QStringLiteral("ERROR:蓝牙 START 命令写入失败"));
            unsubscribeOtaCtrl(link);
            closeDevice(link.dev);
            return 1;
        }
    }
    quint32 windowEnd = 0;
    int chunk = 0;
    bool gotAck = false;
    QString startErr;
    {
        QElapsedTimer t;
        t.start();
        while (t.elapsed() < 6000) {
            QByteArray ev;
            if (!waitOtaEvent(&ev, 200) || ev.isEmpty())
                continue;
            const quint8 type = quint8(ev.at(0));
            if (type == 0x81 && ev.size() >= 12) {
                const int st = int(quint8(ev.at(1)));
                if (st != 0) {
                    startErr = QStringLiteral("START 被拒绝: ") + otaErrName(st);
                    break;
                }
                windowEnd = otaLe32(ev, 6);
                chunk = int(otaLe16(ev, 10));
                gotAck = true;
                break;
            }
            if (type == 0x8F && ev.size() >= 2) {
                startErr = QStringLiteral("START 被拒绝: ") + otaErrName(int(quint8(ev.at(1))));
                break;
            }
        }
    }
    if (!gotAck) {
        out(QStringLiteral("ERROR:") + (startErr.isEmpty()
                ? QStringLiteral("6 秒内没收到 START 的 ACK/ERROR(请确认蓝牙链路已配对加密且设备已连接)")
                : startErr));
        unsubscribeOtaCtrl(link);
        closeDevice(link.dev);
        return 1;
    }
    chunk &= ~3;
    if (chunk < 4)
        chunk = 4;
    err(QStringLiteral("DEBUG: ble ota start window=%1 chunk=%2").arg(windowEnd).arg(chunk));

    /* ---- 数据推送主循环 ---- */
    int off = 0;
    bool doneGot = false;
    int doneStatus = -1;
    bool failErr = false;
    QString failMsg;
    auto handleEvent = [&](const QByteArray &ev) {
        if (ev.isEmpty() || failErr)
            return;
        const quint8 type = quint8(ev.at(0));
        if (type == 0x82 && ev.size() >= 10) {
            windowEnd = otaLe32(ev, 5);
            const quint8 st = quint8(ev.at(9));
            if (st == 0 && off < total) {
                failErr = true;
                failMsg = QStringLiteral("设备会话已结束(蓝牙 OTA 被设备终止)");
            }
        } else if (type == 0x83 && ev.size() >= 5) {
            const quint32 expect = otaLe32(ev, 1);
            if (int(expect) < off)
                off = int(expect);
        } else if (type == 0x84 && ev.size() >= 2) {
            doneGot = true;
            doneStatus = int(quint8(ev.at(1)));
        } else if (type == 0x8F && ev.size() >= 2) {
            failErr = true;
            failMsg = QStringLiteral("设备报错: ") + otaErrName(int(quint8(ev.at(1))));
        }
    };

    QElapsedTimer t0;
    t0.start();
    double lastPrint = -1.0;
    QElapsedTimer stall;
    stall.start();
    while (!doneGot && !failErr) {
        while (off < total && off < int(windowEnd) && !failErr) {
            const int plen = qMin(chunk, qMin(total - off, int(windowEnd) - off));
            if (plen <= 0)
                break;
            QByteArray frame;
            frame.reserve(4 + plen);
            putLe32(frame, quint32(off));
            frame.append(stream.constData() + off, plen);
            bool wok = false;
            try { wok = writeCharWithOpt(link.data, frame, WriteOpt::WithoutResponse); } catch (...) { wok = false; }
            if (!wok) {
                failErr = true;
                failMsg = QStringLiteral("蓝牙数据写入失败 (off=%1/%2)").arg(off).arg(total);
                break;
            }
            off += plen;
            stall.restart();
            QByteArray ev;
            while (popOtaEvent(&ev))
                handleEvent(ev);
            const double el = t0.elapsed() / 1000.0;
            if (el - lastPrint >= 0.5 || off >= total) {
                lastPrint = el;
                out(QStringLiteral("PROGRESS:%1").arg(int(qint64(off) * 100 / total)));
            }
        }
        if (failErr || doneGot)
            break;
        QByteArray ev;
        if (waitOtaEvent(&ev, 500)) {
            handleEvent(ev);
        } else {
            while (popOtaEvent(&ev))
                handleEvent(ev);
            if (!doneGot && !failErr && stall.elapsed() > 30000) {
                failErr = true;
                failMsg = QStringLiteral("蓝牙 OTA 长时间无进展(30 秒)，已中止");
            }
        }
    }

    unsubscribeOtaCtrl(link);
    closeDevice(link.dev);

    if (failErr) {
        out(QStringLiteral("ERROR:") + failMsg);
        return 1;
    }
    if (!doneGot || doneStatus != 0) {
        out(QStringLiteral("ERROR:设备校验失败(DONE status=%1)，固件未生效").arg(doneStatus));
        return 1;
    }
    out(QStringLiteral("STATUS:固件已发送(含CRC), 等待设备重启..."));
    sleepMs(500);

    /* ---- 验证: 等设备重启后重新连接读 INFO ---- */
    out(QStringLiteral("STATUS:验证设备是否重新上线..."));
    QString newVersion;
    bool gotNew = false;
    {
        QElapsedTimer vt;
        vt.start();
        while (vt.elapsed() < 60000) {
            sleepMs(600);
            QString v;
            if (bleReadInfoVersion(&v, 2)) {
                newVersion = v;
                gotNew = true;
                break;
            }
        }
    }
    if (!gotNew) {
        out(QStringLiteral("VERIFY_FAIL"));
        return 2;
    }
    out(QStringLiteral("VERIFY_OK:") + newVersion);
    if (haveOld && oldVersion == newVersion)
        out(QStringLiteral("VERIFY_WARN_SAME_VERSION"));
    out(QStringLiteral("DONE"));
    return 0;
}

} // namespace

int runConfig(const QStringList &args)
{
    if (args.isEmpty()) {
        out(QStringLiteral("ERROR:Usage: ble_config_worker.py read|write|reset|copy|rgb [args...] [slot]"));
        return 1;
    }
    const QString cmd = args.at(0);
    if (cmd == QLatin1String("settings") || cmd == QLatin1String("set-usb-audio")) {
        if (cmd == QLatin1String("set-usb-audio") &&
            (args.size() < 2 || (args.at(1) != QLatin1String("0") && args.at(1) != QLatin1String("1")))) {
            out(QStringLiteral("ERROR:bad usb audio mode (expect 0 or 1)"));
            return 1;
        }
    } else if (cmd == QLatin1String("write")) {
        if (args.size() < 2) {
            out(QStringLiteral("ERROR:Usage: ble_config_worker.py write <config.json> [slot]"));
            return 1;
        }
    } else if (cmd == QLatin1String("rgb")) {
        if (args.size() < 7) {
            out(QStringLiteral("ERROR:Usage: ble_config_worker.py rgb <key> <on> <r> <g> <b> <bri>"));
            return 1;
        }
    } else if (cmd == QLatin1String("aircal")) {
        if (args.size() < 2 ||
            (args.at(1) != QLatin1String("run") && args.at(1) != QLatin1String("status") &&
             args.at(1) != QLatin1String("abort") && args.at(1) != QLatin1String("clear"))) {
            out(QStringLiteral("ERROR:Usage: ble_config_worker.py aircal run|status|abort|clear"));
            return 1;
        }
    } else if (cmd == QLatin1String("copy")) {
        if (args.size() < 3) {
            out(QStringLiteral("ERROR:Usage: ble_config_worker.py copy <src_slot> <dst_slot>"));
            return 1;
        }
    } else if (cmd != QLatin1String("read") && cmd != QLatin1String("reset")) {
        out(QStringLiteral("ERROR:Unknown command: %1").arg(cmd));
        return 1;
    }

    /* slot_arg / config_path 规则与旧脚本一致 */
    QString slotArg;
    bool hasSlotArg = false;
    QString configPath;
    if (cmd == QLatin1String("write")) {
        configPath = args.at(1);
        if (args.size() >= 3) {
            slotArg = args.at(2);
            hasSlotArg = true;
        }
    } else if (cmd != QLatin1String("rgb") && cmd != QLatin1String("copy") &&
               cmd != QLatin1String("settings") && cmd != QLatin1String("set-usb-audio") &&
               cmd != QLatin1String("aircal")) {
        if (args.size() >= 2) {
            slotArg = args.at(1);
            hasSlotArg = true;
        }
    }

    initWinrtOnce();
    sleepMs(300);

    /* 12-25: 常驻 serve 已握链路时，由它复用 0xFF03/0xFF04 转发配置帧，
     * worker 不再自己连 GATT（避免停 serve 导致设备 BLE 超时断连）。 */
    const bool useBridge = qEnvironmentVariableIntValue("VIBEKEY_BLE_BRIDGE") == 1;
    CfgLink link;
    if (useBridge) {
        link.bridge = true;
        err(QStringLiteral("DEBUG: cfg via serve bridge"));
    } else {
        link = connectCfgChars();
        if (!link.valid())
            return 1;
    }

    /* 订阅 0xFF04 notify（文件桥模式由 serve 负责订阅） */
    winrt::event_token rxToken{};
    bool rxSubscribed = false;
    auto handler = [](const GattCharacteristic &, const GattValueChangedEventArgs &evArgs) {
        try {
            IBuffer buf = evArgs.CharacteristicValue();
            if (!buf)
                return;
            DataReader rd = DataReader::FromBuffer(buf);
            const uint32_t len = buf.Length();
            std::vector<uint8_t> bytes(len);
            if (len > 0)
                rd.ReadBytes(winrt::array_view<uint8_t>(bytes.data(), bytes.size()));
            {
                std::lock_guard<std::mutex> lk(g_rxMutex);
                g_rxData = QByteArray(reinterpret_cast<const char *>(bytes.data()), int(bytes.size()));
                g_rxGot = true;
            }
            g_rxCond.notify_all();
        } catch (...) {
        }
    };
    auto subscribeNotify = [&](CfgLink &lnk, QString *why) -> bool {
        bool handlerOk = false;
        bool cccdOk = false;
        try {
            rxToken = lnk.rx.ValueChanged(handler);
            rxSubscribed = true;
            handlerOk = true;
        } catch (const winrt::hresult_error &e) {
            err(QStringLiteral("WARN: register notify handler failed: %1").arg(exStr(e)));
            if (why) *why = QStringLiteral("注册通知回调失败（%1）").arg(exStr(e));
        }
        try {
            const GattCommunicationStatus st =
                lnk.rx.WriteClientCharacteristicConfigurationDescriptorAsync(
                    GattClientCharacteristicConfigurationDescriptorValue::Notify).get();
            if (st == GattCommunicationStatus::Success) {
                cccdOk = true;
            } else {
                err(QStringLiteral("WARN: enable notify failed: status=%1").arg(int(st)));
                if (why) {
                    switch (st) {
                    case GattCommunicationStatus::Unreachable:
                        *why = QStringLiteral("蓝牙 GATT 不可达，设备可能尚未回连 BLE 或已切到其他槽位");
                        break;
                    case GattCommunicationStatus::ProtocolError:
                        *why = QStringLiteral("GATT 协议错误，设备可能尚未完成配对/加密");
                        break;
                    case GattCommunicationStatus::AccessDenied:
                        *why = QStringLiteral("系统拒绝访问，BLE 链路未加密或配对记录失效");
                        break;
                    default:
                        *why = QStringLiteral("订阅通知失败（状态码 %1）").arg(int(st));
                        break;
                    }
                }
            }
        } catch (const winrt::hresult_error &e) {
            err(QStringLiteral("WARN: enable notify failed: %1 (0x%2)")
                    .arg(exStr(e), QString::number(quint32(e.code()), 16).rightJustified(8, QLatin1Char('0'))));
            if (why) {
                *why = QStringLiteral("订阅通知被系统拒绝（0x%1），BLE 链路可能未就绪或配对失效")
                        .arg(QString::number(quint32(e.code()), 16).rightJustified(8, QLatin1Char('0')));
            }
        } catch (...) {
            err(QStringLiteral("WARN: enable notify failed: unknown error"));
            if (why) *why = QStringLiteral("订阅通知失败（未知错误）");
        }
        if (!handlerOk || !cccdOk) {
            if (rxSubscribed) {
                try { lnk.rx.ValueChanged(rxToken); } catch (...) {
                }
                rxSubscribed = false;
            }
            return false;
        }
        return true;
    };

    /* CCCD 写入失败可能来自 BLE 尚未回连、链路未加密、绑定失效或固件权限；
     * 直接把具体原因透出，不再一律提示“重烧固件”。 */
    QString notifyReason;
    if (!useBridge && !subscribeNotify(link, &notifyReason)) {
        err(QStringLiteral("ERROR: BLE 配置通道不可用：%1。请确认设备已切回当前槽位并等待 BLE 回连后重试；"
                           "若仍失败，可在 Windows 蓝牙设置中删除 VibeKey-F3 后重新配对")
                .arg(notifyReason));
        closeDevice(link.dev);
        return 1;
    }

    bool ok = false;
    bool badArgs = false;

    int slotVal = 0xFF;
    const bool isDevSettings = (cmd == QLatin1String("settings") || cmd == QLatin1String("set-usb-audio"));
    const bool isAirCal = (cmd == QLatin1String("aircal"));
    if (!isDevSettings && !isAirCal && cmd != QLatin1String("rgb") && cmd != QLatin1String("copy")) {
        bool okInt = false;
        const int v = hasSlotArg ? slotArg.toInt(&okInt) : 255;
        slotVal = (hasSlotArg && okInt) ? v : 0xFF;
    }
    /* 0~2 = 蓝牙1~3，3 = USB 独立槽；只有 0xFF(未指定)才需要先 INFO 查激活槽。
     * 此前只认 <=2，USB 槽(3)会落进自动读分支，被 INFO 的 SLOT 覆盖回蓝牙槽。 */
    const bool explicitSlot = (slotVal >= 0 && slotVal <= 3);

    DeviceInfo info;
    if (!isDevSettings && !isAirCal && cmd != QLatin1String("rgb") && cmd != QLatin1String("copy") && !explicitSlot) {
        info = getDeviceInfo(link);
        if (info.valid && !info.version.isEmpty())
            out(QStringLiteral("VERSION ") + info.version);
    } else if (explicitSlot) {
        err(QStringLiteral("SKIP INFO (explicit slot=%1)").arg(slotVal + 1));
    }

    if (cmd == QLatin1String("settings") || cmd == QLatin1String("set-usb-audio")) {
        const int mode = (cmd == QLatin1String("set-usb-audio")) ? args.at(1).toInt() : -1;
        ok = cmdDevSettings(link, mode);
    } else if (cmd == QLatin1String("aircal")) {
        ok = cmdAirCal(link, args.at(1));
    } else if (cmd == QLatin1String("rgb")) {
        int v[6] = {0, 0, 0, 0, 0, 0};
        bool okAll = true;
        for (int i = 0; i < 6; ++i) {
            bool okOne = false;
            v[i] = args.at(i + 1).toInt(&okOne);
            if (!okOne)
                okAll = false;
        }
        if (!okAll) {
            out(QStringLiteral("ERROR:bad rgb args"));
            badArgs = true;
        } else {
            ok = cmdRgb(link, v[0], v[1], v[2], v[3], v[4], v[5]);
        }
    } else if (cmd == QLatin1String("copy")) {
        bool ok1 = false, ok2 = false;
        const int src = args.at(1).toInt(&ok1);
        const int dst = args.at(2).toInt(&ok2);
        if (!ok1 || !ok2) {
            out(QStringLiteral("ERROR:bad copy args"));
            badArgs = true;
        } else {
            ok = cmdCopy(link, src, dst);
        }
    } else {
        int slot = 0;
        if (explicitSlot) {
            slot = slotVal;
        } else {
            if (info.valid && info.slot >= 1 && info.slot <= 4) {
                slot = info.slot - 1;
            } else {
                slot = 0;
                err(QStringLiteral("WARN: INFO slot parse failed, fallback slot=1"));
            }
            out(QStringLiteral("SLOT %1").arg(slot + 1));
        }
        if (cmd == QLatin1String("read"))
            ok = cmdRead(link, slot);
        else if (cmd == QLatin1String("write"))
            ok = cmdWrite(link, configPath, slot);
        else
            ok = cmdReset(link, slot);
    }

    try {
        if (rxSubscribed)
            link.rx.ValueChanged(rxToken);
    } catch (...) {
    }
    rxSubscribed = false;
    closeDevice(link.dev);
    if (badArgs)
        return 1;
    return ok ? 0 : 1;
}

/* 蓝牙 OTA（Windows）: vibekey_worker ota-ble <firmware.bin> */
int runOtaBle(const QStringList &args)
{
    if (args.size() < 1) {
        out(QStringLiteral("ERROR:Usage: vibekey_worker ota-ble <firmware.bin>"));
        return 1;
    }
    return otaBleUpgrade(args.at(0));
}

} // namespace native_ble

#elif !defined(Q_OS_MACOS)

namespace native_ble {
int runLed(const QStringList &) { return 2; }
int runConfig(const QStringList &) { return 2; }
int runOtaBle(const QStringList &) { return 2; }
}

#endif // Q_OS_WIN / !Q_OS_MACOS(macOS 由 native_ble_mac.mm 提供实现)
