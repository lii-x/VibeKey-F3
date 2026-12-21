#ifndef __USBD_VKHID_H__
#define __USBD_VKHID_H__

#include <stdint.h>

/*
 * USB HID 接口（复合设备第 5 个接口，键盘/多媒体/鼠标/触摸屏 四合一）。
 *
 * - 复用经典 HID 的报告描述符（cls_hid_desc.c，记录头 11B 之后即报告描述符本体）：
 *     键鼠模式（key_config_get_hid_mode()==0）-> cls_hid_desc_km  (172B)
 *     触摸板模式                              -> cls_hid_desc     (249B)
 *   报告 ID 与经典/BLE 完全一致：1=键盘 3=多媒体 4=鼠标 5=触摸屏（ID 2 空缺）。
 *   USB 中断 IN 报文在报告前加 1 字节 Report ID。
 * - 端点：IN 0x84（MUSB EP index 4，原有 0x02/0x85/0x86/0x87 之外的空闲 IN 端点），
 *   中断传输 64B / 1ms。
 * - 仅在「USB 麦克风模式」（蓝牙关停，g_vk_bt_disabled=1）下作为键鼠出口：
 *   vk_usb_hid_online() 为真时 ble_hid.c 把键盘/鼠标/多媒体/触摸发送转到这里。
 */

#define VK_USB_HID_IFACE        4u
#define VK_USB_HID_EP_IN        0x81u
#define VK_USB_HID_EP_MPS       64u
#define VK_USB_HID_EP_INTERVAL  4u      /* 4ms 轮询：鼠标 100Hz 足够，省总线开销 */

/* 接口(9) + HID(9) + 端点(7) = 25B */
#define USBD_VKHID_DESC_TOTAL_LEN 25u
/* HID 描述符里 wDescriptorLength 相对 HID 描述符起始的字节偏移 */
#define USBD_VKHID_HID_DESC_WLEN_OFF 7u

/* 12-22: 接口号可参数化 —— 蓝牙模式下 USB 不注册 UAC，HID 接口号从 4 变为 2 */
#define USBD_VKHID_DESC_BYTES_IFACE(n) \
    /* Interface: iface n, alt 0, 1 EP, class HID(3), sub 0, proto 0 (非 boot 协议, 走 Report) */ \
    0x09, 0x04, (n), 0x00, 0x01, 0x03, 0x00, 0x00, 0x00, \
    /* HID 1.11: bcdHID=0x0111, country 0, 1 descriptor: Report(0x22), len LE16 */ \
    0x09, 0x21, 0x11, 0x01, 0x00, 0x01, 0x22, 0xF9, 0x00, \
    /* Interrupt IN EP 0x84, 64B, bInterval=4ms */ \
    0x07, 0x05, VK_USB_HID_EP_IN, 0x03, 0x40, 0x00, VK_USB_HID_EP_INTERVAL
#define USBD_VKHID_DESC_BYTES USBD_VKHID_DESC_BYTES_IFACE(VK_USB_HID_IFACE)

/* hid_desc_in_cfg: 配置描述符里 HID 描述符(9B)的起始地址（用于改写 wDescriptorLength） */
void usbd_vkhid_init(uint8_t busid, uintptr_t reg_base, uint8_t *hid_desc_in_cfg);

/* 1 = USB HID 当前可用（处于 USB 麦克风模式且 USB 已配置），键鼠走 USB 出口 */
int  vk_usb_hid_online(void);

void vk_usb_hid_send_kb(uint8_t modifier, const uint8_t *keys, uint8_t len);
void vk_usb_hid_send_consumer(uint16_t bitmap);
void vk_usb_hid_send_mouse(uint8_t buttons, int8_t dx, int8_t dy, int8_t wheel);
void vk_usb_hid_send_touch(const uint8_t report[7]);

#endif /* __USBD_VKHID_H__ */