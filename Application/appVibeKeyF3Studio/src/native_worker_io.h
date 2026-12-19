#ifndef NATIVE_WORKER_IO_H
#define NATIVE_WORKER_IO_H

/* native worker 进程的 stdout/stderr 输出工具。
 * 旧 Python worker 的输出协议（行文本、UTF-8）保持不变；这里统一用 UTF-8 字节写出，
 * 不经过控制台代码页，避免 Windows 下 GBK 乱码。 */

#include <QByteArray>
#include <QString>
#include <cstdio>

namespace native_io {

inline void out(const QString &line)
{
    QByteArray b = line.toUtf8();
    b.append('\n');
    fwrite(b.constData(), 1, size_t(b.size()), stdout);
    fflush(stdout);
}

inline void outRaw(const QByteArray &text)
{
    QByteArray b = text;
    b.append('\n');
    fwrite(b.constData(), 1, size_t(b.size()), stdout);
    fflush(stdout);
}

inline void err(const QString &line)
{
    QByteArray b = line.toUtf8();
    b.append('\n');
    fwrite(b.constData(), 1, size_t(b.size()), stderr);
    fflush(stderr);
}

} // namespace native_io

#endif // NATIVE_WORKER_IO_H
