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
 *   runOtaBle(args) : 蓝牙 OTA（GATT 服务 0xFF10: 0xFF11 控制+notify / 0xFF12 数据）
 *                     args = <firmware.bin>
 *                     stdout 行协议与 ota（串口）一致: SIZE / PROGRESS / STATUS /
 *                     ERROR / VERIFY_OK:<ver> / VERIFY_WARN_SAME_VERSION / VERIFY_FAIL / DONE
 *
 * stdout / stderr 行协议、退出码与旧 Python worker 保持一致（Qt 侧解析零改动）。
 * 仅 Windows 编译实现；其他平台返回 2（macOS 仍走 Python/bleak，Phase 2b）。 */
namespace native_ble {
int runLed(const QStringList &args);
int runConfig(const QStringList &args);
int runOtaBle(const QStringList &args);
}

#endif // NATIVE_BLE_H
