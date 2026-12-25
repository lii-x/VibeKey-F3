#ifndef __BLE_LED_SERVICE_H__
#define __BLE_LED_SERVICE_H__

#include <stdint.h>

void ble_led_service_init(void);
void ble_led_register_service(void);
void ble_led_set_state(uint8_t state);
void ble_led_turn_off(void);

/* 12-25: 通用 LED 原语协议（固件不含任何具体灯效算法，灯效由 App 生成数据下发）。
 * 兼容旧 1 字节状态 LED_STATE_*（静态状态灯）。
 * 通用帧（BLE 0xFF01 / USB CONF_CMD_LED 0x04 同格式）：
 *   [0x10, b0, b1, b2, b3]        立即设置 LED1~4 亮度(0~100)
 *   [0x11, flags, count, frames...]  上传关键帧程序并循环/单次播放：
 *       每帧 6 字节：[dur_lo, dur_hi, b0, b1, b2, b3]
 *       flags bit0=循环，bit1=在帧间线性插值（否则步进跳变）
 *   帧数 1~LED_PROG_MAX_FRAMES；每帧 dur 为该帧过渡/保持时长(ms)。 */
int ble_led_set_payload(const uint8_t *data, uint16_t len);
uint8_t ble_led_override_active(void);

/* 09-03 (BLE 改建键配置): conf_task 线程处理完 CONF 命令后, 经 0xFF04 特征
 * notify 一帧回包给 PC。SDK sibles_write_value 内部同步拷贝+消息投递, 线程安全,
 * 可从 conf_task 线程直接调用(见 bf0_sibles.c acquire_tx_pkts/send_value)。 */
void ble_led_cfg_reply(uint8_t conn_idx, const uint8_t *data, uint16_t len);

/* LED / 反馈状态（旧 1 字节兼容接口） */
#define LED_STATE_OFF     0
#define LED_STATE_BUSY    1
#define LED_STATE_DONE    2
#define LED_STATE_ERROR   3
/* 10-21: 蓝灯(手动测试用)。蓝灯物理上就是 LED1(PA5) —— 按 bt_slot.h 的归属约定
 * LED1 属 bt_slot(充电指示/鼠标故障闪烁), 本服务只占 LED2/3/4, 故此态是【借用】。 */
#define LED_STATE_BLUE    4

/* 12-25 通用 LED 原语 */
#define LED_PAYLOAD_SET_NOW       0x10
#define LED_PAYLOAD_PROGRAM       0x11
#define LED_PROG_FLAG_LOOP        0x01
#define LED_PROG_FLAG_INTERP      0x02
#define LED_PROG_MAX_FRAMES       48

#endif
