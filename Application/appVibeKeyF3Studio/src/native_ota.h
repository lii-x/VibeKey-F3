#ifndef NATIVE_OTA_H
#define NATIVE_OTA_H

#include <QStringList>

/* native_ota —— workers/ota_worker.py 的原生实现（QSerialPort）。
 *   ota <COM port> <firmware.bin>
 * 输出协议（stdout 行）与旧脚本一致：
 *   SIZE:n / PROGRESS:0-100 / STATUS:... / ERROR:... / VERIFY_OK:<ver> /
 *   VERIFY_WARN_SAME_VERSION / VERIFY_FAIL / DONE
 * 退出码：0 成功；1 发送失败；2 重握手失败；3 固件超分区；4 无型号标识；5 向量表非法。 */
namespace native_ota {
int run(const QStringList &args);
}

#endif // NATIVE_OTA_H
