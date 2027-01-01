#ifndef NATIVE_CONFIG_CORE_H
#define NATIVE_CONFIG_CORE_H

/* native_config_core —— USB config worker 与 Windows BLE config worker 共用的
 * CONF 协议编解码（单一事实源，避免 USB/BLE 两条通道打包/解析漂移）。
 * 实现位于 native_config.cpp 的 namespace native_cfg。 */

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QtGlobal>
#include <functional>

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

/* ---- 01-01: 旧固件写入兼容 ----
 * 固件接收配置帧的缓冲上限 CONF_PKT_MAX 随版本演进，超长帧被静默丢弃(不回包)：
 *   < 1.3.40       : 336 -> 最大 data_len 328（payload 329/330 收不到）
 *   1.3.40 ~ 1.4.4 : 384 -> payload 330 可收
 *   >= 1.4.5       : 512 -> payload 494 可收（触摸板自定义轨迹） */

/* 版本比较："1.3.4" 是否 >= (major,minor,patch)。空/非法版本返回 false。 */
bool fwVersionAtLeast(const QString &version, int major, int minor, int patch);

/* 每卡独立触摸板 profile(0x09/0x0A) 是否受支持 —— v1.4.5 引入；空版本按支持处理
 * (让调用方先按新固件尝试，靠回包超时自行降级)。 */
bool fwSupportsTpProfiles(const QString &version);

/* 按版本选择 WRITE payload 起始长度；空版本返回 0(未知，从全量开始按阶梯降级)。 */
int writePayloadLenForVersion(const QString &version);

/* 旧固件兼容写入。sendOne(len) 负责把 payload 前 len 字节组帧发送并返回回包。
 * 返回 true = 设备接受；*usedLen 为实际接受的字节数(payload.size() 即全量)。
 * 仅当【完全无回包】时才按 [494,330,317] 阶梯降级重试(跳过与已试长度相同的档)；
 * 设备明确回状态字节(非 0x00)视为拒绝 —— 那是安全模式/OTA 中/参数非法，降级无意义。 */
bool sendWriteCompat(const QByteArray &payload, int startLen,
                     const std::function<QByteArray(int)> &sendOne,
                     int *usedLen = nullptr, QByteArray *lastResp = nullptr);

} // namespace native_cfg

#endif // NATIVE_CONFIG_CORE_H
