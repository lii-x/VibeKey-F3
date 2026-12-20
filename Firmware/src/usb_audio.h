#ifndef __USB_AUDIO_H__
#define __USB_AUDIO_H__

#include <stdint.h>

/*
 * USB 音频模式应用层：
 *   - 模式开关（设备级，默认关）
 *   - C1 按住说话的采集门控与静音渐变
 *   - 48kHz mono 16bit 采集通道（audio_server 本地录音）与 USB 帧环形缓冲
 *   - 状态/诊断（供 CONF 设置命令与 usba 调试命令）
 *
 * 数据流：codec ADC -> audio_server LOCAL_RECORD callback -> ring(4096 samples)
 *         -> USB ISO IN 完成中断拉取 48 samples/1ms -> UAC1 类发送 96B
 */

#define VK_USB_AUDIO_CONF_CAP_SUPPORTED   0x01u  /* bit0: 固件支持 USB 音频模式开关 */
#define VK_USB_AUDIO_CONF_CAP_USB_READY   0x02u  /* bit1: USB 已连接并完成配置 */
#define VK_USB_AUDIO_CONF_CAP_STREAM_ON   0x04u  /* bit2: 主机已选择 alt1（开流） */
#define VK_USB_AUDIO_CONF_CAP_SCO_ACTIVE  0x08u  /* bit3: 蓝牙通话占用麦克风 */
#define VK_USB_AUDIO_CONF_CAP_KEY_NOT_RDY 0x10u  /* bit4: 上次按键未成功走 USB（未开流/被通话占用） */
#define VK_USB_AUDIO_CONF_CAP_KEY_DOWN    0x20u  /* bit5: C1 当前按下 */
#define VK_USB_AUDIO_CONF_CAP_CAPTURE_ON  0x40u  /* bit6: 采集通道已打开 */
#define VK_USB_AUDIO_CONF_CAP_TONE_ON     0x80u  /* bit7: 调试测试音开启 */

typedef struct {
    uint8_t  mode;
    uint8_t  key_down;
    uint8_t  stream_on;
    uint8_t  stream_running;
    uint8_t  capture_on;
    uint8_t  sco_active;
    uint8_t  muted;
    uint8_t  tone_on;
    uint8_t  last_key_not_ready;
    uint32_t ring_used;
    uint32_t underrun_samples;
    uint32_t overrun_samples;
    uint32_t capture_opens;
    uint32_t stream_starts;
    uint32_t stream_packets;
} vk_usb_audio_status_t;

void vk_usb_audio_init(void);

/* C1 物理键状态（主线程调用；不阻塞） */
void vk_usb_audio_on_key(uint8_t down);

/* 设备级模式变化（CONF 命令/调试命令调用；模式已由 vk_settings 持久化） */
void vk_usb_audio_on_mode_changed(uint8_t mode);

/* UAC1 类回调（USB 中断上下文） */
void vk_usb_audio_on_stream_state(uint8_t on);
void vk_usb_audio_set_host_mute(uint8_t mute);
uint8_t vk_usb_audio_get_host_mute(void);
/* UAC1 Feature Unit 音量：有符号 Q8.8 dB，范围 -30.0 dB(0xE200) .. 0 dB(0x0000)，步进 1 dB */
#define VK_USB_AUDIO_VOL_MIN_Q8   (-30 * 256)
#define VK_USB_AUDIO_VOL_MAX_Q8   (0)
#define VK_USB_AUDIO_VOL_RES_Q8   (1 * 256)
void vk_usb_audio_set_host_volume(int16_t vol_q8);
int16_t vk_usb_audio_get_host_volume(void);
void vk_usb_audio_pcm_pull(int16_t *dst, uint32_t samples);

/* 状态与 CONF 设置命令响应 */
void vk_usb_audio_get_status(vk_usb_audio_status_t *st);
uint8_t vk_usb_audio_get_caps(void);
uint8_t vk_usb_audio_get_mode(void);
uint8_t vk_usb_audio_take_last_key_not_ready(void);  /* 读取并清除（当前不主动清除，GET 非破坏） */

#endif /* __USB_AUDIO_H__ */
