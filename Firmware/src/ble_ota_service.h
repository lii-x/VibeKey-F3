/*
 * 蓝牙 OTA 传输层 (BLE OTA over GATT, 12-23)
 *
 * 分工:
 *   - ble_ota_service.c: GATT 服务 0xFF10 (0xFF11 控制+notify / 0xFF12 数据),
 *                        偏移量 + 信用窗口的分包协议; 收到的固件字节推给 dfu_device.c
 *                        里现有的 flash_queue / ota_flash_task, 由它统一擦写/校验/写 magic.
 *   - dfu_device.c:      ota_ble_begin/push/abort/acked 等传输无关入口 (见下),
 *                        与 USB CDC OTA 共用 bootloader 安装链路 (DFU 区 + magic).
 *
 * 协议帧 (小端):
 *   主机 -> 设备, 写 0xFF11 (WRITE_REQ):
 *     [0x01 START][u32 body_size][u32 body_crc32]   (body_crc32 仅记录, 校验仍由尾部 4B 完成)
 *     [0x02 ABORT]
 *     [0x03 GET_STATE]
 *   主机 -> 设备, 写 0xFF12 (WRITE_COMMAND, 无响应):
 *     [u32 offset][payload]      offset = 固件流(body + 末尾4B CRC)内偏移, 必须连续
 *   设备 -> 主机, 0xFF11 notify:
 *     0x81 ACK     : [0x81][status][u32 offset=0][u32 window_end][u16 chunk_max]   12B
 *     0x82 CREDIT  : [0x82][u32 acked][u32 window_end][u8 state]                   10B
 *     0x83 RESYNC  : [0x83][u32 expected]                                           5B
 *     0x84 DONE    : [0x84][status]                                                 2B
 *     0x8F ERROR   : [0x8F][code]                                                   2B
 *
 *   信用窗口: 主机只允许发送 offset < window_end, window_end = acked + BLE_OTA_WINDOW.
 *   acked = 已写入 flash 的固件体字节数; acked 一推进就尽快补发 CREDIT (见 ble_ota_on_progress).
 */
#ifndef __BLE_OTA_SERVICE_H__
#define __BLE_OTA_SERVICE_H__

#include <stdint.h>

/* ---- GATT 服务 / 特征 UUID (16-bit, 与 0xFF00 配置服务并列) ---- */
#define BLE_OTA_SVC_UUID_16    0xFF10
#define BLE_OTA_CTRL_UUID_16   0xFF11   /* WRITE_REQ + NTF(+CCCD): 控制命令 / 设备通知 */
#define BLE_OTA_DATA_UUID_16   0xFF12   /* WRITE_COMMAND: [u32 offset][payload] */

/* ---- 控制命令 (host -> device) ---- */
#define BLE_OTA_CMD_START      0x01
#define BLE_OTA_CMD_ABORT      0x02
#define BLE_OTA_CMD_GET_STATE  0x03

/* ---- 通知事件 (device -> host) ---- */
#define BLE_OTA_EVT_ACK        0x81
#define BLE_OTA_EVT_CREDIT     0x82
#define BLE_OTA_EVT_RESYNC     0x83
#define BLE_OTA_EVT_DONE       0x84
#define BLE_OTA_EVT_ERROR      0x8F

/* ---- 错误码 (ERROR.code / ACK.status / DONE.status; 0 = OK) ---- */
#define BLE_OTA_ERR_BUSY             0x01   /* USB OTA 进行中 / flash 线程正忙(稍后重试) */
#define BLE_OTA_ERR_BAD_SIZE         0x02   /* body_size 非法(0 或超出 DFU 区上限) */
#define BLE_OTA_ERR_LOW_BAT          0x03   /* 电量低于阈值且未充电 */
#define BLE_OTA_ERR_NOT_ENC          0x04   /* 预留: 权限层(UNAUTH)已拦未加密链路 */
#define BLE_OTA_ERR_FLASH            0x05   /* flash 擦写失败(预留) */
#define BLE_OTA_ERR_CRC_MISMATCH     0x06   /* 收齐但 CRC32 不符 */
#define BLE_OTA_ERR_MODEL_MISMATCH   0x07   /* 收齐但型号串不符(选错固件文件) */
#define BLE_OTA_ERR_IDLE_TIMEOUT     0x08   /* 长时间收不到数据, 会话已回收 */
#define BLE_OTA_ERR_MTU_TOO_SMALL    0x09   /* 协商 MTU < BLE_OTA_MTU_MIN, 先完成 MTU 交换 */
#define BLE_OTA_ERR_BAD_STREAM       0x0A   /* 数据越过声明长度 / 协议错乱 */

/* ---- 会话状态 (CREDIT.state) ---- */
#define BLE_OTA_ST_IDLE        0
#define BLE_OTA_ST_RECEIVING   1

/* ---- 协议参数 ---- */
#define BLE_OTA_WINDOW          65536u  /* 信用窗口字节数 (128KB flash_queue 的一半, 留足余量) */
#define BLE_OTA_CREDIT_STEP     2048u   /* acked 每推进这么多字节补发一次 CREDIT */
#define BLE_OTA_CREDIT_MIN_MS   25u     /* 或 acked 有推进且距上次 CREDIT 超过这么久也补发 */
#define BLE_OTA_MTU_MIN         247     /* 允许开始 OTA 的最小 ATT MTU (chunk=240) */
#define BLE_OTA_IDLE_TIMEOUT_MS 30000u  /* BLE 会话空闲超时(比 USB 的 8s 宽: 等信用也算等待) */
#define BLE_OTA_LOW_BAT_PCT     20      /* 开始 OTA 的最低电量(仅当电量有效时检查) */

/* ============================================================================
 * ble_ota_service.c 对外接口
 * ========================================================================== */
void ble_ota_service_init(void);       /* 开机调用一次: 创建 notify 线程/队列 */
void ble_ota_register_service(void);   /* BLE 初始化时调用: 注册 0xFF10 GATT 服务 */
void ble_ota_on_connected(uint8_t conn_idx);
void ble_ota_on_disconnect(void);
void ble_ota_on_progress(uint32_t acked);   /* flash 线程每写完一块调用 */
void ble_ota_on_complete(void);             /* flash 线程: CRC+型号通过, magic 已写 */
void ble_ota_on_fail(uint8_t code);         /* flash 线程: 校验失败, 会话已清 */
void ble_ota_on_timeout(void);              /* ota_idle_check: 空闲超时会话已清 */

/* ============================================================================
 * dfu_device.c 实现的核心入口
 * ========================================================================== */
int      ota_ble_begin(uint32_t body_size);          /* 0 成功, 否则 BLE_OTA_ERR_* */
uint32_t ota_ble_push(const uint8_t *data, uint32_t len);  /* 返回实际入队字节数 */
uint32_t ota_ble_acked(void);                        /* 已落盘的固件体字节数 */
void     ota_ble_abort(void);                        /* 丢弃会话(不写 magic) */
int      ota_ble_is_active(void);
uint32_t ota_ble_body_size(void);

#endif /* __BLE_OTA_SERVICE_H__ */