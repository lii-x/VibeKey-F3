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
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QProcess>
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
QString stateFile() { return appDirPath() + QStringLiteral("/state.json"); }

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
    if (addr != 0 && (monotonicNow() - ts) < 300.0)
        return quint64(addr);
    return 0;
}

void cacheSave(quint64 addr)
{
    QJsonObject o;
    o[QStringLiteral("addr")] = qint64(addr);
    o[QStringLiteral("ts")] = monotonicNow();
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
    const quint64 cached = cacheLoad();
    if (cached) {
        BluetoothLEDevice dev = openDevice(cached);
        if (dev) {
            const bool ok = isConnected(dev);
            closeDevice(dev);
            if (ok)
                return cached;
        }
    }

    const QList<quint64> addrs = findVibeKeyAddresses();
    if (addrs.isEmpty()) {
        if (cached) {
            err(QStringLiteral("DEBUG: pnp enumeration empty, fallback to cached %1")
                    .arg(QString::number(cached, 16)));
            return cached;
        }
        return 0;
    }
    if (addrs.size() == 1) {
        cacheSave(addrs.at(0));
        return addrs.at(0);
    }
    for (quint64 addr : addrs) {
        BluetoothLEDevice dev = openDevice(addr);
        if (dev) {
            const bool conn = isConnected(dev);
            closeDevice(dev);
            if (conn) {
                err(QStringLiteral("DEBUG: %1 VibeKey entries, selected CONNECTED %2")
                        .arg(addrs.size()).arg(QString::number(addr, 16)));
                cacheSave(addr);
                return addr;
            }
        }
    }
    err(QStringLiteral("WARN: %1 VibeKey entries but none reports CONNECTED, falling back to first")
            .arg(addrs.size()));
    return addrs.at(0);
}

/* PnP "系统认为已连接" 兜底（BLE HID 设备只连经典链路时 BLE 视图会显示未连接）。 */
bool isVibeKeyConnectedPnp()
{
    const QString ps = QStringLiteral(
        "$k='{83DA6326-97A6-4088-9453-A1923F573B29} 15';"
        "$vals = Get-PnpDevice -FriendlyName '*VibeKey*' -ErrorAction SilentlyContinue | ForEach-Object {"
        "  (Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName $k -ErrorAction SilentlyContinue).Data"
        "};"
        "if ($vals -contains $true) { 'CONNECTED' } else { 'DISCONNECTED' }");
    QString out, errText;
    if (!runPowerShell(ps, 8000, &out, &errText))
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
    bool valid() const { return static_cast<bool>(dev) && static_cast<bool>(led); }
};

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
        const bool pnp = isVibeKeyConnectedPnp();
        err(QStringLiteral("DEBUG: from_bluetooth_address_async(%1) = None -> pnp_status=%2")
                .arg(QString::number(addr, 16), pnp ? "True" : "False"));
        out(pnp ? QStringLiteral("CONNECTED -1") : QStringLiteral("DISCONNECTED"));
        return 0;
    }

    if (!isConnected(dev)) {
        /* BLE 视图未连：可能只走了经典链路，用 PnP 系统视角兜底 */
        const bool pnp = isVibeKeyConnectedPnp();
        closeDevice(dev);
        out(pnp ? QStringLiteral("CONNECTED -1") : QStringLiteral("DISCONNECTED"));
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

    int discStreak = 0;
    bool linkLost = false;
    while (!g_serveStop.load()) {
        QString cmd;
        bool haveCmd = false;
        {
            std::unique_lock<std::mutex> lk(qMutex);
            qCv.wait_for(lk, std::chrono::milliseconds(200), [&]() {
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

        /* 断连看门狗：连续 6 次(0.2s×6≈1.2s) 非 CONNECTED 才上报 LOST。
 * 12-19: 15→6，用户反馈断连后界面状态慢半拍；轻量去抖保留，避免空闲瞬时闪烁。 */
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
                if (discStreak >= 6) {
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
    bool valid() const { return static_cast<bool>(dev) && static_cast<bool>(tx) && static_cast<bool>(rx); }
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

CfgLink connectCfgChars()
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
    for (int attempt = 0; attempt < 10; ++attempt) {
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
            err(QStringLiteral("ERROR: cfg chars not found: BLE 链路未加密(AccessDenied), "
                               "配对状态可能失效 —— 请先重启 VibeKey 电源重试; 无效则在 Windows "
                               "蓝牙设置中删除 VibeKey-F3 后重新配对"));
        } else {
            err(QStringLiteral("ERROR: cfg chars not found (tx=%1 rx=%2 last_status=%3)")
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
    const QByteArray resp = doCmd(link, native_cfg::buildConfFrame(native_cfg::CONF_CMD_DEV_SETTINGS, 0, payload), 1500);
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
               cmd != QLatin1String("settings") && cmd != QLatin1String("set-usb-audio")) {
        if (args.size() >= 2) {
            slotArg = args.at(1);
            hasSlotArg = true;
        }
    }

    initWinrtOnce();
    sleepMs(300);

    CfgLink link = connectCfgChars();
    if (!link.valid())
        return 1;

    /* 订阅 0xFF04 notify */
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
    auto subscribeNotify = [&](CfgLink &lnk) -> bool {
        bool handlerOk = false;
        bool cccdOk = false;
        try {
            rxToken = lnk.rx.ValueChanged(handler);
            rxSubscribed = true;
            handlerOk = true;
        } catch (const winrt::hresult_error &e) {
            err(QStringLiteral("WARN: register notify handler failed: %1").arg(exStr(e)));
        }
        try {
            const GattCommunicationStatus st =
                lnk.rx.WriteClientCharacteristicConfigurationDescriptorAsync(
                    GattClientCharacteristicConfigurationDescriptorValue::Notify).get();
            if (st == GattCommunicationStatus::Success) {
                cccdOk = true;
            } else {
                err(QStringLiteral("WARN: enable notify failed: status=%1").arg(int(st)));
            }
        } catch (const winrt::hresult_error &e) {
            err(QStringLiteral("WARN: enable notify failed: %1 (0x%2)")
                    .arg(exStr(e), QString::number(quint32(e.code()), 16).rightJustified(8, QLatin1Char('0'))));
        } catch (...) {
            err(QStringLiteral("WARN: enable notify failed: unknown error"));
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

    /* 写 CCCD 失败（如固件 0xFF00 服务的 CCCD 未声明写权限，ATT 返回 0x03
     * Write Not Permitted -> WinRT 0x80650003「无法写入属性」）时 notify 永远收不到；
     * 旧逻辑还会继续发 INFO/READ 白等两轮 6s 超时并回退槽位 1，掩盖真实原因。
     * 这里直接明确报错退出。 */
    if (!subscribeNotify(link)) {
        err(QStringLiteral("ERROR: enable notify failed: 0xFF04 CCCD write was rejected "
                           "(请确认固件 ble_led_service.c 的 LED_CFG_RSP_CCCD 带 PERM(WP, UNAUTH) 并重烧固件)"));
        closeDevice(link.dev);
        return 1;
    }

    bool ok = false;
    bool badArgs = false;

    int slotVal = 0xFF;
    const bool isDevSettings = (cmd == QLatin1String("settings") || cmd == QLatin1String("set-usb-audio"));
    if (!isDevSettings && cmd != QLatin1String("rgb") && cmd != QLatin1String("copy")) {
        bool okInt = false;
        const int v = hasSlotArg ? slotArg.toInt(&okInt) : 255;
        slotVal = (hasSlotArg && okInt) ? v : 0xFF;
    }
    const bool explicitSlot = (slotVal >= 0 && slotVal <= 2);

    DeviceInfo info;
    if (!isDevSettings && cmd != QLatin1String("rgb") && cmd != QLatin1String("copy") && !explicitSlot) {
        info = getDeviceInfo(link);
        if (info.valid && !info.version.isEmpty())
            out(QStringLiteral("VERSION ") + info.version);
    } else if (explicitSlot) {
        err(QStringLiteral("SKIP INFO (explicit slot=%1)").arg(slotVal + 1));
    }

    if (cmd == QLatin1String("settings") || cmd == QLatin1String("set-usb-audio")) {
        const int mode = (cmd == QLatin1String("set-usb-audio")) ? args.at(1).toInt() : -1;
        ok = cmdDevSettings(link, mode);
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

} // namespace native_ble

#elif !defined(Q_OS_MACOS)

namespace native_ble {
int runLed(const QStringList &) { return 2; }
int runConfig(const QStringList &) { return 2; }
}

#endif // Q_OS_WIN / !Q_OS_MACOS(macOS 由 native_ble_mac.mm 提供实现)
