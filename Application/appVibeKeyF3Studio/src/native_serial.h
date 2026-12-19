#ifndef NATIVE_SERIAL_H
#define NATIVE_SERIAL_H

/* native_serial —— 原生 worker 的串口公共辅助（对应 pyserial 的常用语义）。 */

#include <QElapsedTimer>
#include <QSerialPort>
#include <QString>
#include <QThread>

namespace native_serial {

/* 与 config_worker.py / ota_worker.py 的 normalize_port 一致：
 * Windows 上 COMx 原样；类 Unix 下裸 portName 补 /dev/ 前缀。 */
inline QString normalizePort(const QString &port)
{
    if (port.isEmpty())
        return port;
    if (port.startsWith(QStringLiteral("/dev/")) || port.startsWith(QStringLiteral("COM")))
        return port;
#ifdef Q_OS_WIN
    return port;
#else
    return QStringLiteral("/dev/") + port;
#endif
}

inline void sleepMs(int ms)
{
    if (ms > 0)
        QThread::msleep(static_cast<unsigned long>(ms));
}

/* 以 115200 8N1 打开串口；失败时 err 带原因。 */
inline bool open(QSerialPort &ser, const QString &port, QString *err = nullptr)
{
    ser.setPortName(normalizePort(port));
    ser.setBaudRate(QSerialPort::Baud115200);
    ser.setDataBits(QSerialPort::Data8);
    ser.setParity(QSerialPort::NoParity);
    ser.setStopBits(QSerialPort::OneStop);
    ser.setFlowControl(QSerialPort::NoFlowControl);
    if (ser.open(QIODevice::ReadWrite))
        return true;
    if (err)
        *err = ser.errorString();
    return false;
}

inline void close(QSerialPort &ser)
{
    if (ser.isOpen())
        ser.close();
}

/* 写入并等待全部交给驱动（等价 pyserial 阻塞 write）。返回交给驱动的字节数，
 * 超时/错误时 err 带原因（数据已入缓冲的部分仍按返回值计入）。 */
inline qint64 writeAll(QSerialPort &ser, const QByteArray &data, int timeoutMs, QString *err = nullptr)
{
    if (err)
        err->clear();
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

} // namespace native_serial

#endif // NATIVE_SERIAL_H
