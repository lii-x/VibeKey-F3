#ifndef __VK_SETTINGS_H__
#define __VK_SETTINGS_H__

#include <stdint.h>

/*
 * 设备级设置（整机唯一，不随蓝牙槽位变化）。
 *
 * 存储位置：0x1232E000 独立 4KB 页（4MB Flash 布局尾部空闲区）。
 *   KEY_CONFIG 槽1/2/3 = 0x12328000 / 0x1232A000 / 0x1232B000
 *   BT_SLOT            = 0x12329000
 *   KEY_CONFIG USB 槽4 = 0x1232D000（12-21 新增独立 USB 槽）
 *   MOUSE_BIAS         = 0x1232C000
 *   本模块             = 0x1232E000（12-21 从 C000 移出，避开 MOUSE_BIAS 同页冲突）
 *
 * USB 音频模式：
 *   0 = 关（蓝牙模式；UAC 仍枚举，但麦克风只输出静音；蓝牙协议栈正常启动）
 *   1 = 开（纯 USB 模式：不启动蓝牙，键鼠/语音都走 USB；主机未开流时不回退蓝牙）
 *   2 = AUTO（默认/未显式选择）：开机按 VBUS 是否插入自动决定 ——
 *       插着 USB 开机 → 默认 USB 麦克风模式(1)；没插 USB 开机 → 蓝牙模式(0)。
 *
 * 偏好(pref) 与 本次开机生效模式(active)：
 *   - 0x08 写入 0/1 会持久化用户显式选择（例如插着 USB 时在界面里选回蓝牙槽 → 存 0）。
 *   - 开机时调用 vk_settings_boot_resolve_usb_audio_mode(vbus, boot_key)：
 *       boot_key=1（开机按住 C1-C3/L1-L3 蓝牙选槽/配对键）→ 本次强制蓝牙模式(0)，不改偏好；
 *       boot_key=0 且 vbus=0 → 生效 0（蓝牙），并把显式偏好清回 AUTO（下次插线开机回到默认 USB 麦克风）；
 *       boot_key=0 且 vbus=1 → 生效 1（纯 USB 模式，不管旧偏好是否为 OFF）。
 *   - vk_settings_get_usb_audio_mode() 始终返回本次开机生效模式(0/1)。
 */
#define VK_USB_AUDIO_MODE_OFF  0u
#define VK_USB_AUDIO_MODE_ON   1u
#define VK_USB_AUDIO_MODE_AUTO 2u

void vk_settings_init(void);
void vk_settings_boot_resolve_usb_audio_mode(int vbus_plugged, int boot_key_pressed);   /* 开机按 VBUS 与是否按住蓝牙键决定生效模式，须在 vk_settings_init 后调用 */
uint8_t vk_settings_get_usb_audio_mode(void);
int vk_settings_set_usb_audio_mode(uint8_t mode);   /* 0=成功，负值=参数/持久化失败 */

#endif /* __VK_SETTINGS_H__ */
