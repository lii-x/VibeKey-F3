#ifndef __BT_VOICE_DSP_H__
#define __BT_VOICE_DSP_H__

#include <stdint.h>

/*
 * 蓝牙 HFP 上行语音增强（AUDIO_TYPE_BT_VOICE，编码前 PCM）。
 *
 * 插在 sdk/middleware/audio/audio_voice_proc/audio_3a.c 的 audio_3a_uplink()：
 *   WebRTC 3A(AECM/NSX/AGC) → 上行静音门 → [本模块] → bt_voice_encode_process()
 *
 * v1.3.88 默认开启；按采样率自动切换系数（不改变采样率/带宽）：
 *   8k  CVSD : HPF 120 → 250Hz -2dB → presence 1.6kHz +3dB → 即时峰值限幅 0.89FS
 *   16k mSBC : HPF 120 → 280Hz -2dB → presence 2.0kHz +4dB → shelf 6.5kHz -2dB → 限幅
 *   32k      : HPF 120 → 280Hz -2dB → presence 2.5kHz +4dB → shelf 7.0kHz -2dB → 限幅
 * 注意：不追加固定增益（SDK 上行 AGC 已在工作），限幅无额外帧延迟（不能像 USB 那样前瞻 10ms）。
 * 运行时命令：btvdsp [0|1] 开关/查看。
 */
void bt_uplink_dsp_process(int16_t *pcm, int nsamples, uint32_t samplerate);
void bt_uplink_dsp_set_enabled(uint8_t en);
uint8_t bt_uplink_dsp_enabled(void);

#endif /* __BT_VOICE_DSP_H__ */