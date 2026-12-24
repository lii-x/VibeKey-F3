/* vibekey_worker —— 原生 worker 帮手进程（取代 net_worker / ota_worker / config_worker
 * 的 Python 实现）。
 *
 * 用法：vibekey_worker <net|ota|config> <args...>
 * 参数与 stdout/stderr 行协议和旧 Python worker 完全一致，Qt 侧仅把启动程序的
 * 路径/首参从 "python script" 换成 "vibekey_worker kind"（见 WorkerRuntime）。
 *
 * 设为 VIBEKEY_LEGACY_PY_WORKERS=1 时上层会直接启动旧 Python 脚本，不经过本程序。 */

#include <QCoreApplication>
#include <QJsonDocument>
#include <QStringList>
#include <cstdio>

#include "WorkBuddyStatusReader.h"
#include "native_ble.h"
#include "native_config.h"
#include "native_net.h"
#include "native_ota.h"
#include "native_worker_io.h"

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    const QStringList args = app.arguments();
    if (args.size() < 2) {
        fprintf(stderr, "usage: vibekey_worker <net|ota|ota-ble|config|status|ble-led|ble-config> ...\n");
        return 2;
    }
    const QString kind = args.at(1);
    const QStringList rest = args.mid(2);
    if (kind == QLatin1String("net"))
        return native_net::run(rest);
    if (kind == QLatin1String("ota"))
        return native_ota::run(rest);
    if (kind == QLatin1String("ota-ble"))
        return native_ble::runOtaBle(rest);
    if (kind == QLatin1String("config"))
        return native_config::run(rest);
    if (kind == QLatin1String("ble-led"))
        return native_ble::runLed(rest);
    if (kind == QLatin1String("ble-config"))
        return native_ble::runConfig(rest);
    if (kind == QLatin1String("status")) {
        /* 与 workbuddy_status.py 同构的单行 JSON（app 内 WorkBuddyMonitor 直接调用
         * WorkBuddyStatusReader，不经本进程；此子命令用于对拍与排障）。 */
        native_io::out(QString::fromUtf8(
            QJsonDocument(WorkBuddyStatusReader::readStatus()).toJson(QJsonDocument::Compact)));
        return 0;
    }
    fprintf(stderr, "vibekey_worker: unknown kind\n");
    return 2;
}
