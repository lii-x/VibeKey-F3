#ifndef NATIVE_CONFIG_H
#define NATIVE_CONFIG_H

#include <QStringList>

/* native_config —— workers/config_worker.py 的原生实现（USB 通道，QSerialPort）。
 * 子命令与输出协议与旧脚本完全一致：
 *   <COM port> read [slot]                  -> 单行 JSON + DONE
 *   <COM port> write <config.json> [slot]   -> DONE
 *   <COM port> reset [slot]                 -> DONE
 *   <COM port> copy <src_slot> <dst_slot>   -> DONE
 *   <COM port> led <state>                  -> DONE
 *   <COM port> rgb <key> <on> <r> <g> <b> <bri> -> DONE eff_bri=N
 * 失败：stdout 打 "ERROR:<原因>"，返回非 0。 */
namespace native_config {
int run(const QStringList &args);
}

#endif // NATIVE_CONFIG_H
