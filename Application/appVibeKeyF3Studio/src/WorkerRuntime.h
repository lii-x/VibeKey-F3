#ifndef WORKERRUNTIME_H
#define WORKERRUNTIME_H

/* WorkerRuntime —— Python worker 与原生 worker 的切换层。
 *
 * 12-19 去 Python 迁移（Phase 1~3 已完成）：
 *   - 全部 worker 已原生化：workbuddy_status（进程内线程）、net / ota / config /
 *     ble-led / ble-config（独立帮手 vibekey_worker）。
 *   - 安装包不再内置 Python 运行时；上层默认完全不探测 Python。
 *
 * 回退开关：环境变量 VIBEKEY_LEGACY_PY_WORKERS=1 时，上述原生路径全部退回旧的
 * Python worker（脚本仍在 workers/ 下），仅作开发机调试回退，使用系统 Python。 */

#include <QString>
#include <QStringList>

class QProcess;

namespace WorkerRuntime {

/* 是否强制走旧的 Python worker（读环境变量 VIBEKEY_LEGACY_PY_WORKERS）。 */
bool legacyPythonWorkers();

/* legacy 回退模式使用的系统 Python 解释器（PATH / 常见安装位置）；
 * 仅在 legacyPythonWorkers() 为真时调用，正常安装包不依赖任何 Python。 */
QString legacyPythonPath();

/* 原生 worker 可执行文件路径：appDir/vibekey_worker(.exe)。 */
QString nativeWorkerPath();

/* 启动一个 worker 进程。
 *   kind         : "net" / "ota" / "config"（vibekey_worker 的子命令）
 *   legacyScript : 旧 Python 脚本路径（legacy 模式下作为 python 的第一个参数）
 *   workerArgs   : worker 业务参数（不含脚本名 / kind）
 * legacy 模式：proc->start(pythonPath, {legacyScript, workerArgs...})
 * 原生模式  ：proc->start(nativeWorkerPath(), {kind, workerArgs...})
 * 两种模式下 stdout/stderr 的行协议完全一致，上层解析代码无需改动。 */
void startWorker(QProcess *proc, const QString &pythonPath, const QString &kind,
                 const QString &legacyScript, const QStringList &workerArgs);

/* Phase 2：Windows / macOS 各自平台的 BLE worker 脚本均已原生化。
 *   Windows: ble_led_worker.py / ble_config_worker.py
 *   macOS  : ble_status_worker_mac.py / ble_config_worker_mac.py
 * 返回该脚本名是否应路由到原生 helper 的 ble-led / ble-config 子命令。 */
bool isNativeBleLedScript(const QString &scriptBase);
bool isNativeBleConfigScript(const QString &scriptBase);

} // namespace WorkerRuntime

#endif // WORKERRUNTIME_H
