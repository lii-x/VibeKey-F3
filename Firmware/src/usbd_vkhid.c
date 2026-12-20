#include "usbd_core.h"
#include "usbd_vkhid.h"
#include "rtthread.h"
#include <rthw.h>
#include <stdlib.h>
#include <string.h>
#include "key_config.h"
#include "cls_hid_desc.h"

/* main.c 定义：1 = 当前处于 USB 麦克风模式，蓝牙栈未启动 */
extern volatile uint8_t g_vk_bt_disabled;

#define VKHID_Q_LEN      16       /* 待发报告队列（深度） */
#define VKHID_RPT_MAX    10       /* 单条 USB HID 报告最大字节（ID1 键盘 9B 最长） */
#define VKHID_RD_HDR_LEN 11       /* cls_hid_desc 记录头长度（之后才是报告描述符本体） */

typedef struct {
    uint8_t len;
    uint8_t data[VKHID_RPT_MAX];
} vkhid_pkt_t;

static struct usbd_interface s_intf;
static struct usbd_endpoint  s_ep;
static uint8_t s_busid = 0;

static volatile uint8_t s_configured = 0;
static volatile uint8_t s_in_flight  = 0;
static volatile uint32_t s_tx_done = 0, s_tx_err = 0;

static vkhid_pkt_t s_q[VKHID_Q_LEN];
static volatile uint8_t s_q_head = 0, s_q_tail = 0, s_q_cnt = 0;
/* 正在发送的那一条（xfer_buf 指向这里，完成前不能被覆盖） */
USB_NOCACHE_RAM_SECTION USB_MEM_ALIGNX static uint8_t s_tx_buf[VKHID_RPT_MAX];

/* 最近一次报告（GET_REPORT 用），均含 Report ID 前缀 */
static uint8_t s_last_kb[9];
static uint8_t s_last_cons[3];
static uint8_t s_last_ms[5];
static uint8_t s_last_tp[8];

int vk_usb_hid_online(void)
{
    return (g_vk_bt_disabled && s_configured) ? 1 : 0;
}

/* 调用方须已关中断 */
static void vkhid_kick_locked(void)
{
    if (!s_configured || s_in_flight || s_q_cnt == 0)
        return;
    uint8_t t = s_q_tail;
    uint8_t n = s_q[t].len;
    if (n > VKHID_RPT_MAX) n = VKHID_RPT_MAX;
    memcpy(s_tx_buf, s_q[t].data, n);
    s_in_flight = 1;   /* 先置位：写完立即可能进 ISR 完成回调 */
    int r = usbd_ep_start_write(s_busid, VK_USB_HID_EP_IN, s_tx_buf, n);
    if (r == 0) {
        s_q_tail = (uint8_t)((t + 1) % VKHID_Q_LEN);
        s_q_cnt--;
    } else {
        s_in_flight = 0;
        s_tx_err++;
    }
}

static void vkhid_enqueue(const uint8_t *data, uint8_t len)
{
    if (len == 0 || len > VKHID_RPT_MAX)
        return;
    rt_base_t lvl = rt_hw_interrupt_disable();
    if (s_configured) {
        if (s_q_cnt >= VKHID_Q_LEN) {
            /* 队列满：丢最旧一条（HID 状态型报告，保最新） */
            s_q_tail = (uint8_t)((s_q_tail + 1) % VKHID_Q_LEN);
            s_q_cnt--;
        }
        uint8_t h = s_q_head;
        s_q[h].len = len;
        memcpy(s_q[h].data, data, len);
        s_q_head = (uint8_t)((h + 1) % VKHID_Q_LEN);
        s_q_cnt++;
        vkhid_kick_locked();
    }
    rt_hw_interrupt_enable(lvl);
}

static void vkhid_ep_in_cb(uint8_t busid, uint8_t ep, uint32_t nbytes)
{
    (void)busid; (void)ep; (void)nbytes;
    rt_base_t lvl = rt_hw_interrupt_disable();
    s_in_flight = 0;
    s_tx_done++;
    vkhid_kick_locked();
    rt_hw_interrupt_enable(lvl);
}

static void vkhid_notify(uint8_t busid, uint8_t event, void *arg)
{
    (void)busid; (void)arg;
    switch (event) {
    case USBD_EVENT_CONFIGURED:
    case USBD_EVENT_RESUME:
        /* 复位/重新枚举后清空队列，等主机重新配置再发 */
        {
            rt_base_t lvl = rt_hw_interrupt_disable();
            s_configured = 1;
            s_in_flight = 0;
            s_q_head = s_q_tail = s_q_cnt = 0;
            rt_hw_interrupt_enable(lvl);
        }
        break;
    case USBD_EVENT_RESET:
    case USBD_EVENT_DEINIT:
    case USBD_EVENT_SUSPEND:
        {
            rt_base_t lvl = rt_hw_interrupt_disable();
            s_configured = 0;
            s_in_flight = 0;
            s_q_head = s_q_tail = s_q_cnt = 0;
            rt_hw_interrupt_enable(lvl);
        }
        break;
    default:
        break;
    }
}

/* HID 类请求（bmRequestType=0x21/0xA1 给接口 4） */
static int vkhid_class_req(uint8_t busid, struct usb_setup_packet *setup, uint8_t **data, uint32_t *len)
{
    (void)busid;
    switch (setup->bRequest) {
    case 0x0A:   /* SET_IDLE：接受（不发周期性空闲报告） */
    case 0x0B:   /* SET_PROTOCOL：接受（Report Protocol） */
        *len = 0;
        return 0;
    case 0x09:   /* SET_REPORT（键盘 LED 等 Output 报告）：接受不解析，数据由核心读走 */
        return 0;
    case 0x01: { /* GET_REPORT：返回最近一次报告 */
        const uint8_t *src = NULL;
        uint32_t n = 0;
        switch (setup->wValue & 0xFF) {
        case 0x01: src = s_last_kb;   n = sizeof(s_last_kb);   break;
        case 0x03: src = s_last_cons; n = sizeof(s_last_cons); break;
        case 0x04: src = s_last_ms;   n = sizeof(s_last_ms);   break;
        case 0x05: src = s_last_tp;   n = sizeof(s_last_tp);   break;
        default: return -1;
        }
        if (setup->wLength < n) n = setup->wLength;
        memcpy(*data, src, n);
        *len = n;
        return 0;
    }
    default:
        return -1;
    }
}

void usbd_vkhid_init(uint8_t busid, uintptr_t reg_base, uint8_t *hid_desc_in_cfg)
{
    (void)reg_base;
    s_busid = busid;
    s_configured = 0;
    s_in_flight = 0;
    s_tx_done = 0;
    s_tx_err = 0;
    s_q_head = s_q_tail = s_q_cnt = 0;
    memset(s_last_kb, 0, sizeof(s_last_kb));
    memset(s_last_cons, 0, sizeof(s_last_cons));
    memset(s_last_ms, 0, sizeof(s_last_ms));
    memset(s_last_tp, 0, sizeof(s_last_tp));

    uint8_t tp = (key_config_get_hid_mode() == KEY_CONFIG_HID_MODE_TP) ? 1 : 0;
    const uint8_t *rd = tp ? (cls_hid_desc + VKHID_RD_HDR_LEN)
                           : (cls_hid_desc_km + VKHID_RD_HDR_LEN);
    uint32_t rd_len = tp ? (CLS_HID_DESC_LEN - VKHID_RD_HDR_LEN)
                         : (CLS_HID_DESC_KM_LEN - VKHID_RD_HDR_LEN);

    memset(&s_intf, 0, sizeof(s_intf));
    memset(&s_ep, 0, sizeof(s_ep));
    s_intf.class_interface_handler = vkhid_class_req;
    s_intf.notify_handler = vkhid_notify;
    s_intf.hid_report_descriptor = rd;
    s_intf.hid_report_descriptor_len = rd_len;
    s_ep.ep_addr = VK_USB_HID_EP_IN;
    s_ep.ep_cb = vkhid_ep_in_cb;

    if (hid_desc_in_cfg) {
        hid_desc_in_cfg[USBD_VKHID_HID_DESC_WLEN_OFF]     = (uint8_t)(rd_len & 0xFF);
        hid_desc_in_cfg[USBD_VKHID_HID_DESC_WLEN_OFF + 1] = (uint8_t)((rd_len >> 8) & 0xFF);
    }

    usbd_add_interface(busid, &s_intf);
    usbd_add_endpoint(busid, &s_ep);
    rt_kprintf("[VKHID] init ok: iface=%u ep=0x%02x mps=%u interval=%ums report=%uB (%s)\n",
               (unsigned)VK_USB_HID_IFACE, (unsigned)VK_USB_HID_EP_IN,
               (unsigned)VK_USB_HID_EP_MPS, (unsigned)VK_USB_HID_EP_INTERVAL,
               (unsigned)rd_len, tp ? "TP" : "KM");
}

/* ---- 报告发送（Report ID 前缀 + 报告体） ---- */
void vk_usb_hid_send_kb(uint8_t modifier, const uint8_t *keys, uint8_t len)
{
    uint8_t rpt[9];
    rpt[0] = 0x01;
    rpt[1] = modifier;
    rpt[2] = 0x00;
    for (int i = 0; i < 6; i++)
        rpt[3 + i] = (i < len && keys) ? keys[i] : 0x00;
    memcpy(s_last_kb, rpt, sizeof(rpt));
    vkhid_enqueue(rpt, sizeof(rpt));
}

void vk_usb_hid_send_consumer(uint16_t bitmap)
{
    uint8_t rpt[3];
    rpt[0] = 0x03;
    rpt[1] = (uint8_t)(bitmap & 0xFF);
    rpt[2] = (uint8_t)((bitmap >> 8) & 0xFF);
    memcpy(s_last_cons, rpt, sizeof(rpt));
    vkhid_enqueue(rpt, sizeof(rpt));
}

void vk_usb_hid_send_mouse(uint8_t buttons, int8_t dx, int8_t dy, int8_t wheel)
{
    uint8_t rpt[5];
    rpt[0] = 0x04;
    rpt[1] = buttons;
    rpt[2] = (uint8_t)dx;
    rpt[3] = (uint8_t)dy;
    rpt[4] = (uint8_t)wheel;
    memcpy(s_last_ms, rpt, sizeof(rpt));
    vkhid_enqueue(rpt, sizeof(rpt));
}

/* report: ble_hid 组好的 7B 触摸屏报告（不含 Report ID） */
void vk_usb_hid_send_touch(const uint8_t report[7])
{
    uint8_t rpt[8];
    rpt[0] = 0x05;
    memcpy(&rpt[1], report, 7);
    memcpy(s_last_tp, rpt, sizeof(rpt));
    vkhid_enqueue(rpt, sizeof(rpt));
}

/* ---------------- 调试命令：usbhid ---------------- */
static int cmd_usbhid(int argc, char **argv)
{
    extern void ble_hid_mouse_move(int16_t dx, int16_t dy, uint8_t button);
    extern void ble_hid_keyboard_press_key(uint8_t modifier, uint8_t keycode);
    extern void ble_hid_keyboard_release_key(uint8_t modifier, uint8_t keycode);

    if (argc >= 4 && rt_strcmp(argv[1], "mouse") == 0) {
        int dx = atoi(argv[2]), dy = atoi(argv[3]);
        rt_kprintf("[VKHID] mouse %d %d online=%d cfg=%d q=%u inflight=%d\n",
                   dx, dy, vk_usb_hid_online(), (int)s_configured,
                   (unsigned)s_q_cnt, (int)s_in_flight);
        ble_hid_mouse_move((int16_t)dx, (int16_t)dy, 0);
    } else if (argc >= 3 && rt_strcmp(argv[1], "key") == 0) {
        uint8_t k = (uint8_t)strtol(argv[2], RT_NULL, 0);
        rt_kprintf("[VKHID] key 0x%02x online=%d\n", (unsigned)k, vk_usb_hid_online());
        ble_hid_keyboard_press_key(0, k);
        ble_hid_keyboard_release_key(0, k);
    } else {
        rt_kprintf("[VKHID] online=%d configured=%d inflight=%d q=%u bt_disabled=%d\n",
                   vk_usb_hid_online(), (int)s_configured, (int)s_in_flight,
                   (unsigned)s_q_cnt, (int)g_vk_bt_disabled);
        rt_kprintf("  tx_done=%u tx_err=%u\n", (unsigned)s_tx_done, (unsigned)s_tx_err);
        rt_kprintf("  last_kb=%02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
                   s_last_kb[0], s_last_kb[1], s_last_kb[2], s_last_kb[3], s_last_kb[4],
                   s_last_kb[5], s_last_kb[6], s_last_kb[7], s_last_kb[8]);
        rt_kprintf("  last_ms=%02x %02x %02x %02x %02x\n",
                   s_last_ms[0], s_last_ms[1], s_last_ms[2], s_last_ms[3], s_last_ms[4]);
        rt_kprintf("usage: usbhid | usbhid mouse <dx> <dy> | usbhid key <usage>\n");
    }
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_usbhid, usbhid, USB HID debug: status | mouse dx dy | key usage);