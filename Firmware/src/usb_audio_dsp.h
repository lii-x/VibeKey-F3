#ifndef __USB_AUDIO_DSP_H__
#define __USB_AUDIO_DSP_H__

#include <stdint.h>

/* USB 麦克风（UAC1 采集）音频增强链
 *
 * v1.3.87 默认开启的实际链路（48k 采集域，10ms 帧，再交给 usb_audio.c 重采样到 USB 32k）：
 *   48k PCM -> HPF 120Hz -> peaking 280Hz -2dB -> presence peaking 3kHz +6dB(Q0.85)
 *           -> high-shelf 9kHz -3dB(S0.7) -> 固定增益 +8dB -> lookahead 峰值限幅(0.89FS, 1 块前瞻)
 * 参考开源 USB mic / 语音增强常用做法：高通 + 适度 presence EQ + 防削波限幅；
 * 默认关闭 16k 域 WebRTC NSX（只支持 16k，会砍掉 8k 以上频带，需要时 usba ns 0..3）。
 * 开关/调参命令（MSH）：usba dsp <0|1> / usba ns <0..3|off> / usba agc <dB 0..24> / usba eq <0..12> / usba mid <0..6>
 */

void     vk_usb_dsp_open(void);     /* 创建 NS/AGC 实例并复位状态（采集打开时调用） */
void     vk_usb_dsp_close(void);    /* 释放实例（采集关闭时调用） */
void     vk_usb_dsp_reset(void);    /* 只复位滤波/缓冲状态 */

/* 处理一块 48k 输入（n=160 样本 = 3.33ms）。
 * 每凑满 3 块（480 样本 = 10ms）跑一次增强链（HPF/EQ/增益/限幅），结果（480 样本）写入 out 并返回 480；
 * 未凑满返回 0（out 无数据）。返回 0 且 dsp 关闭时由调用方直通原数据。 */
uint32_t vk_usb_dsp_process(const int16_t *in, int16_t *out, uint32_t n);

/* 运行时参数（默认值见 .c） */
uint8_t vk_usb_dsp_enabled(void);
void    vk_usb_dsp_set_enabled(uint8_t en);
int     vk_usb_dsp_get_ns_level(void);      /* -1 = NS 关 */
void    vk_usb_dsp_set_ns_level(int level); /* 0..3, <0 关 */
int     vk_usb_dsp_get_agc_db(void);        /* 0 = AGC 关 */
void    vk_usb_dsp_set_agc_db(int db);      /* 0..24 */
int     vk_usb_dsp_get_eq_db(void);         /* presence 3kHz 提升 dB（0..12，默认 6） */
void    vk_usb_dsp_set_eq_db(int db);       /* 0..12 dB；运行时重建 EQ 系数 */
int     vk_usb_dsp_get_mid_db(void);        /* 280Hz 低中频衰减 dB（0..6） */
void    vk_usb_dsp_set_mid_db(int db);      /* 0=不衰减 */

/* 统计（usba 状态行显示用） */
typedef struct {
    uint32_t frames;        /* 已处理 10ms 帧数 */
    int16_t  in_db_x10;     /* 输入 RMS（0.1 dBFS） */
    int16_t  out_db_x10;    /* 输出 RMS（0.1 dBFS） */
    int16_t  peak_in;       /* 输入峰值 */
    int16_t  peak_out;      /* 输出峰值 */
    uint32_t agc_sat;       /* 限幅器介入的块数（10ms 块） */
} vk_usb_dsp_stat_t;

void vk_usb_dsp_get_stat(vk_usb_dsp_stat_t *st);

#endif /* __USB_AUDIO_DSP_H__ */