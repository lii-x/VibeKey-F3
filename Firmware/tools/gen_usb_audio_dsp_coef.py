# -*- coding: utf-8 -*-
"""设计 USB 麦克风 DSP 用的 3 倍抽取/插值多相 FIR（48k <-> 16k）并把 Q15 系数表写到 usb_audio_dsp_coef.h"""
import numpy as np

FS = 48000
N = 96            # 总抽头数（3 相 x 32 抽头）
FC = 7000.0       # 截止频率 Hz
BETA = 5.5        # Kaiser 窗 beta（约 -60dB 阻带）

def bessel_i0(x):
    s = 1.0
    t = 1.0
    for k in range(1, 40):
        t *= (x / 2.0) ** 2 / (k * k)
        s += t
        if t < 1e-12 * s:
            break
    return s

def design():
    n = np.arange(N)
    m = n - (N - 1) / 2.0
    fc_n = FC / FS
    h = 2 * fc_n * np.sinc(2 * fc_n * m)          # 理想低通，DC 增益 = 1
    w = np.i0(BETA * np.sqrt(np.clip(1 - (2 * n / (N - 1) - 1) ** 2, 0, None))) / np.i0(BETA)
    h = h * w
    h = h / h.sum()                               # 精确归一化 DC 增益 = 1（抽取用）
    return h

def q15(h, gain=1.0):
    v = np.round(h * gain * 32768.0).astype(np.int64)
    return v

def main():
    h = design()
    dec = q15(h, 1.0)
    up = q15(h, 3.0)
    assert int(dec.sum()) == 32768 or abs(int(dec.sum()) - 32768) <= 3, dec.sum()
    # 频响检查（用 Q15 量化后的系数）
    H = np.fft.rfft(dec / 32768.0, 4096)
    f = np.fft.rfftfreq(4096, 1 / FS)
    def db(freq):
        i = int(np.argmin(np.abs(f - freq)))
        return 20 * np.log10(abs(H[i]) + 1e-12)
    print("DC sum dec=%d up=%d" % (dec.sum(), up.sum()))
    print("resp: 1k=%.3fdB 3k=%.3fdB 5k=%.3fdB 6k=%.3fdB 7k=%.3fdB 8k=%.2fdB 9k=%.2fdB 10k=%.2fdB 12k=%.2fdB 16k=%.2fdB" % (
        db(1000), db(3000), db(5000), db(6000), db(7000), db(8000), db(9000), db(10000), db(12000), db(16000)))
    peak = max(abs(int(x)) for x in up)
    print("up peak=%d (int16 max 32767)" % peak)
    assert peak <= 32767
    # 3 相分解：抽取 phase r 用 dec[3j+r]；插值 phase r 用 up[3j+r]
    out = []
    out.append("/* 自动生成：tools/gen_usb_audio_dsp_coef.py（勿手改）")
    out.append(" * 3 倍抽取/插值多相 FIR：N=%d, fs=%d, fc=%.0fHz, Kaiser beta=%.1f" % (N, FS, FC, BETA))
    out.append(" * dec_h: DC 增益 1（48k->16k 抗混叠）; up_h: DC 增益 3（16k->48k 抗镜像） */")
    out.append("#ifndef __USB_AUDIO_DSP_COEF_H__")
    out.append("#define __USB_AUDIO_DSP_COEF_H__")
    out.append("#include <stdint.h>")
    out.append("#define VK_DSP_PHASES   3")
    out.append("#define VK_DSP_TAPS_P   32")
    out.append("#define VK_DSP_TAPS     (VK_DSP_PHASES * VK_DSP_TAPS_P)")
    out.append("")
    out.append("/* 抽取：y[m] = sum_{k=0}^{95} dec_h[k] * x[3m-k] */")
    out.append("static const int16_t vk_dec_h[VK_DSP_TAPS] = {")
    for i in range(0, N, 12):
        out.append("    " + ", ".join("%6d" % int(v) for v in dec[i:i + 12]) + ",")
    out.append("};")
    out.append("")
    out.append("/* 插值：y[3p+r] = sum_{j=0}^{31} up_h[3j+r] * x[p-j] */")
    out.append("static const int16_t vk_up_h[VK_DSP_TAPS] = {")
    for i in range(0, N, 12):
        out.append("    " + ", ".join("%6d" % int(v) for v in up[i:i + 12]) + ",")
    out.append("};")
    out.append("#endif /* __USB_AUDIO_DSP_COEF_H__ */")
    open(r"A:\VibeKey-F3\Firmware\src\usb_audio_dsp_coef.h", "w", encoding="utf-8", newline="\n").write("\n".join(out) + "\n")
    print("written usb_audio_dsp_coef.h")

if __name__ == "__main__":
    main()