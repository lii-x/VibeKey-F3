#ifndef NATIVE_CONFIG_CORE_H
#define NATIVE_CONFIG_CORE_H

/* native_config_core —— USB config worker 与 Windows BLE config worker 共用的
 * CONF 协议编解码（单一事实源，避免 USB/BLE 两条通道打包/解析漂移）。
 * 实现位于 native_config.cpp 的 namespace native_cfg。 */

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QtGlobal>

namespace native_cfg {

inline constexpr quint8 CONF_CMD_READ = 0x01;
inline constexpr quint8 CONF_CMD_WRITE = 0x02;
inline constexpr quint8 CONF_CMD_RESET = 0x03;
inline constexpr quint8 CONF_CMD_LED = 0x04;
inline constexpr quint8 CONF_CMD_INFO = 0x05;
inline constexpr quint8 CONF_CMD_RGB_APPLY = 0x06;
inline constexpr quint8 CONF_CMD_RGB_CLEAR_ALL = 0x07;   /* 12-19: 三颗 RGB 一帧全灭(payload 空) */
inline constexpr quint8 CONF_CMD_DEV_SETTINGS = 0x08;    /* 12-20: 设备级设置(USB 音频模式)，不随槽位 */
inline constexpr quint8 CONF_CMD_AIR_CAL = 0x0B;         /* 12-28: 空中鼠标陀螺仪校准控制/状态查询 */

QByteArray buildConfFrame(int cmd, int slot, const QByteArray &payload);

bool buildWritePayload(const QJsonObject &config, QByteArray &payload, QString *err);

bool parseReadResponse(const QByteArray &resp, QJsonObject &out, QString *err);

QJsonObject mergeSlotConfig(const QJsonObject &src, const QJsonObject &dst);

} // namespace native_cfg

#endif // NATIVE_CONFIG_CORE_H
