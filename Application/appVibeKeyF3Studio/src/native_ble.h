#ifndef NATIVE_BLE_H
#define NATIVE_BLE_H

#include <QStringList>

/* native_ble —— Windows BLE worker 的原生实现（C++/WinRT，Phase 2）。
 *
 *   runLed(args)    : 取代 workers/ble_led_worker.py
 *                     args = serve | status | led <state> | monitor | diag
 *   runConfig(args) : 取代 workers/ble_config_worker.py
 *                     args = read [slot] | write <cfg.json> [slot] | reset [slot]
 *                            | copy <src> <dst> | rgb <k> <on> <r> <g> <b> <bri>
 *
 * stdout / stderr 行协议、退出码与旧 Python worker 保持一致（Qt 侧解析零改动）。
 * 仅 Windows 编译实现；其他平台返回 2（macOS 仍走 Python/bleak，Phase 2b）。 */
namespace native_ble {
int runLed(const QStringList &args);
int runConfig(const QStringList &args);
}

#endif // NATIVE_BLE_H
