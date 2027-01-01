#include "native_ota.h"
#include "native_serial.h"
#include "native_worker_io.h"

#include <QElapsedTimer>
#include <QFile>
#include <QSerialPort>
#include <QSerialPortInfo>
#include <QString>

#include "VibeKeyCommon.h"

using namespace native_io;

namespace {

const quint32 OTA_MAGIC = 0x4F544100u;
const quint32 CONF_MAGIC = 0x434F4E46u;      // "CONF"
const quint8 CONF_CMD_INFO = 0x05;
const qint64 OTA_REGION_LIMIT = 0x12C00000LL - 0x12680000LL;
const QByteArray KNOWN_MODEL = QByteArrayLiteral("VIBEKEYF3-FWIMG-7F3A9C21");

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

quint32 getLe32(const QByteArray &b, int off)
{
    return quint32(quint8(b.at(off)))
         | (quint32(quint8(b.at(off + 1))) << 8)
         | (quint32(quint8(b.at(off + 2))) << 16)
         | (quint32(quint8(b.at(off + 3))) << 24);
}

quint32 crc32(const QByteArray &data)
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
    const int n = data.size();
    for (int i = 0; i < n; ++i)
        c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

bool isValidFwImage(const QByteArray &fw)
{
    if (fw.size() < 8)
        return false;
    const quint32 sp = getLe32(fw, 0);
    const quint32 reset = getLe32(fw, 4);
    if (!(sp >= 0x20000000u && sp <= 0x30000000u))
        return false;
    const quint32 rst = reset & ~1u;
    if (!(rst >= 0x12000000u && rst <= 0x13FFFFFFu))
        return false;
    return true;
}

/* 设备重启后 Windows 可能给它重新分配 COM 号（如 COM3 -> COM23），
 * 验证时不能只盯原端口，否则设备已重新上线仍会被判成 VERIFY_FAIL。
 * 每次重试先试原端口，再枚举当前所有 VibeKey 串口（与 PortDetector 判据一致）。 */
QStringList verifyCandidatePorts(const QString &originalPort)
{
    QStringList ports;
    if (!originalPort.isEmpty())
        ports.append(originalPort);
    const auto infos = QSerialPortInfo::availablePorts();
    for (const QSerialPortInfo &info : infos) {
        bool match = (info.vendorIdentifier() == VIBEKEY_VID);
        if (!match) {
            const QString desc = info.description();
            const QString manu = info.manufacturer();
            if (desc.contains(QStringLiteral("VibeKey"), Qt::CaseInsensitive)
                    || manu.contains(QStringLiteral("VibeKey"), Qt::CaseInsensitive))
                match = true;
        }
        if (match && !ports.contains(info.portName()))
            ports.append(info.portName());
    }
    return ports;
}

/* 发 CONF_CMD_INFO 并读一行响应；成功返回版本串（info 第二段）。 */
bool sendInfoAndRead(QSerialPort &ser, int timeoutMs, QString *versionOut)
{
    QByteArray pkt;
    putLe32(pkt, CONF_MAGIC);
    pkt.append(char(CONF_CMD_INFO));
    pkt.append(char(0));
    putLe16(pkt, 0);
    if (ser.write(pkt) != pkt.size())
        return false;
    if (!ser.waitForBytesWritten(timeoutMs))
        return false;
    ser.flush();

    QElapsedTimer t;
    t.start();
    QByteArray line;
    while (t.elapsed() < timeoutMs) {
        if (ser.bytesAvailable() > 0) {
            line += ser.readAll();
            if (line.contains('\n'))
                break;
        } else {
            const qint64 remain = qint64(timeoutMs) - t.elapsed();
            if (remain <= 0)
                break;
            ser.waitForReadyRead(int(qMin<qint64>(remain, 50)));
        }
    }
    if (line.isEmpty())
        return false;
    const int nl = line.indexOf('\n');
    if (nl >= 0)
        line.truncate(nl);
    const QString text = QString::fromUtf8(line).trimmed();
    const QStringList parts = text.split('|');
    if (parts.size() >= 2 && parts.at(0) == QLatin1String("VibeKey-F3")) {
        if (versionOut)
            *versionOut = parts.at(1);
        return true;
    }
    return false;
}

/* 写入并等待全部进入串口（等价 pyserial write 阻塞到写完）。
 * 返回已交给驱动的字节数；超时/错误时 *err 带原因。 */
qint64 writeAndFlush(QSerialPort &ser, const QByteArray &data, int timeoutMs, QString *err)
{
    const qint64 n = ser.write(data);
    if (n < 0) {
        if (err)
            *err = ser.errorString();
        return -1;
    }
    QElapsedTimer t;
    t.start();
    while (ser.bytesToWrite() > 0) {
        if (t.elapsed() >= timeoutMs) {
            if (err)
                *err = QStringLiteral("timeout");
            return n;
        }
        const qint64 remain = qint64(timeoutMs) - t.elapsed();
        if (!ser.waitForBytesWritten(int(qMin<qint64>(remain, 100)))) {
            if (ser.error() != QSerialPort::TimeoutError) {
                if (err)
                    *err = ser.errorString();
                return n;
            }
        }
    }
    return n;
}

int otaUpgrade(const QString &port, const QString &firmwarePath)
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

    if (totalSize + 8 + 4 > OTA_REGION_LIMIT) {
        out(QStringLiteral("ERROR:固件过大 (%1 字节) 超过 OTA 分区上限 %2 字节")
                .arg(totalSize).arg(OTA_REGION_LIMIT));
        return 3;
    }

    /* OTA 前读取当前设备型号与版本（失败跳过比对） */
    QString oldVersion;
    bool haveOldVersion = false;
    {
        QSerialPort pre;
        QString oerr;
        if (!native_serial::open(pre, port, &oerr)) {
            out(QStringLiteral("STATUS:升级前读取设备信息失败(将跳过比对): ") + oerr);
        } else {
            native_serial::sleepMs(200);
            QString ver;
            if (sendInfoAndRead(pre, 3000, &ver)) {
                oldVersion = ver;
                haveOldVersion = true;
            }
            native_serial::close(pre);
        }
    }

    if (!isValidFwImage(fwData)) {
        out(QStringLiteral("ERROR:所选文件不是有效的固件镜像(向量表校验失败)，请选择正确的 .bin 固件"));
        return 5;
    }
    if (!fwData.contains(KNOWN_MODEL)) {
        out(QStringLiteral("ERROR:固件文件不含本设备型号标识，可能不是 VibeKey-F3 固件"));
        return 4;
    }

    QByteArray header;
    putLe32(header, OTA_MAGIC);
    putLe32(header, quint32(totalSize));

    const quint32 crc = crc32(fwData);
    QByteArray payload = fwData;
    putLe32(payload, crc);

    QSerialPort ser;
    QString oerr;
    if (!native_serial::open(ser, port, &oerr)) {
        out(QStringLiteral("ERROR:无法打开串口: ") + oerr);
        return 1;
    }
    native_serial::sleepMs(100);

    out(QStringLiteral("STATUS:Sending header..."));
    const int chunkSize = 512;
    const int firstLen = qMin(chunkSize - header.size(), payload.size());
    QByteArray firstPkt = header + payload.left(firstLen);
    {
        QString werr;
        const qint64 n = writeAndFlush(ser, firstPkt, 5000, &werr);
        if (n < 0 || !werr.isEmpty()) {
            out(QStringLiteral("ERROR:") + (werr.isEmpty() ? QStringLiteral("write failed") : werr));
            native_serial::close(ser);
            return 1;
        }
    }

    qint64 sent = firstLen;
    int retries = 0;
    while (sent < payload.size()) {
        const QByteArray chunk = payload.mid(int(sent), chunkSize);
        QString werr;
        const qint64 n = writeAndFlush(ser, chunk, 5000, &werr);
        if (n <= 0) {
            retries += 1;
            if (retries > 20) {
                out(QStringLiteral("ERROR:%1 at %2/%3")
                        .arg(werr == QLatin1String("timeout") ? QStringLiteral("Write timeout")
                                                              : QStringLiteral("No data written"))
                        .arg(sent).arg(payload.size()));
                native_serial::close(ser);
                return 1;
            }
            native_serial::sleepMs(50);
            continue;
        }
        sent += n;
        if (!werr.isEmpty()) {
            /* 部分写入后等待超时：已入驱动的字节已计入 sent，继续从正确偏移续传 */
            retries += 1;
            if (retries > 20) {
                out(QStringLiteral("ERROR:Write timeout at %1/%2").arg(sent).arg(payload.size()));
                native_serial::close(ser);
                return 1;
            }
            native_serial::sleepMs(50);
        } else {
            retries = 0;
        }
        const int pct = int(sent * 100 / payload.size());
        out(QStringLiteral("PROGRESS:%1").arg(pct));
    }

    out(QStringLiteral("STATUS:固件已发送(含CRC), 等待设备重启..."));
    native_serial::close(ser);
    native_serial::sleepMs(800);

    out(QStringLiteral("STATUS:验证设备是否重新上线..."));
    QString newVersion;
    bool gotNew = false;
    for (int attempt = 1; attempt <= 55; ++attempt) {
        const QStringList candidates = verifyCandidatePorts(port);
        for (const QString &cand : candidates) {
            QSerialPort vser;
            if (!native_serial::open(vser, cand)) {
                native_serial::close(vser);
                continue;
            }
            native_serial::sleepMs(150);
            QString ver;
            const bool ok = sendInfoAndRead(vser, 1000, &ver);
            native_serial::close(vser);
            if (ok) {
                newVersion = ver;
                gotNew = true;
                break;
            }
        }
        if (gotNew)
            break;
        native_serial::sleepMs(600);
    }

    if (!gotNew) {
        out(QStringLiteral("VERIFY_FAIL"));
        return 2;
    }
    out(QStringLiteral("VERIFY_OK:") + newVersion);
    if (haveOldVersion && oldVersion == newVersion)
        out(QStringLiteral("VERIFY_WARN_SAME_VERSION"));
    out(QStringLiteral("DONE"));
    return 0;
}

} // namespace

namespace native_ota {

int run(const QStringList &args)
{
    if (args.size() < 2) {
        out(QStringLiteral("ERROR:Usage: ota_worker.py <COM port> <firmware.bin>"));
        return 1;
    }
    return otaUpgrade(args.at(0), args.at(1));
}

} // namespace native_ota
