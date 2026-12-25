#include <rtthread.h>
#include "ble_app.h"
#include "bf0_hal.h"
#include "drivers/pm.h"
#include <string.h>

// #include "bf0_sibles.h"
#include "bf0_ble_gap.h"
#include "bf0_sibles_advertising.h"
#include "att.h"
#include "ble_connection_manager.h"

#include "ble_hid.h"
#include "key_config.h"
#include "ble_led_service.h"
#include "usbd_vkhid.h"   /* v1.3.66: USB 麦克风模式下键鼠/多媒体/触摸改走 USB HID */
#define LOG_TAG "ble_hid"
#include "ulog.h"



/* ===== BLE HID GATT ===== */
static const uint8_t hid_info_value[] = {0x11, 0x01, 0x00, 0x02};
static const uint8_t hid_report_map[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7,
    0x15, 0x00, 0x25, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01,
    0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05,
    0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x01,
    0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65,
    0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xC0,
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x02,
    0x09, 0x01, 0xA1, 0x00,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x08, 0x15, 0x00, 0x25, 0x01, 0x95, 0x08, 0x75, 0x01, 0x81, 0x02,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x16, 0x01, 0xF8, 0x26, 0xFF, 0x07, 0x75, 0x0C, 0x95, 0x02, 0x81, 0x06,
    0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06, 0xC0, 0xC0,
    /* ---- 多媒体 Consumer Control（49 字节，Report ID 3，2 字节位图）----
     * 与经典 HID 的 consumer 描述符逐字节一致：bit0 Play/Pause 0xCD,
     * bit1 Vol+ 0xE9, bit2 Vol- 0xEA, bit3 Mute 0xE2, bit4 Next 0xB5,
     * bit5 Prev 0xB6, bit6 Stop 0xB7, 再补 9 bit 常量凑满 16 bit。
     * 没有这段时 BLE 通道根本没有多媒体报告，手机 HOGP 收不到音量等键。 */
    0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x03, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x01, 0x09, 0xCD, 0x81, 0x06, 0x09, 0xE9, 0x81, 0x06,
    0x09, 0xEA, 0x81, 0x06, 0x09, 0xE2, 0x81, 0x06, 0x09, 0xB5, 0x81, 0x06,
    0x09, 0xB6, 0x81, 0x06, 0x09, 0xB7, 0x81, 0x06, 0x95, 0x09, 0x81, 0x03,
    0xC0,
    /* ---- 12-19: 触摸板模拟 —— Digitizer / Touch Screen（77 字节，Report ID 5，7 字节报告）----
     * 与经典 HID 的 cls_hid_desc.c 里 TOUCH_BODY 逐字节一致（tools/gen_cls_hid_desc.py）。
     * 报告布局（Input 56 bit = 7 字节）：
     *   [0]    Contact Count        (uint8, 0/1)
     *   [1]    bit0 Tip Switch, bit1 In Range, bit2..7 常量 0
     *   [2..3] X (uint16 LE, 0..32767)   [4..5] Y (uint16 LE, 0..32767)
     *   [6]    Contact Identifier   (uint8, 恒 0)
     * 主机识别为触摸屏的要点：Application Collection = Digitizer/Touch Screen(0x0D/0x04)；
     * 带 Contact Count(0x54) 与 Contact Identifier(0x51) 才会被 Linux/Android 的
     * hid-multitouch 绑定成多点触摸屏（INPUT_PROP_DIRECT），单指手势即成为原生触摸事件。
     * 发送见 ble_hid_touch_report()（单指按下/抬起，无 Output/Feature 报告）。 */
    0x05, 0x0D, 0x09, 0x04, 0xA1, 0x01, 0x85, 0x05,
    0x09, 0x54, 0x15, 0x00, 0x25, 0x01, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
    0x09, 0x22, 0xA1, 0x02,
    0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
    0x09, 0x32, 0x81, 0x02, 0x95, 0x06, 0x81, 0x03,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02,
    0x05, 0x0D, 0x09, 0x51, 0x15, 0x00, 0x25, 0x01, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
    0xC0, 0xC0
};
/* 12-19: 键鼠模式的 BLE Report Map（不含触摸屏集合，174B = 上面 hid_report_map 的前 174 字节）。
 * 模式选择见 hid_gatts_get_cbk：0=键鼠模式返回本表，1=触摸板模式返回含触摸的 hid_report_map。
 * 主机在连接/配对时读取 Report Map，所以切换模式后需断开重连（或重启）才生效。 */
static const uint8_t hid_report_map_km[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7,
    0x15, 0x00, 0x25, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01,
    0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05,
    0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x01,
    0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65,
    0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xC0,
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x02,
    0x09, 0x01, 0xA1, 0x00,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x08, 0x15, 0x00, 0x25, 0x01, 0x95, 0x08, 0x75, 0x01, 0x81, 0x02,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x16, 0x01, 0xF8, 0x26, 0xFF, 0x07, 0x75, 0x0C, 0x95, 0x02, 0x81, 0x06,
    0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06, 0xC0, 0xC0,
    0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x03, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x01, 0x09, 0xCD, 0x81, 0x06, 0x09, 0xE9, 0x81, 0x06,
    0x09, 0xEA, 0x81, 0x06, 0x09, 0xE2, 0x81, 0x06, 0x09, 0xB5, 0x81, 0x06,
    0x09, 0xB6, 0x81, 0x06, 0x09, 0xB7, 0x81, 0x06, 0x95, 0x09, 0x81, 0x03,
    0xC0,
};
static const uint8_t kb_report_ref[] = {0x01, 0x01};
static const uint8_t ms_report_ref[] = {0x02, 0x01};
static const uint8_t cons_report_ref[] = {0x03, 0x01};   /* Report ID 3, Input */
static const uint8_t tp_report_ref[]   = {0x05, 0x01};   /* 12-19: Report ID 5, Input (触摸屏) */
static uint8_t hid_proto_mode = 0x01;   /* 1 = Report Protocol (HOGP 要求) */

enum {
    HID_IDX_SVC,
    HID_IDX_INCLUDE,        /* GATT Include Declaration: 把 BAS 包含进 HID 服务(HOGP 要求) */
    HID_IDX_INFO_CHAR,
    HID_IDX_INFO_VAL,
    HID_IDX_REPORT_MAP_CHAR,
    HID_IDX_REPORT_MAP_VAL,
    HID_IDX_PROTO_MODE_CHAR,
    HID_IDX_PROTO_MODE_VAL,
    HID_IDX_KB_REPORT_CHAR,
    HID_IDX_KB_REPORT_VAL,
    HID_IDX_KB_REPORT_REF,
    HID_IDX_KB_REPORT_NTF_CFG,
    HID_IDX_MS_REPORT_CHAR,
    HID_IDX_MS_REPORT_VAL,
    HID_IDX_MS_REPORT_REF,
    HID_IDX_MS_REPORT_NTF_CFG,
    HID_IDX_CONS_REPORT_CHAR,
    HID_IDX_CONS_REPORT_VAL,
    HID_IDX_CONS_REPORT_REF,
    HID_IDX_CONS_REPORT_NTF_CFG,
    /* 12-19: 触摸板模拟(触摸屏)报告 —— Report ID 5, 7 字节 */
    HID_IDX_TP_REPORT_CHAR,
    HID_IDX_TP_REPORT_VAL,
    HID_IDX_TP_REPORT_REF,
    HID_IDX_TP_REPORT_NTF_CFG,
    HID_IDX_CTRL_CHAR,
    HID_IDX_CTRL_VAL,
    HID_ATT_NB
};

static struct attm_desc hid_att_db[] = {
    [HID_IDX_SVC]               = {ATT_DECL_PRIMARY_SERVICE, PERM(RD, ENABLE), 0, 0},
    /* GATT Include Declaration(0x2802): 按 HOGP 规范在 HID 服务下声明被包含的
     * Battery Service(0x180F)。SDK 约定 included service 的 max_size 字段存放
     * "目标服务起始句柄"，实际值在 ble_hid_do_init() 注册 HID 前按 BAS 的起始句柄填写。
     * 注(2026-12-19 实测): 小米 Android 13(M2102K1AC / MIUI V140)的
     * libbluetooth_qti.so 中 bta_hh_le_input_rpt_notify 用 HID 服务句柄而非
     * BAS 拥有服务句柄查找电量报告项，收到 0x2A19 通知仍会打印
     * "battery service handle not found return invalid"/"Unknown Report" 并丢弃；
     * 且该系统 UI 电量仅由 HFP 路径写入 RemoteDevices，不消费 BLE HID BAS。
     * 本段保留标准 HOGP 拓扑(BAS 在 HID 后、带 Include)，勿再靠调整句柄顺序绕过。 */
    [HID_IDX_INCLUDE]           = {ATT_DECL_INCLUDE,         PERM(RD, ENABLE), 0, 0},
    [HID_IDX_INFO_CHAR]         = {ATT_DECL_CHARACTERISTIC,  PERM(RD, ENABLE), 0, 0},
    [HID_IDX_INFO_VAL]          = {ATT_CHAR_HID_INFO,        PERM(RD, ENABLE), PERM(RI, ENABLE), sizeof(hid_info_value)},
    [HID_IDX_REPORT_MAP_CHAR]   = {ATT_DECL_CHARACTERISTIC,  PERM(RD, ENABLE), 0, 0},
    [HID_IDX_REPORT_MAP_VAL]    = {ATT_CHAR_REPORT_MAP,      PERM(RD, ENABLE), PERM(RI, ENABLE), sizeof(hid_report_map)},
    /* HOGP 必需特征: Protocol Mode (0x2A4E)。手机系统(Android/HarmonyOS)
     * 的 HID Host 在服务发现时若找不到它，可能只完成配对/链路连接而不启动
     * HOGP，表现为手机显示“已保存”而非“已连接”，且从不写 KB/MS CCCD。 */
    [HID_IDX_PROTO_MODE_CHAR]   = {ATT_DECL_CHARACTERISTIC,  PERM(RD, ENABLE), 0, 0},
    [HID_IDX_PROTO_MODE_VAL]    = {ATT_CHAR_PROTOCOL_MODE,   PERM(RD, ENABLE) | PERM(WRITE_REQ, ENABLE) | PERM(WRITE_COMMAND, ENABLE), PERM(RI, ENABLE), 1},
    [HID_IDX_KB_REPORT_CHAR]    = {ATT_DECL_CHARACTERISTIC,  PERM(RD, ENABLE), 0, 0},
    [HID_IDX_KB_REPORT_VAL]     = {ATT_CHAR_REPORT,          PERM(RD, ENABLE) | PERM(NTF, ENABLE), PERM(RI, ENABLE), 8},
    [HID_IDX_KB_REPORT_REF]     = {ATT_DESC_REPORT_REF,      PERM(RD, ENABLE), PERM(RI, ENABLE), sizeof(kb_report_ref)},
    [HID_IDX_KB_REPORT_NTF_CFG] = {ATT_DESC_CLIENT_CHAR_CFG, PERM(RD, ENABLE) | PERM(WRITE_REQ, ENABLE) | PERM(WP, UNAUTH), PERM(RI, ENABLE), 2},
    [HID_IDX_MS_REPORT_CHAR]    = {ATT_DECL_CHARACTERISTIC,  PERM(RD, ENABLE), 0, 0},
    [HID_IDX_MS_REPORT_VAL]     = {ATT_CHAR_REPORT,          PERM(RD, ENABLE) | PERM(NTF, ENABLE), PERM(RI, ENABLE), 5},
    [HID_IDX_MS_REPORT_REF]     = {ATT_DESC_REPORT_REF,      PERM(RD, ENABLE), PERM(RI, ENABLE), sizeof(ms_report_ref)},
    [HID_IDX_MS_REPORT_NTF_CFG] = {ATT_DESC_CLIENT_CHAR_CFG, PERM(RD, ENABLE) | PERM(WRITE_REQ, ENABLE) | PERM(WP, UNAUTH), PERM(RI, ENABLE), 2},
    /* 多媒体 Consumer Control 输入报告(Report ID 3, 2B)。HOGP 靠 Report Ref
     * 把该特征映射到 Report Map 里的 ID 3 collection，缺它则音量等键无输出。 */
    [HID_IDX_CONS_REPORT_CHAR]  = {ATT_DECL_CHARACTERISTIC,  PERM(RD, ENABLE), 0, 0},
    [HID_IDX_CONS_REPORT_VAL]   = {ATT_CHAR_REPORT,          PERM(RD, ENABLE) | PERM(NTF, ENABLE), PERM(RI, ENABLE), 2},
    [HID_IDX_CONS_REPORT_REF]   = {ATT_DESC_REPORT_REF,      PERM(RD, ENABLE), PERM(RI, ENABLE), sizeof(cons_report_ref)},
    [HID_IDX_CONS_REPORT_NTF_CFG] = {ATT_DESC_CLIENT_CHAR_CFG, PERM(RD, ENABLE) | PERM(WRITE_REQ, ENABLE) | PERM(WP, UNAUTH), PERM(RI, ENABLE), 2},
    /* 12-19: 触摸板模拟(触摸屏)输入报告(Report ID 5, 7B)。主机(Android hid-multitouch)
     * 靠 Report Ref {0x05,0x01} 把该特征映射到 Report Map 的 Touch Screen collection。 */
    [HID_IDX_TP_REPORT_CHAR]    = {ATT_DECL_CHARACTERISTIC,  PERM(RD, ENABLE), 0, 0},
    [HID_IDX_TP_REPORT_VAL]     = {ATT_CHAR_REPORT,          PERM(RD, ENABLE) | PERM(NTF, ENABLE), PERM(RI, ENABLE), 7},
    [HID_IDX_TP_REPORT_REF]     = {ATT_DESC_REPORT_REF,      PERM(RD, ENABLE), PERM(RI, ENABLE), sizeof(tp_report_ref)},
    [HID_IDX_TP_REPORT_NTF_CFG] = {ATT_DESC_CLIENT_CHAR_CFG, PERM(RD, ENABLE) | PERM(WRITE_REQ, ENABLE) | PERM(WP, UNAUTH), PERM(RI, ENABLE), 2},
    [HID_IDX_CTRL_CHAR]         = {ATT_DECL_CHARACTERISTIC,  PERM(RD, ENABLE), 0, 0},
    [HID_IDX_CTRL_VAL]          = {ATT_CHAR_HID_CTNL_PT,     PERM(RD, ENABLE) | PERM(WRITE_REQ, ENABLE), PERM(RI, ENABLE), 1},
};

static uint8_t batt_level = 100;
static uint8_t batt_ntf_level = 0xFF;   /* 上次成功 notify 出去的整数百分比；0xFF=尚未通知(首次/重连后) */
enum {
    BAS_IDX_SVC,
    BAS_IDX_BATT_LVL_CHAR,
    BAS_IDX_BATT_LVL_VAL,
    BAS_IDX_BATT_LVL_NTF_CFG,
    BAS_ATT_NB
};

static struct attm_desc bas_att_db[] = {
    [BAS_IDX_SVC]              = {ATT_DECL_PRIMARY_SERVICE, PERM(RD, ENABLE), 0, 0},
    [BAS_IDX_BATT_LVL_CHAR]    = {ATT_DECL_CHARACTERISTIC,  PERM(RD, ENABLE), 0, 0},
    [BAS_IDX_BATT_LVL_VAL]     = {ATT_CHAR_BATTERY_LEVEL,   PERM(RD, ENABLE) | PERM(NTF, ENABLE), PERM(RI, ENABLE), 1},
    [BAS_IDX_BATT_LVL_NTF_CFG] = {ATT_DESC_CLIENT_CHAR_CFG, PERM(RD, ENABLE) | PERM(WRITE_REQ, ENABLE) | PERM(WP, UNAUTH), PERM(RI, ENABLE), 2},
};



ble_hid_env_t g_hid_env;

static uint8_t *hid_gatts_get_cbk(uint8_t conn_idx, uint8_t idx, uint16_t *len)
{
    uint8_t *ret = NULL; *len = 0;
    switch (idx) {
    case HID_IDX_INFO_VAL:
        ret = (uint8_t *)hid_info_value;
        *len = sizeof(hid_info_value);
        break;
    case HID_IDX_REPORT_MAP_VAL:
        /* 12-19 触摸板模式开关: 0=键鼠模式(不含触摸屏集合, 长度 174B)
         *                         1=触摸板模式(含 Touch Screen ID5, 长度 251B)。
         * ATT max_size 固定为较大者 sizeof(hid_report_map)=251，按模式返回实际长度。
         * 运行中改模式不会重读本特征, 需主机重连/重启后生效。 */
        if (key_config_get_hid_mode() == KEY_CONFIG_HID_MODE_TP) {
            ret = (uint8_t *)hid_report_map;
            *len = sizeof(hid_report_map);
        } else {
            ret = (uint8_t *)hid_report_map_km;
            *len = sizeof(hid_report_map_km);
        }
        break;
    case HID_IDX_PROTO_MODE_VAL:
        ret = &hid_proto_mode;
        *len = 1;
        break;
    case HID_IDX_KB_REPORT_VAL:
        ret = g_hid_env.last_kbd_report;
        *len = sizeof(g_hid_env.last_kbd_report);
    break;
        case HID_IDX_KB_REPORT_REF:
        ret = (uint8_t *)kb_report_ref;
        *len = sizeof(kb_report_ref);
    break;
        case HID_IDX_MS_REPORT_VAL:
        ret = g_hid_env.last_mouse_report;
        *len = sizeof(g_hid_env.last_mouse_report);
    break;
        case HID_IDX_MS_REPORT_REF:
        ret = (uint8_t *)ms_report_ref;
        *len = sizeof(ms_report_ref);
        break;
    case HID_IDX_CONS_REPORT_VAL:
        ret = g_hid_env.last_cons_report;
        *len = sizeof(g_hid_env.last_cons_report);
        break;
    case HID_IDX_CONS_REPORT_REF:
        ret = (uint8_t *)cons_report_ref;
        *len = sizeof(cons_report_ref);
        break;
    case HID_IDX_TP_REPORT_VAL:
        ret = g_hid_env.last_touch_report;
        *len = sizeof(g_hid_env.last_touch_report);
        break;
    case HID_IDX_TP_REPORT_REF:
        ret = (uint8_t *)tp_report_ref;
        *len = sizeof(tp_report_ref);
        break;
    default: break;
    }
    /* 诊断: 主机读取 HID Info/Report Map/Protocol Mode/Report Ref 说明手机系统
     * 已开始 HOGP 服务发现; 若连接配对后完全没有这些读请求, 是手机侧 HID Host
     * 没启动/只当作普通 BLE 设备保存。 */
    if (ret)
        rt_kprintf("[BLE HID] HOGP read idx=%u len=%u\n", idx, *len);
    return ret;
}

static void ble_hid_kb_send_held(void);   /* 前向声明: 供 CCCD 订阅回调做重同步 */

static uint8_t hid_gatts_set_cbk(uint8_t conn_idx, sibles_set_cbk_t *para)
{
    switch (para->idx) {
    case HID_IDX_KB_REPORT_NTF_CFG:
        g_hid_env.kb_ntf_enabled = *(para->value);
        /* 诊断: 主机(手机/PC 系统)是否真正订阅键盘输入报告 CCCD —— 连接/配对成功
         * 但 UI 仍显示“已保存”时，这一行可区分是链路没连还是 HOGP 未激活通知。 */
        rt_kprintf("[BLE HID] KB notification %s (conn_idx=%d)\n",
                   g_hid_env.kb_ntf_enabled ? "ON" : "OFF", conn_idx);
        /* ★ 2026-10-12: 主机订阅键盘通知(重连/首次)后【按当前按住集合重同步】一次。
         * 场景: 长按式语音(按住=ALT down, 松开=ALT up) —— 若 BLE 在按住期间掉线,
         * "松开"发不出去, 电脑会一直以为 ALT 按着 ⇒ 语音输入掐不掉 + ALT 卡住。
         * 断连期间 press/release 仍维护按住集合(见下), 故此处重建的即是【当前真实状态】:
         *   · 已松开 ⇒ 报告为空 ⇒ 电脑收到 ALT up ⇒ 语音停止 ✓
         *   · 仍按着 ⇒ 报告含 ALT ⇒ 语音继续 ✓
         * ⚠️ 必须用 send_held 重建, 不能重发 last_kbd_report —— 后者在断连期间
         *    (keyboard_send 早退)并未更新, 是过期状态。 */
        if (g_hid_env.kb_ntf_enabled)
            ble_hid_kb_send_held();
        break;
    case HID_IDX_MS_REPORT_NTF_CFG:
        g_hid_env.ms_ntf_enabled = *(para->value);
        rt_kprintf("[BLE HID] MS notification %s (conn_idx=%d)\n",
                   g_hid_env.ms_ntf_enabled ? "ON" : "OFF", conn_idx);
        break;
    case HID_IDX_CONS_REPORT_NTF_CFG:
        g_hid_env.cons_ntf_enabled = *(para->value);
        rt_kprintf("[BLE HID] CONS notification %s (conn_idx=%d)\n",
                   g_hid_env.cons_ntf_enabled ? "ON" : "OFF", conn_idx);
        break;
    case HID_IDX_TP_REPORT_NTF_CFG:
        g_hid_env.tp_ntf_enabled = *(para->value);
        rt_kprintf("[BLE HID] TP(touch) notification %s (conn_idx=%d)\n",
                   g_hid_env.tp_ntf_enabled ? "ON" : "OFF", conn_idx);
        break;
    case HID_IDX_PROTO_MODE_VAL:
        hid_proto_mode = para->value[0] ? 0x01 : 0x00;
        rt_kprintf("[BLE HID] Protocol Mode -> %u (%s)\n", hid_proto_mode,
                   hid_proto_mode ? "Report" : "Boot");
        break;
    case HID_IDX_CTRL_VAL:
        rt_kprintf("[BLE HID] Control Point: %d\n", para->value[0]);
        break;
    default: break;
    }
    return 0;
}


static uint8_t *bas_gatts_get_cbk(uint8_t conn_idx, uint8_t idx, uint16_t *len)
{
    uint8_t *ret = NULL; *len = 0;
    if (idx == BAS_IDX_BATT_LVL_VAL) { ret = &batt_level; *len = 1; }
    return ret;
}

static uint8_t bas_gatts_set_cbk(uint8_t conn_idx, sibles_set_cbk_t *para)
{
    if (para->idx == BAS_IDX_BATT_LVL_NTF_CFG) {
        g_hid_env.bas_ntf_enabled = *(para->value);
        rt_kprintf("[BLE HID] BAS notification %s (conn_idx=%d)\n",
                   g_hid_env.bas_ntf_enabled ? "ON" : "OFF", conn_idx);
    }
    return 0;
}


/* ===== TX 池等待 (语音/SCO 期间 HID 偶发失效根因修复, 08-06) =====
 * sibles TX 池仅 8 包(MAX_NUM_OF_TX_PKT=8), 由 LCPU 在 controller 实际发完
 * 一个包后归还(SIBLES_VALUE_IND_RSP)。通话(SCO)中 BLE 被 sco_quiet 拉到
 * 40~80ms 且射频被 SCO 抢占 → 归还慢, 连续按键/键盘补发/按钮操作极易耗尽池
 * → sibles_acquire_tx_pkts() 返回 0 → sibles_write_value 静默丢包
 * (bf0_sibles.c:1429) → 表现为"语音期间 HID 偶发用不了"。
 * 这里发送前等池归还(≤6 次×5ms=30ms), 超时放弃(键盘补发下轮重试,
 * 按钮/移动由发送线程按引脚电平下帧纠正)。必须在线程上下文调用。 */
#define TX_WAIT_MAX_TRIES 6
static void ble_hid_wait_tx_pkt(void)
{
    extern uint8_t sibles_get_tx_pkts(void);
    int tries = 0;
    while (sibles_get_tx_pkts() <= 1 && tries < TX_WAIT_MAX_TRIES) {
        rt_thread_mdelay(5);
        tries++;
    }
}

static void ble_hid_keyboard_send(uint8_t modifier, uint8_t *keys, uint8_t len);
static void ble_hid_kb_arm_retry(void);   /* 前置声明: 被 ble_hid_keyboard_send 调用 */

/* ===== 多键同时按下支持 (08-27 初版; 2026-10-12 改为"按物理键源") =====
 * 维护"当前按住的 HID 键集合", 每次变化都从集合重建【完整】6 键报告发送 ——
 * 这样同时按 C2+C3 会发 [C2, C3, 0, 0, 0, 0], 而非后按覆盖先按。
 *
 * ★ 2026-10-12 重构: 原实现按 (modifier,keycode) 记【引用计数】, 依赖"按下/松开
 *   严格配对"。但按键事件邮箱在狂按时会丢事件(main.c:2003 注释自述"邮箱满时丢弃"),
 *   丢一次"松开"就永久多算一次 ⇒ 该项 ref 永远 >0 ⇒ 报告里永远含该键 ⇒ 主机认为
 *   它一直按着、状态不再变化 ⇒ **"电脑收不到数据"**(实测 k=0x0f 卡在 r=5), 只能重启。
 *   改为按【物理按键源】记"是否按下"(布尔, 幂等):
 *     · 幂等 —— 同一源重复按下只是重发报告, 不存在累加;
 *     · 自愈 —— 任何一次丢事件都会在下一次按/松时被纠正, 不会永久失配;
 *     · 多键同码仍正确 —— 不同源各占一项, 松开一个不影响另一个(08-27 的诉求);
 *     · 代价 —— 同码需【不同源】才区分; 旧接口(按码自动选槽)在"两个不同物理键
 *       映射到同一码"时会共用一项(见 ble_hid_keyboard_press_key 注释)。
 *   src 由调用方指定(一般用按键索引), 见 ble_hid.h。 */
#define KB_SRC_MAX 12
typedef struct { uint8_t modifier; uint8_t keycode; uint8_t down; } kb_src_t;
static kb_src_t g_kb_src[KB_SRC_MAX];

/* 从集合重建并发送完整键盘报告(所有当前按下的键 + OR 后的 modifier) */
static void ble_hid_kb_send_held(void)
{
    uint8_t modifier = 0;
    uint8_t keys[6] = {0};
    int n = 0;
    /* 遍历全部按下项: modifier 一律 OR 进报告; 仅 keycode≠0 的填入 6 键数组。
     * 这样"纯修饰键"(如 C1 默认 LCtrl+LShift+LWin, keycode=0)也能生效——其
     * modifier 仍被上报, 主机据此识别 Win/Ctrl 等组合(08-27 修复误杀纯修饰键)。 */
    for (int i = 0; i < KB_SRC_MAX; i++) {
        if (!g_kb_src[i].down) continue;
        modifier |= g_kb_src[i].modifier;
        if (g_kb_src[i].keycode != 0 && n < 6)
            keys[n++] = g_kb_src[i].keycode;
    }
    ble_hid_keyboard_send(modifier, keys, 6);
}

/* 清空按住集合(断连/全释放时调用) */
static void ble_hid_kb_clear_held(void)
{
    for (int i = 0; i < KB_SRC_MAX; i++) {
        g_kb_src[i].modifier = 0;
        g_kb_src[i].keycode = 0;
        g_kb_src[i].down = 0;
    }
}

/* ⚠️ kb_held_dump() 的定义必须放在 KB_TX_LOG 宏【之后】(见下方 keyboard_send 前),
 * 否则 #if KB_TX_LOG 看不到宏 -> 整段被静默编译掉(这个坑本文件已踩两次)。 */

/* ⚠️ 2026-10-12 临时诊断开关: 打印每一次键盘报告的【实际内容】与【被丢弃的原因】。
 * 起因: 用户"单击 C1 一次, 语音却自己断了"，而从 `[KB] tx rsp` 数不出真实发送条数
 * (该日志只在写成功时出现, 发失败/被跳过不留痕) ⇒ 无法判断电脑到底收到几次 ALT。
 *   1 = 开启(每次按键打 1~2 行; 调试完请改回 0, 否则打字会刷屏)
 *   0 = 关闭
 * ⚠️ 必须定义在 ble_hid_keyboard_send() 定义之前, 否则 #if 看不到宏会静默编译掉。 */
#define KB_TX_LOG 0   /* 0 = 发版行为: 不打按键日志 */

#if KB_TX_LOG
/* ★ 2026-10-12 临时诊断: 打印"当前按住集合"快照(按物理键源)。
 * 用途: 用户报"多按几次后电脑收不到数据" —— 实测为集合里某项永久停留
 * (旧引用计数模型下 k=0x0f 卡在 r=5) ⇒ 报告恒含该键 ⇒ 主机认为它一直
 * 按着、状态不再变化 ⇒ 无按键输出。
 * 判读: `total=` 应随按/松回到 0; 若非 0 则说明有键被卡住, 方括号里的
 * `[src]m=.. k=..` 直接指出是哪个源、哪个键码。
 * 另两个关键标记: press-FULL = 集合满导致按下被丢弃; rel-MISS = 松开没找到对应项。 */
static void kb_held_dump(const char *tag)
{
    int n = 0;
    rt_kprintf("[KB] held@%s:", tag);
    for (int i = 0; i < KB_SRC_MAX; i++) {
        if (g_kb_src[i].down) {
            rt_kprintf(" [%d]m=%02x k=%02x", i, g_kb_src[i].modifier, g_kb_src[i].keycode);
            n++;
        }
    }
    rt_kprintf(" total=%d/%d\n", n, KB_SRC_MAX);
}
#else
#define kb_held_dump(tag) ((void)0)
#endif

static void ble_hid_keyboard_send(uint8_t modifier, uint8_t *keys, uint8_t len)
{
    /* ★ v1.3.66 USB 麦克风模式：蓝牙关停，键盘报告走 USB HID 中断 IN */
    if (vk_usb_hid_online()) {
        vk_usb_hid_send_kb(modifier, keys, len);
        return;
    }
    /* ★ 11-24 按槽位选择 HID 通道：经典(默认) / BLE。见 key_config.h 说明。
     * ⚠️ 1.3.8 撤回 1.3.7 的"语音期间自动切经典"：**通道严格按用户配置**，
     * 不允许固件自作主张换通道（用户明确要求"选了什么就是什么"）。
     * 语音期间 BLE 送不到 HID 是 SCO/BLE 共存问题，只能在 BLE 侧解决，见下。 */
    extern uint8_t key_config_hid_transport(void);
    if (key_config_hid_transport() == KEY_CONFIG_HID_CLASSIC) {
    /* ★ 10-31 经典 HID 路由: 经典 ACL 在就优先走经典。
     * 原因: SCO(语音)期间 BLE 空口被饿死, 报告提交成功(tx rsp=0)但主机收不到;
     *       经典 ACL 与 SCO 同一套时隙调度, 不受影响。
     * BLE 保留为回退: 经典没连上时仍按老路发。 */
    {
        /* ★ 10-31 修正: 不再用 HFP 状态当门槛。
         * 实测 HID 的中断通道可能在 HFP 未连时就已经建好(HFP 与 HID 是两条
         * 独立 L2CAP), 用 HFP 判断会误判为"经典不可用"→ 退回 BLE,
         * 而 BLE HID 已关闭 → 报告被静默丢弃(表现为"按键完全没反应")。
         * 现在直接尝试经典发送: 真有未连, SDK 会自己打
         * "[U-L]hid is not connect,can't send data" 并丢弃, 不会出错。 */
        extern void classic_hid_send_keyboard(unsigned char, const unsigned char *, unsigned char);
        /* 带上键码: 只看 mod 分不清"发了个空报告"和"发了个真按键"。
         * 全 0 = 纯释放报文(主机不会有任何动作)，这是判断"按了没反应"的第一手依据。 */
        /* 12-03: 预建立音频的触发点已移到"物理键 C1 按下"处（main.c），
         * 原本按"Alt 单键"判断是错的 —— 用户可以把语音快捷键改成任意键，
         * 绑死 Alt 会在改键后完全失效。 */
        /* 1.3.3 发版: 此处原有逐键打印
         *   `[KB] -> classic mod=.. n=.. keys=.. acl=.. link=..`
         * （12-04 为定位"切经典后语音没反应"加的），现已停止打印。
         * 排障需要时把下面两行取消注释即可：
         *   extern unsigned char classic_hid_linked(void);
         *   rt_kprintf("[KB] -> classic mod=0x%02x acl=%d link=%d\n", modifier,
         *              (int)classic_hid_ready(), (int)classic_hid_linked()); */
        classic_hid_send_keyboard(modifier, keys, len);
        return;
    }
    }   /* end: classic transport branch */
    if (!g_hid_env.is_connected || !g_hid_env.kb_ntf_enabled) {
#if KB_TX_LOG
        /* 被丢弃也要留痕: 否则"没发出去"和"发了没回执"在日志上完全一样 */
        rt_kprintf("[KB] TX-SKIP mod=0x%02x (conn=%d ntf=%d)\n",
                   modifier, g_hid_env.is_connected, g_hid_env.kb_ntf_enabled);
#endif
        return;
    }
    ble_hid_wait_tx_pkt();   /* 通话中 TX 池易满: 等归还再发, 防静默丢包 */
    uint8_t report[8]; report[0] = modifier; report[1] = 0x00;
    for (int i = 0; i < 6; i++) report[i + 2] = (i < len) ? keys[i] : 0x00;
    memcpy(g_hid_env.last_kbd_report, report, sizeof(report));
#if KB_TX_LOG
    rt_kprintf("[KB] TX mod=0x%02x keys=%02x %02x %02x %02x %02x %02x\n",
               report[0], report[2], report[3], report[4], report[5], report[6], report[7]);
#endif
    sibles_value_t value = { .hdl = g_hid_env.hid_handle, .idx = HID_IDX_KB_REPORT_VAL, .len = sizeof(report), .value = report };
    sibles_write_value(g_hid_env.conn_idx, &value);
    ble_hid_kb_arm_retry();   /* 进入确认窗口: 未收到 RSP 则周期补发(见下) */
}

/* ===== 键盘报告冗余补发 (SCO 期间 BLE 数据可能滞留/丢失) =====
 * 实测: SCO 期间 sibles_write_value 提交后 WRITE_VALUE_RSP 会正常返回
 * result=0 —— 但那只代表 HCI 层"处理完成"(数据进 controller 队列),
 * 不代表空口送达。故"RSP 确认补发"形同虚设(确认太快, 从不触发补发)。
 * 改为固定冗余补发: 每次键盘报告提交后, 无论 RSP 如何, 间隔 500ms 再
 * 补发 KB_TX_RETRY_MAX-1 次, 让数据多次进 controller 队列, 提高 SCO
 * 射频空隙/结束后送达概率。新报告(状态变化)到来即重置计数; 断连停止。
 * 补发的是同一"状态"报告(按下/松开集合), Windows 按状态变化触发热键,
 * 重复提交相同状态不会重复触发, 安全。
 * 窗口设计(08-06 修正): 300ms×3 次 ≈ 900ms 覆盖常规延迟; 通话(SCO)中补发
 * 被跳过(射频被抢占+池不归还, 盲补发只占池), 改为 SCO 断开后由
 * ble_hid_flush_pending() 一次性补发最后状态(射频释放必送达)。 */
#define KB_TX_RETRY_MS 300
#define KB_TX_RETRY_MAX 4
/* ⚠️⚠️ 2026-10-12 临时测试开关（用户要求："先不补发，正常按几次就发几次"）:
 *   1 = 关闭键盘报告冗余补发 —— 每次按键/松开只发 1 条报告, 不再补 KB_TX_RETRY_MAX-1 次。
 *   0 = 恢复原行为（原始 1 次 + 每 300ms 补发, 共 4 次）。
 * 测试完把这里改回 0 即可, 其余代码无需改动。
 * 代价提醒: 关掉后单条报告若在空口丢失 = "这次按键没生效"(无重试兜底)。
 * 注意 SCO(语音)期间本来就跳过补发, 所以本开关主要影响【非 SCO 时点】——
 * 而"按 C1 启动语音"那一下恰在最需要送达的时刻, 测试时请留意是否偶发不触发。 */
#define KB_TX_RETRY_DISABLED 0   /* 0 = 发版行为: 保留冗余补发(1 原始 + 3 补发) */

/* 临时诊断开关 KB_TX_LOG 定义在 ble_hid_keyboard_send() 之前(约文件上方),
 * 必须早于使用点, 否则 #if 看不到宏会整段编译掉。 */
static uint8_t g_kb_retry_left = 0;
static rt_timer_t g_kb_retry_timer = RT_NULL;

static void ble_hid_kb_retry_cb(void *param)
{
    (void)param;
    if (!g_kb_retry_left || !g_hid_env.is_connected) { g_kb_retry_left = 0; return; }
    /* ⚠️ 通话(SCO)中跳过补发：SCO 抢占射频 + sco_quiet 拉长连接事件, 包发不出去
     * 也不归还 TX 池 → 盲补发只会把 8 包池占满 → 之后所有 HID 报告 acquire 失败
     * 静默丢包 = "语音期间 HID 用不了"(08-06 实测复现)。跳过不减计数, 等 SCO
     * 结束后由 ble_hid_flush_pending() 一次性补发最后状态(射频已释放, 必送达)。 */
    extern volatile uint8_t g_sco_active;
    if (g_sco_active)
        return;
    ble_hid_wait_tx_pkt();   /* 非通话场景池归还快, 等 30ms 内归还即发 */
    sibles_value_t value = { .hdl = g_hid_env.hid_handle, .idx = HID_IDX_KB_REPORT_VAL,
                             .len = sizeof(g_hid_env.last_kbd_report),
                             .value = g_hid_env.last_kbd_report };
    sibles_write_value(g_hid_env.conn_idx, &value);
    g_kb_retry_left--;
    rt_kprintf("[KB] re-send left=%d\n", g_kb_retry_left);
    if (g_kb_retry_left) rt_timer_start(g_kb_retry_timer);
}

static void ble_hid_kb_arm_retry(void)
{
    if (!g_kb_retry_timer) {
        /* 必须 SOFT_TIMER: 回调里调 sibles_write_value, 硬定时器回调跑在
         * tick 中断上下文有 rt_malloc 断言风险(08-06 实测 fatal error). */
        g_kb_retry_timer = rt_timer_create("kb_retry", ble_hid_kb_retry_cb, RT_NULL,
                                           rt_tick_from_millisecond(KB_TX_RETRY_MS),
                                           RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
        if (!g_kb_retry_timer) return;
    }
    if (KB_TX_RETRY_DISABLED) {
        g_kb_retry_left = 0;   /* 测试开关: 不补发, 一次按键 = 一条报告 */
        return;
    }
    g_kb_retry_left = KB_TX_RETRY_MAX - 1;   /* 原始提交已发 1 次, 冗余补发 MAX-1 次 */
    rt_timer_stop(g_kb_retry_timer);
    rt_timer_start(g_kb_retry_timer);
}

/* LE 栈下发结果(带 result). 仅诊断: RSP 不代表空口送达, 不用于停止冗余补发. */
void ble_hid_on_tx_rsp(uint8_t conn_idx, uint8_t result)
{
    (void)conn_idx;
    /* ★ 11-28 只打印异常：原先无条件打印，每次 HID 写入都来一条。
     * 实测一次使用流程 50 秒内刷了几百行（每个 130ms 一条），串口被打满、
     * 日志里真正的信息全被淹没，观感上还会拖慢整机（kprintf 是同步输出）。
     * result==0 表示协议栈已接受，无诊断价值；非 0 才需要看。 */
    if (result != 0)
        rt_kprintf("[KB] tx rsp result=%d (异常)\n", result);
}

/* 断连: 清冗余计数, 停补发 (由 ble_app.c 在 BLE_GAP_DISCONNECTED_IND 调用) */
void ble_hid_kb_tx_reset(void)
{
    g_kb_retry_left = 0;
    if (g_kb_retry_timer) rt_timer_stop(g_kb_retry_timer);
    /* ★ 2026-10-12: 【不再】清按住集合!
     * 原实现 "08-27: 断连清按住集合, 防重连后残留" 会引入一个更糟的后果:
     * 设备把自己也"忘了" —— 长按式按键(如 C1=ALT)在断连期间用户松开时,
     * release_key 因集合已被清空而找不到项, 重连后也无从补发 "ALT up",
     * 电脑端修饰键永久卡住、语音输入掐不掉(实测场景)。
     * 改为: 断连保留集合(press/release 在断连期间仍维护它, 见其实现),
     * 重连/订阅后由 hid_gatts_set_cbk 按当前集合重建下发, 天然自愈。 */
}

/* SCO(语音)断开后补发最后 HID 状态：通话中射频被 SCO 抢占, 键盘 up/鼠标按钮
 * 报告可能滞留/丢失(补发在通话中也因 TX 池被占而跳过)；挂断瞬间射频释放,
 * 重发 last 状态必然送达, 恢复对端一致性(PC 停止录音/按钮状态对齐)。
 * 同时清掉通话中被跳过的补发计数。由 ble_app.c 在 SCO_DISCONNECTED 调用。 */
void ble_hid_flush_pending(void)
{
    if (!g_hid_env.is_connected) return;
    g_kb_retry_left = 0;
    if (g_kb_retry_timer) rt_timer_stop(g_kb_retry_timer);
    /* 重发最后键盘报告(含 PTT 松开 up → PC 停止录音) */
    if (g_hid_env.kb_ntf_enabled) {
        sibles_value_t v = { .hdl = g_hid_env.hid_handle, .idx = HID_IDX_KB_REPORT_VAL,
                             .len = sizeof(g_hid_env.last_kbd_report),
                             .value = g_hid_env.last_kbd_report };
        sibles_write_value(g_hid_env.conn_idx, &v);
    }
    /* 重发最后鼠标报告(含按钮状态) */
    if (g_hid_env.ms_ntf_enabled) {
        sibles_value_t v = { .hdl = g_hid_env.hid_handle, .idx = HID_IDX_MS_REPORT_VAL,
                             .len = sizeof(g_hid_env.last_mouse_report),
                             .value = g_hid_env.last_mouse_report };
        sibles_write_value(g_hid_env.conn_idx, &v);
    }
    /* 重发最后多媒体 Consumer 报告(SCO 期间丢失的音量/播放键补达) */
    if (g_hid_env.cons_ntf_enabled) {
        sibles_value_t v = { .hdl = g_hid_env.hid_handle, .idx = HID_IDX_CONS_REPORT_VAL,
                             .len = sizeof(g_hid_env.last_cons_report),
                             .value = g_hid_env.last_cons_report };
        sibles_write_value(g_hid_env.conn_idx, &v);
    }
}

/* 鼠标 BLE 通道可用: BLE HOGP 已连且主机订阅了鼠标通知。 */
int ble_hid_mouse_ble_ready(void)
{
    return (g_hid_env.is_connected && g_hid_env.ms_ntf_enabled) ? 1 : 0;
}

/* 鼠标实际走哪条通道:
 *  - 配置 = BLE: 保持原逻辑, 走 BLE;
 *  - 配置 = 经典: 若 PC 同时连了 BLE HOGP 且已订阅鼠标通知(ms_ntf=1), 并且 BLE
 *    连接间隔已收紧到 <=25ms(interval<=20), 自动优先走 BLE。实测经典链路在
 *    Windows 上把 104Hz 报文攒成 ~35-40ms 一簇交付(光标一跳一跳), 而 BLE HOGP
 *    按 15ms 连接事件均匀交付, 明显更丝滑; 手机只连经典(ms_ntf 不为 1)不受影响。
 *    tighten 协商期间(interval 仍为 60ms)先走经典, 避免 BLE 攒包造成大跳。 */
int ble_hid_mouse_use_ble(void)
{
    extern uint8_t key_config_hid_transport(void);
    extern volatile uint16_t g_ble_cur_interval;
    if (key_config_hid_transport() != KEY_CONFIG_HID_CLASSIC)
        return 1;
    if (!ble_hid_mouse_ble_ready())
        return 0;
    return (g_ble_cur_interval != 0 && g_ble_cur_interval <= 20) ? 1 : 0;
}

/* 切换通道时给旧通道补一帧"按键全松/零位移"报告, 防止拖拽中切换导致按键卡住 */
static int8_t g_mouse_route_ble = -1;

/* ===== BLE 鼠标 TX 完成节拍 (a8c3f31 后用户反馈"更一簇一簇"的修复) =====
 * 原实现: 鼠标线程自由运行 15ms 发一帧, 与 BLE 连接事件(15ms)是两套时钟。
 * 相位一滑: 某连接事件前刚好塞进 2 帧(主机 0~2ms 连收两条) → 下一连接事件
 * 空拍(25~50ms 静默) → 光标表现为"成对快进 + 停顿", 比经典的簇更显眼。
 * 修复: 发下一帧前, 先等上一帧真正发完 —— controller 空口发包后归还 TX 池,
 * sibles_get_tx_pkts() 回升到发送前水位。这样每连接事件最多 1 帧, 下一帧
 * 紧跟在事件后入队, 交付间隔锁定为 1 个 connection interval。 */
static uint8_t g_ble_ms_tx_inflight = 0;
static uint8_t g_ble_ms_tx_free_before = 0;
uint32_t g_ble_ms_pace_waits = 0;
uint32_t g_ble_ms_pace_timeouts = 0;
uint32_t g_ble_ms_pace_wait_ms_sum = 0;

static void ble_hid_mouse_wait_prev_tx(void)
{
    extern uint8_t sibles_get_tx_pkts(void);
    if (!g_ble_ms_tx_inflight) return;
    uint32_t t0 = rt_tick_get();
    int tries = 0;
    while (sibles_get_tx_pkts() < g_ble_ms_tx_free_before && tries < 25) {
        rt_thread_mdelay(2);
        tries++;
    }
    g_ble_ms_tx_inflight = 0;
    g_ble_ms_pace_waits++;
    g_ble_ms_pace_wait_ms_sum += (rt_tick_get() - t0) * 1000u / RT_TICK_PER_SECOND;
    if (tries >= 25) {
        g_ble_ms_pace_timeouts++;
        rt_kprintf("[BLE MS] pace timeout pkts=%d expect=%d\n",
                   (int)sibles_get_tx_pkts(), (int)g_ble_ms_tx_free_before);
    }
}

static void ble_hid_mouse_sync_route(int use_ble)
{
    if (g_mouse_route_ble < 0 || g_mouse_route_ble == (int8_t)use_ble) {
        g_mouse_route_ble = (int8_t)use_ble;
        return;
    }
    g_ble_ms_tx_inflight = 0;
    if (use_ble) {
        extern void classic_hid_send_mouse(unsigned char, short, short, signed char);
        classic_hid_send_mouse(0, 0, 0, 0);
    } else if (ble_hid_mouse_ble_ready()) {
        uint8_t zero[5] = {0, 0, 0, 0, 0};
        sibles_value_t v = { .hdl = g_hid_env.hid_handle, .idx = HID_IDX_MS_REPORT_VAL,
                             .len = sizeof(zero), .value = zero };
        sibles_write_value(g_hid_env.conn_idx, &v);
    }
    g_mouse_route_ble = (int8_t)use_ble;
}

static void ble_hid_mouse_send(int8_t dx, int8_t dy, uint8_t buttons)
{
    if (vk_usb_hid_online()) {
        vk_usb_hid_send_mouse(buttons, dx, dy, 0);
        return;
    }
    int use_ble = ble_hid_mouse_use_ble();
    ble_hid_mouse_sync_route(use_ble);
    if (!use_ble) {
    /* 经典通道：复合描述符已包含鼠标(Report ID 4) */
    {
        extern void classic_hid_send_mouse(unsigned char, short, short, signed char);
        classic_hid_send_mouse(buttons, dx, dy, 0);
        return;
    }
    }   /* end: classic transport branch */
    if (!g_hid_env.is_connected) return;
    if (!g_hid_env.ms_ntf_enabled) {
        rt_kprintf("[BLE HID] MS send skipped (ntf=0)\n");
        return;
    }
    ble_hid_mouse_wait_prev_tx();
    ble_hid_wait_tx_pkt();   /* 通话中 TX 池易满: 等归还再发, 防静默丢包 */
    extern uint8_t sibles_get_tx_pkts(void);
    uint8_t free_before = sibles_get_tx_pkts();
    uint8_t report[5]; report[0] = buttons;
    report[1] = (uint8_t)(dx & 0xFF);
    report[2] = ((dy & 0x0F) << 4) | ((dx >> 8) & 0x0F);
    report[3] = (uint8_t)((dy >> 4) & 0xFF);
    report[4] = 0;
    memcpy(g_hid_env.last_mouse_report, report, sizeof(report));
    sibles_value_t value = { .hdl = g_hid_env.hid_handle, .idx = HID_IDX_MS_REPORT_VAL, .len = sizeof(report), .value = report };
    int wr = sibles_write_value(g_hid_env.conn_idx, &value);
    if (wr > 0) {
        g_ble_ms_tx_free_before = free_before;
        g_ble_ms_tx_inflight = 1;
    }
}

void ble_hid_mouse_move(int16_t dx, int16_t dy, uint8_t button)
{
    /* ★ 10-31: 判据补上"经典 HID 已连" —— 手机只走经典，BLE 永远不连，
     * 原来这里直接 return 会导致手机端鼠标位移全部丢弃。 */
    extern unsigned char classic_hid_linked(void);
    if (!g_hid_env.is_connected && !classic_hid_linked() && !vk_usb_hid_online()) return;

    if (dx > 127) dx = 127;
    else if (dx < -127) dx = -127;

    if (dy > 127) dy = 127;
    else if (dy < -127) dy = -127;

    if(button != 0x00 && button !=0x01 && button !=0x02 && button !=0x04) button = 0x00;

    ble_hid_mouse_send((int8_t)dx, (int8_t)dy, button);
}


// buttons:left == 0x01,right == 0x02, middle == 0x04, release == 0x00
void ble_hid_mouse_button(uint8_t button)
{
    extern unsigned char classic_hid_linked(void);
    /* 诊断(10-31): 分清"按键事件压根没进来"还是"进来了但报文没发出去" */
    rt_kprintf("[MS] btn=0x%02x\n", button);
    if (!g_hid_env.is_connected && !classic_hid_linked() && !vk_usb_hid_online()) return;   /* 同 mouse_move：经典链路也算已连 */
    ble_hid_mouse_send(0, 0,button);
}

/* 切槽前向所有当前可用链路补发“鼠标全松”零报告，防止旧主机残留按键(典型是 L3 右键)。
 * 不按 route 猜测：经典/BLE 同时可用时两路都补一帧零报告，USB 在线也补一帧。 */
void ble_hid_mouse_release_all(void)
{
    extern unsigned char classic_hid_linked(void);
    extern void classic_hid_send_mouse(unsigned char, short, short, signed char);
    if (vk_usb_hid_online())
        vk_usb_hid_send_mouse(0, 0, 0, 0);
    if (classic_hid_linked()) {
        rt_kprintf("[MS] release_all -> classic\n");
        classic_hid_send_mouse(0, 0, 0, 0);
    }
    if (ble_hid_mouse_ble_ready() && (ble_hid_mouse_use_ble() || g_mouse_route_ble == 1)) {
        rt_kprintf("[MS] release_all -> ble\n");
        ble_hid_mouse_wait_prev_tx();
        ble_hid_wait_tx_pkt();
        uint8_t zero[5] = {0, 0, 0, 0, 0};
        sibles_value_t v = { .hdl = g_hid_env.hid_handle, .idx = HID_IDX_MS_REPORT_VAL,
                             .len = sizeof(zero), .value = zero };
        int wr = sibles_write_value(g_hid_env.conn_idx, &v);
        if (wr > 0) {
            memcpy(g_hid_env.last_mouse_report, zero, sizeof(zero));
            g_ble_ms_tx_inflight = 0;
        }
    } else if (ble_hid_mouse_ble_ready()) {
        extern volatile uint16_t g_ble_cur_interval;
        rt_kprintf("[MS] release_all -> ble skipped (route classic interval=%u)\n",
                   (unsigned)g_ble_cur_interval);
    }
    g_mouse_route_ble = -1;   /* 新槽首次发送时重新选择通道，避免沿旧槽通道同步 */
}

static void ble_hid_mouse_scroll(int8_t wheel)
{
    rt_kprintf("[MS] wheel=%d\n", wheel);   /* 诊断(10-31): 滚轮事件是否到达 */
    if (vk_usb_hid_online()) {
        vk_usb_hid_send_mouse(0, 0, 0, wheel);
        return;
    }
    int use_ble = ble_hid_mouse_use_ble();
    ble_hid_mouse_sync_route(use_ble);
    if (!use_ble) {
    /* 滚轮也走经典 */
    {
        extern void classic_hid_send_mouse(unsigned char, short, short, signed char);
        classic_hid_send_mouse(0, 0, 0, wheel);
        return;
    }
    }   /* end: classic transport branch */
    if (!g_hid_env.is_connected || !g_hid_env.ms_ntf_enabled) return;
    ble_hid_mouse_wait_prev_tx();
    ble_hid_wait_tx_pkt();   /* 通话中 TX 池易满: 等归还再发, 防静默丢包 */
    extern uint8_t sibles_get_tx_pkts(void);
    uint8_t free_before = sibles_get_tx_pkts();
    uint8_t report[5] = {0, 0, 0, 0, (uint8_t)wheel};
    memcpy(g_hid_env.last_mouse_report, report, sizeof(report));
    sibles_value_t value = { .hdl = g_hid_env.hid_handle, .idx = HID_IDX_MS_REPORT_VAL, .len = sizeof(report), .value = report };
    int wr = sibles_write_value(g_hid_env.conn_idx, &value);
    if (wr > 0) {
        g_ble_ms_tx_free_before = free_before;
        g_ble_ms_tx_inflight = 1;
    }
}

void ble_hid_mouse_scroll_up(void)
{
    ble_hid_mouse_scroll(1);
}
void ble_hid_mouse_scroll_down(void)
{
    ble_hid_mouse_scroll(-1);
}

/* ===== 多媒体 Consumer Control 报告 (BLE HID Report ID 3) =====
 * HOGP 侧必须经本特征以通知形式发 2 字节位图；此前 BLE 侧既没有 consumer
 * 特征/描述符，hid_key_press() 又只走经典 consumer，所以手机仅 BLE 连接时
 * 音量/播放等多媒体键完全没有出口。 */
static void ble_hid_consumer_send(uint16_t bitmap)
{
    if (!g_hid_env.is_connected || !g_hid_env.cons_ntf_enabled) {
        rt_kprintf("[BLE HID] CONS skipped (conn=%d ntf=%d)\n",
                   g_hid_env.is_connected, g_hid_env.cons_ntf_enabled);
        return;
    }
    ble_hid_wait_tx_pkt();   /* 通话中 TX 池易满: 等归还再发, 防静默丢包 */
    uint8_t report[2] = { (uint8_t)(bitmap & 0xFF), (uint8_t)(bitmap >> 8) };
    memcpy(g_hid_env.last_cons_report, report, sizeof(report));
    rt_kprintf("[BLE HID] CONS tx=0x%04x\n", bitmap);
    sibles_value_t value = { .hdl = g_hid_env.hid_handle, .idx = HID_IDX_CONS_REPORT_VAL,
                             .len = sizeof(report), .value = report };
    sibles_write_value(g_hid_env.conn_idx, &value);
}

/* 多媒体键统一出口: 严格按槽位 HID 通道配置分流(与键鼠一致):
 *   经典通道 -> classic consumer 报告(ID 3)
 *   BLE 通道 -> BLE HID consumer 报告(ID 3 通知)
 * 1.3.29: 经典分支不再额外要求 classic_hid_linked() —— 该标志只靠事件维护,
 *   事件丢失时会 staleness=0, 导致键盘照常能发(走 hid_tx_gate: ACL 通就发 + 顺手踢连接)
 *   而多媒体被静默丢弃。统一交给 classic_hid_send_consumer 内部的 hid_tx_gate/classic_hid_ready 把关。 */
void ble_hid_media_send(uint16_t bitmap)
{
    if (vk_usb_hid_online()) {
        vk_usb_hid_send_consumer(bitmap);
        return;
    }
    extern uint8_t key_config_hid_transport(void);
    if (key_config_hid_transport() == KEY_CONFIG_HID_CLASSIC) {
        extern void classic_hid_send_consumer(unsigned short);
        classic_hid_send_consumer(bitmap);
        return;
    }
    ble_hid_consumer_send(bitmap);
}

/* ===== 12-19: 触摸板模拟 —— HID 触摸屏报告(Report ID 5, 7 字节) =====
 * 报告布局(与 Report Map 的 Touch Screen 集合、经典 cls_hid_desc.c 的 TOUCH_BODY 对应):
 *   report[0] Contact Count(1=手指在屏, 0=无)
 *   report[1] bit0 Tip Switch, bit1 In Range (其余保留位 0)
 *   report[2..3] X uint16 LE (0..32767, 右大)  report[4..5] Y uint16 LE (0..32767, 下大)
 *   report[6] Contact Identifier(单指恒 0)
 * 说明: BLE 的 GATT 通知不带 Report ID(由 Report Ref 描述符 {0x05,0x01} 映射);
 *       经典 HID 由 bt_classic_hid_send_touch_raw() 在报文头补 [0xA1][0x05]。 */
int ble_hid_touch_ready(void)
{
    /* 12-19: 键鼠模式下描述符里没有触摸屏集合(Report ID 5)，不允许发触摸报告 */
    if (key_config_get_hid_mode() != KEY_CONFIG_HID_MODE_TP)
        return 0;
    if (vk_usb_hid_online())
        return 1;
    if (key_config_hid_transport() == KEY_CONFIG_HID_CLASSIC) {
        extern unsigned char classic_hid_ready(void);
        return classic_hid_ready() ? 1 : 0;
    }
    return (g_hid_env.is_connected && g_hid_env.tp_ntf_enabled) ? 1 : 0;
}

/* 12-20 修复滑动偶尔只动一点: 原实现只等 TX 池 30ms, 超时后 sibles_write_value
 * 静默丢包。滑动时 10ms/帧(100Hz) 远高于 BLE 连接间隔, 池满后中间帧乃至最后一帧
 * 位置/抬起都可能被丢 → 手机停在轨迹前半段, 表现为"只滑了一点点"。
 * 改为阻塞重试直到写入成功(或链路断开/超时 200ms): 帧率由 BLE 实际吞吐自动节流,
 * 保证按顺序送达全部坐标(空间上强制经过终点)，不会静默丢帧。 */
static int ble_hid_touch_send_ble(const uint8_t report[7])
{
    extern uint8_t sibles_get_tx_pkts(void);
    int tries = 0;
    for (;;) {
        if (!g_hid_env.is_connected || !g_hid_env.tp_ntf_enabled)
            return 0;
        if (sibles_get_tx_pkts() <= 1) {
            rt_thread_mdelay(2);
            if (++tries > 100) return 0;       /* 200ms 仍无池/无连接: 放弃并中止手势 */
            continue;
        }
        memcpy(g_hid_env.last_touch_report, report, 7);
        sibles_value_t value = { .hdl = g_hid_env.hid_handle, .idx = HID_IDX_TP_REPORT_VAL,
                                 .len = 7, .value = (uint8_t *)report };
        if (sibles_write_value(g_hid_env.conn_idx, &value) == value.len)
            return 1;
        rt_thread_mdelay(2);
        if (++tries > 100) return 0;
    }
}

int ble_hid_touch_report(uint8_t tip, uint16_t x, uint16_t y)
{
    uint8_t report[7];

    if (x > 32767) x = 32767;
    if (y > 32767) y = 32767;
    tip = tip ? 1 : 0;

    report[0] = tip;
    report[1] = tip ? 0x03 : 0x00;     /* bit0 Tip Switch | bit1 In Range */
    report[2] = (uint8_t)(x & 0xFF);
    report[3] = (uint8_t)(x >> 8);
    report[4] = (uint8_t)(y & 0xFF);
    report[5] = (uint8_t)(y >> 8);
    report[6] = 0x00;                  /* Contact Identifier */

    if (vk_usb_hid_online()) {
        if (!ble_hid_touch_ready()) return 0;
        vk_usb_hid_send_touch(report);
        return 1;
    }
    if (key_config_hid_transport() == KEY_CONFIG_HID_CLASSIC) {
        extern void classic_hid_send_touch(const unsigned char report[7]);
        if (!ble_hid_touch_ready()) return 0;
        classic_hid_send_touch(report);
        return 1;
    }
    if (!ble_hid_touch_ready())
        return 0;
    return ble_hid_touch_send_ble(report);
}

/* ===== 键盘按下/释放 =====
 * 两条接口:
 *   press_src/release_src —— 按【物理键源】索引(推荐): 幂等、可自愈、同码不同键
 *                            互不影响。src 由调用方给(一般用按键索引)。
 *   press_key/release_key —— 兼容旧调用(只给 modifier/keycode): 自动选槽(同码且
 *                            已按下则复用该槽, 否则取空闲槽)。同样幂等 ⇒ 丢事件
 *                            也能自愈; ⚠️ 但"两个不同物理键映射到同一
 *                            (modifier,keycode)"时会共用一项, 松开其一会把另一个
 *                            也放掉 —— 这类配置请改用 press_src/release_src。 */
void ble_hid_keyboard_press_src(uint8_t src, uint8_t modifier, uint8_t keycode)
{
    if (src >= KB_SRC_MAX) return;
    if (modifier == 0 && keycode == 0) return;
    /* 幂等: 已按下也只是重发报告, 不累加 —— 丢事件不会永久失配 */
    g_kb_src[src].modifier = modifier;
    g_kb_src[src].keycode  = keycode;
    g_kb_src[src].down     = 1;
    ble_hid_kb_send_held();
    kb_held_dump("press");
}

void ble_hid_keyboard_release_src(uint8_t src)
{
    if (src >= KB_SRC_MAX) return;
    int was = g_kb_src[src].down;
    g_kb_src[src].down = 0;   /* 幂等: 本来没按也无妨 */
    ble_hid_kb_send_held();
    kb_held_dump(was ? "rel" : "rel-MISS");
}

void ble_hid_keyboard_press_key(uint8_t modifier, uint8_t keycode)
{
    /* ★ 2026-10-12: 【不再】因未连接而直接 return —— 断连期间仍须维护按住集合,
     * 否则重连后无法判断该补发哪些键(长按式按键会永久卡在主机侧)。
     * 真正的发送由 ble_hid_keyboard_send() 内部按 is_connected/kb_ntf_enabled 保护。 */
    if (modifier == 0 && keycode == 0) return;

    int slot = -1;
    for (int i = 0; i < KB_SRC_MAX; i++) {
        if (!g_kb_src[i].down) continue;
        if (g_kb_src[i].modifier == modifier && g_kb_src[i].keycode == keycode) { slot = i; break; }
    }
    if (slot < 0)
        for (int i = 0; i < KB_SRC_MAX; i++)
            if (!g_kb_src[i].down) { slot = i; break; }
    if (slot < 0) {
        /* 全部槽都被占(KB_SRC_MAX 个键同时按住): 丢弃本次按下 */
        kb_held_dump("press-FULL");
        return;
    }
    g_kb_src[slot].modifier = modifier;
    g_kb_src[slot].keycode  = keycode;
    g_kb_src[slot].down     = 1;   /* 幂等, 不再引用计数 */
    ble_hid_kb_send_held();
    kb_held_dump("press");
}

/* 释放单个键: 从集合移除(引用计数归零才真正移除)并发送剩余完整报告。
 * 这样 C2+C3 同时按下时松开 C2, 不会误释放仍按着的 C3。 */
void ble_hid_keyboard_release_key(uint8_t modifier, uint8_t keycode)
{
    /* ★ 2026-10-12: 同 press_key —— 断连期间也要把"松开"记进集合(不发送),
     * 这样重连后重同步才能正确地把 ALT up 补发给电脑。 */
    int hit = 0;
    for (int i = 0; i < KB_SRC_MAX; i++) {
        if (g_kb_src[i].down && g_kb_src[i].modifier == modifier
            && g_kb_src[i].keycode == keycode) {
            g_kb_src[i].down = 0;
            hit = 1;
            break;
        }
    }
    ble_hid_kb_send_held();   /* 发送当前剩余(可能为空)的完整报告 */
    /* "rel-MISS" = 松开时没找到对应项。★ 在【幂等】模型下这已不再致命:
     * 下一次按下/松开会把状态纠正过来(旧引用计数模型下它会永久失配, 那正是
     * "电脑收不到数据"的成因)。保留该标记只为观察事件是否成对。 */
    kb_held_dump(hit ? "rel" : "rel-MISS");
}

void ble_hid_keyboard_release(void)
{
    if (!g_hid_env.is_connected && !vk_usb_hid_online()) return;
    ble_hid_kb_clear_held();
    uint8_t empty[6] = {0};
    ble_hid_keyboard_send(0, empty, 6);
}

uint8_t ble_hid_is_connected(void)
{
    /* v1.3.66: USB 麦克风模式下 USB HID 在线即视为"有宿主"，空鼠/摇一摇等门控照常放行 */
    if (vk_usb_hid_online())
        return 1;
    return g_hid_env.is_connected;
}

/* POWER_ON_IND 由 SDK 在 BLE 栈上电后发出，HID 线程据此注册服务并开广播。
 * 但温启动/唤醒(mode:4, 例如 sftool 烧录后复位)时，BLE 控制器被认为"已上电"，
 * SDK 不再重发该事件 → 服务永不注册、广播永不开启、手机搜不到设备。
 * 引入 BLE_HID_FORCE_INIT 兜底消息：若超时仍未就绪，由 app_bt_hid_init 的
 * 看门狗定时器补发，确保无论冷/温启动广播都能拉起。值刻意取 SDK 枚举之外。 */
#define BLE_HID_FORCE_INIT  0x1000

static uint8_t g_hid_ready = 0;   /* 服务已注册 + 广播已拉起；幂等保护 */

uint8_t ble_hid_is_ready(void)
{
    return g_hid_ready;
}

/* 注册 HID/BAS/LED 服务并启动广播。被 POWER_ON_IND 与 BLE_HID_FORCE_INIT 两条
 * 路径共用；g_hid_ready 保证只执行一次（兜底晚于事件到达时不会重复注册）。*/
static void ble_hid_do_init(void)
{
    if (g_hid_ready)
        return;
    g_hid_ready = 1;   /* 先置位，防止事件与兜底竞态下重复进入 */

    rt_kprintf("[BLE HID] init services + advertising\n");
    sibles_register_svc_t svc;
    svc.sec_lvl = PERM(SVC_AUTH, NO_AUTH) | PERM(SVC_UUID_LEN, UUID_16);

    /* ★ 2026-12-19: HID 必须比 BAS 先注册(句柄更小): 手机端 bta_hh_le 按句柄顺序
     * 遍历 GATT 服务, 看到 HID 后才置 hid_srvc.in_use; 若 BAS 在前, 扫描 BAS 时
     * in_use 还是 0, 会报 "battery service handle not found return invalid" 并放弃
     * 创建电量报告项。
     * 协议栈 (attm_get_value) 在读 Include Declaration 时才用 max_size 里的目标
     * 服务句柄动态生成 6 字节 include 值, 因此可以先注册 HID 并填入 BAS 即将分配的
     * 起始句柄(紧跟在 HID 的 HID_ATT_NB 个属性之后, 即 0x0010 + HID_ATT_NB)。
     * 下面注册完 BAS 后再校验实际句柄是否与预测一致。 */
    hid_att_db[HID_IDX_INCLUDE].max_size = 0x0010 + HID_ATT_NB;

    svc.att_db = (struct attm_desc *)hid_att_db;
    svc.num_entry = HID_ATT_NB;
    svc.uuid = ATT_SVC_HID;
    /* ★ 10-31 实验: 关闭 BLE HID 服务, 只保留经典 HID。
     * 假设: 电脑同时看到 BLE HID + 经典 HID 两套, HID 栈可能因此拒绝为经典
     *       建立【中断通道】(日志 interrupt_cid=0x0000), 导致经典发不出数据。
     * 注意 BAS(电量) 等其它 BLE 服务保持不动。
     * 要恢复 BLE HID: 把下面的 0 改成 1。 */
#if 1   /* 10-31: 恢复 BLE HID 服务 —— 电脑靠它维持 BLE 连接, 否则会主动断开(reason 19)。
         * 注意: 报告只走经典(见 ble_hid_keyboard_send 的路由), 这里的 BLE HID
         * 仅用于"占住连接", 不会造成重复输入。 */
    g_hid_env.hid_handle = sibles_register_svc(&svc);
    if (g_hid_env.hid_handle)
    {
        sibles_register_cbk(g_hid_env.hid_handle, hid_gatts_get_cbk, hid_gatts_set_cbk);
        rt_kprintf("[BLE HID] HID service registered (start_hdl=0x%02x, includes BAS 0x%02x)\n",
                   sibles_get_gatt_handle(g_hid_env.hid_handle, 0),
                   hid_att_db[HID_IDX_INCLUDE].max_size);
    }
#else
    g_hid_env.hid_handle = NULL;
    rt_kprintf("[BLE HID] HID service DISABLED (classic HID only)\n");
#endif

    svc.att_db = (struct attm_desc *)bas_att_db;
    svc.num_entry = BAS_ATT_NB;
    svc.uuid = ATT_SVC_BATTERY_SERVICE;
    g_hid_env.bas_handle = sibles_register_svc(&svc);
    if (g_hid_env.bas_handle)
    {
        uint8_t bas_start = sibles_get_gatt_handle(g_hid_env.bas_handle, BAS_IDX_SVC);
        sibles_register_cbk(g_hid_env.bas_handle, bas_gatts_get_cbk, bas_gatts_set_cbk);
        rt_kprintf("[BLE HID] BAS service registered (start_hdl=0x%02x, HID include -> 0x%02x%s)\n",
                   bas_start, hid_att_db[HID_IDX_INCLUDE].max_size,
                   (bas_start == hid_att_db[HID_IDX_INCLUDE].max_size) ? "" : " MISMATCH!");
    }
    ble_led_register_service();
    { extern void ble_ota_register_service(void); ble_ota_register_service(); }  /* 12-23: BLE OTA 服务 0xFF10 */

    /* 三设备切换: BLE 栈就绪, 配对模式先删当前槽位配对, 再广播重新配对 */
    extern void bt_multi_apply_mode(void);
    bt_multi_apply_mode();

    /* ★ 12-17 按通道设置 SMP key distribution(必须在任何配对请求/应答之前):
     *  - HID 走 BLE(HOGP): 去掉 GAP_KDIST_LINKKEY(0x08) → 本机 Pairing Response
     *    的 ikey_dist/rkey_dist = 0x07。否则 Android 看到 LinkKey 位会走 CTKD:
     *    从 LE LTK 派生 BR/EDR LinkKey 并把本机判成 DUAL → 同时发起 GATT 与经典
     *    SDP，LE 发现完成时发空 UUID 列表清掉 0x1812 → HID Host profile 不绑定
     *    → 手机只“已保存”不建 HOGP(不读 Report Map、不写 CCCD)。v1.4.90 只改了
     *    广播 flags=0x04，但经典开启时这里仍保留 LINKKEY(0x0f)，实测日志仍复现
     *    该问题，故 12-25 起以 HID 通道为准(即使经典 HFP 开启也不走 CTKD)。
     *    踩坑记录: 直接关 SDK 的 CONFIG_BLE_CTKD_ENABLE 会导致
     *    connection_manager_convert_ltk_to_ilk 未定义(经典回连依赖它)，所以保留宏、
     *    只运行时改 key_dist。
     *  - HID 走经典: 经典开启时保留 LINKKEY(0x0f)，原有 BLE→BR/EDR 密钥派生
     *    回连流程不变。 */
    {
        extern int ble_app_classic_enabled(void);
        extern uint8_t key_config_hid_transport(void);
        uint8_t kd = GAP_KDIST_ENCKEY | GAP_KDIST_IDKEY | GAP_KDIST_SIGNKEY;
        int ctkd_dual = ble_app_classic_enabled() &&
                        key_config_hid_transport() == KEY_CONFIG_HID_CLASSIC;
        if (ctkd_dual)
            kd |= GAP_KDIST_LINKKEY;
        connection_manager_set_key_dist(kd);
        rt_kprintf("[BLE HID] key_dist=0x%02x (%s)\n", kd,
                   ctkd_dual ? "HID classic, classic on, CTKD LK bit kept"
                             : "HID BLE or classic off, no LinkKey bit");
    }

    /* 诊断: 打印 SDK 从 Flash 恢复的配对设备数(KVDB 是否真的持久化了 bond) */
    {
        extern uint8_t connection_manager_get_bonded_devices(uint8_t *data);
        uint8_t _bond_buf[3 * 7 + 6];
        rt_memset(_bond_buf, 0, sizeof(_bond_buf));
        uint8_t _cnt = connection_manager_get_bonded_devices(_bond_buf);
        rt_kprintf("[BLE HID] boot: SDK bonded devices=%d\n", _cnt);
    }

    /* 12-24 v1.4.49: 恢复开机 BLE public 地址(NVDS 槽地址, TxAdd=0)。
     * 不能用 static random(TxAdd=1): Windows 会把 BLE 与 BR/EDR 当成两台不同设备，
     * 不会合并为双模设备容器，BLE 配对后 CTKD 派生的经典 linkkey 无法落到经典设备，
     * 经典连接认证时 PC 回 Key Missing。公共地址才能让 Windows 正常合并与 CTKD。 */
    rt_kprintf("[BLE HID] using BLE public addr from NVDS (peer type=public)\n");
    rt_thread_mdelay(30);
    rt_kprintf("[BLE HID] starting advertising...\n");
    ble_app_advertising_start();
}

/* 温启动兜底：从任意线程(含定时器线程)调用，向 HID 线程补发一次初始化请求。*/
void ble_hid_ensure_init(void)
{
    if (g_hid_env.mb_handle)
        rt_mb_send(g_hid_env.mb_handle, BLE_HID_FORCE_INIT);
}

static void ble_hid_main_thread(void *param)
{
    rt_uint32_t value;
    while (1) {
        rt_mb_recv(g_hid_env.mb_handle, &value, RT_WAITING_FOREVER);
        if (value == BLE_POWER_ON_IND || value == BLE_HID_FORCE_INIT) {
            /* BLE 电源开启指示 或 温启动兜底：注册服务并启动广播 */
            ble_hid_do_init();
        }
    }
}

void ble_bas_init(void) { rt_kprintf("[BLE HID] BAS init\n"); }
/* 断连清"已通知"缓存：重连后第一次刷新会补发一次当前电量（BAS 1.1：重连时值变化 shall notify，
 * 顺带让主机不必等下一次百分比跳变就能拿到最新值）。由 ble_app.c 在 BLE 断开时调用。 */
void ble_bas_reset_notify_state(void) { batt_ntf_level = 0xFF; }
void ble_bas_set_level(uint8_t percent) {
    if (percent > 100) percent = 100;
    batt_level = percent;                       /* 主机随时 Read 都能拿到最新值 */
    if (!(g_hid_env.is_connected && g_hid_env.bas_ntf_enabled && g_hid_env.bas_handle)) return;
    /* ★ 变化才通知（与 SDK 自带 BASS 的 ble_bass_notify_battery_lvl 同一策略）：
     * BAS 规范只要求"百分比变化时 shall notify"；数值没变还反复 notify 只会白白唤醒射频。
     * 写入失败不记账，下次刷新（60s 后）自然重试。 */
    if (percent == batt_ntf_level) return;
    sibles_value_t value = { .hdl = g_hid_env.bas_handle, .idx = BAS_IDX_BATT_LVL_VAL, .len = 1, .value = &batt_level };
    if (sibles_write_value(g_hid_env.conn_idx, &value) == value.len)
        batt_ntf_level = percent;
}

void ble_hid_init(void) {
    rt_kprintf("[BLE HID] init\n");
    g_hid_env.mb_handle = rt_mb_create("ble_hid", 8, RT_IPC_FLAG_FIFO);
    RT_ASSERT(g_hid_env.mb_handle);
    rt_thread_t tid = rt_thread_create("ble_hid", ble_hid_main_thread, RT_NULL, 4096, RT_THREAD_PRIORITY_MIDDLE - 1, 10);
    RT_ASSERT(tid);
    rt_thread_startup(tid);
}