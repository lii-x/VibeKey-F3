#ifndef __VK_SETTINGS_H__
#define __VK_SETTINGS_H__

#include <stdint.h>

/*
 * 设备级设置（整机唯一，不随蓝牙槽位变化）。
 *
 * 存储位置：0x1232C000 独立 4KB 页（4MB Flash 布局尾部空闲区）。
 *   KEY_CONFIG 槽1/2/3 = 0x12328000 / 0x1232A000 / 0x1232B000
 *   BT_SLOT            = 0x12329000
 *   本模块             = 0x1232C000（紧随键配置区之后）
 *
 * USB 音频模式：
 *   0 = 关（默认，升级后行为与旧固件一致；UAC 仍枚举，但麦克风只输出静音）
 *   1 = 开（C1 按住期间 USB 麦克风输出语音；主机未开流时不回退蓝牙）
 */
#define VK_USB_AUDIO_MODE_OFF  0u
#define VK_USB_AUDIO_MODE_ON   1u

void vk_settings_init(void);
uint8_t vk_settings_get_usb_audio_mode(void);
int vk_settings_set_usb_audio_mode(uint8_t mode);   /* 0=成功，负值=参数/持久化失败 */

#endif /* __VK_SETTINGS_H__ */
