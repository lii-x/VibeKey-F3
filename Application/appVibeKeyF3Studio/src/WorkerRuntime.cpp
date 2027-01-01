#include "WorkerRuntime.h"

#include <QCoreApplication>
#include <QDebug>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>

namespace WorkerRuntime {

bool isNativeBleLedScript(const QString &scriptBase)
{
#ifdef Q_OS_WIN
    return scriptBase == QLatin1String("ble_led_worker.py");
#elif defined(Q_OS_MACOS)
    return scriptBase == QLatin1String("ble_status_worker_mac.py");
#else
    Q_UNUSED(scriptBase);
    return false;
#endif
}

bool isNativeBleConfigScript(const QString &scriptBase)
{
#ifdef Q_OS_WIN
    return scriptBase == QLatin1String("ble_config_worker.py");
#elif defined(Q_OS_MACOS)
    return scriptBase == QLatin1String("ble_config_worker_mac.py");
#else
    Q_UNUSED(scriptBase);
    return false;
#endif
}

bool legacyPythonWorkers()
{
    static const bool legacy = []() {
        const QString v = qEnvironmentVariable("VIBEKEY_LEGACY_PY_WORKERS").trimmed().toLower();
        return !v.isEmpty() && v != "0" && v != "false" && v != "no";
    }();
    return legacy;
}

QString legacyPythonPath()
{
#ifdef Q_OS_WIN
    /* Windows 安装包不内置 Python：按 PATH 找 python / python3（py 启动器不直接传给 QProcess） */
    const QStringList names = {QStringLiteral("python"), QStringLiteral("python3")};
    for (const QString &name : names) {
        const QString p = QStandardPaths::findExecutable(name);
        if (!p.isEmpty())
            return p;
    }
    return QStringLiteral("python");
#else
    /* macOS / Linux：Finder 启动时 PATH 只有系统目录，先查常见安装位置再查 PATH。
     * 仅开发机 legacy 回退用；正式运行不需要 Python。 */
    const QStringList fixed = {
        QStringLiteral("/opt/homebrew/bin/python3"),
        QStringLiteral("/usr/local/bin/python3"),
        QStringLiteral("/opt/anaconda3/bin/python3"),
        QStringLiteral("/opt/miniconda3/bin/python3"),
        QStringLiteral("/opt/miniforge3/bin/python3"),
        QStringLiteral("/usr/bin/python3"),
    };
    for (const QString &p : fixed) {
        if (QFileInfo(p).isExecutable())
            return p;
    }
    const QString fromPath = QStandardPaths::findExecutable(QStringLiteral("python3"));
    return fromPath.isEmpty() ? QStringLiteral("python3") : fromPath;
#endif
}

QString nativeWorkerPath()
{
#ifdef Q_OS_WIN
    const QString name = QStringLiteral("/vibekey_worker.exe");
#else
    const QString name = QStringLiteral("/vibekey_worker");
#endif
    return QCoreApplication::applicationDirPath() + name;
}

void startWorker(QProcess *proc, const QString &pythonPath, const QString &kind,
                 const QString &legacyScript, const QStringList &workerArgs)
{
    if (!proc)
        return;
    if (legacyPythonWorkers()) {
        QStringList args;
        args << legacyScript << workerArgs;
        proc->start(pythonPath, args);
        return;
    }
    QStringList args;
    args << kind << workerArgs;
    const QString exe = nativeWorkerPath();
    qDebug() << "WorkerRuntime: native" << kind << workerArgs;
    proc->start(exe, args);
}

} // namespace WorkerRuntime
