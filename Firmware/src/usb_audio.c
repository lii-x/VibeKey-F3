#include "usb_audio.h"
#include "usbd_uac1.h"
#include "vk_settings.h"
#include "usb_audio_dsp.h"
#include "rtthread.h"
#include "audio_server.h"
#include <string.h>
#include <stdlib.h>
#include <math.h>

/* v1.3.86: ADC 采集保持在 48k，USB UAC 输出降到 32k/64B（SF32LB52 端点 TX FIFO 仅 64B），
 * pull 里按 48k→32k 分数重采样（base_step=1.5）。 */
#define VK_USB_AUDIO_RATE_HZ        USBD_UAC1_RATE_HZ
#define VK_CAPTURE_RATE_HZ          48000u
#define VK_RESAMPLE_BASE_Q16        ((VK_CAPTURE_RATE_HZ * 65536u) / VK_USB_AUDIO_RATE_HZ)
#define VK_TONE_LEN                 (VK_USB_AUDIO_RATE_HZ / 1000u)
#define VK_USB_AUDIO_RING_SAMPLES   4096u   /* 85.3ms @48k mono（采集域），2 的幂 */
#define VK_USB_AUDIO_RING_MASK      (VK_USB_AUDIO_RING_SAMPLES - 1u)
#define VK_USB_AUDIO_TAIL_MS        45u     /* 松开 C1 后保留采集/淡出的尾巴 */
#define VK_USB_AUDIO_STACK_SIZE     4096u
#define VK_USB_AUDIO_THREAD_PRIO    16

#define VK_GAIN_MAX                 32768
#define VK_RAMP_IN_STEP             (VK_GAIN_MAX / (USBD_UAC1_FRAME_SAMPLES * 6))    /* 6ms 淡入 */
#define VK_RAMP_OUT_STEP            (VK_GAIN_MAX / (USBD_UAC1_FRAME_SAMPLES * 15))   /* 15ms 淡出 */
/* v1.3.74: 采集时钟与主机 SOF 有 ppm 级偏差、回调成块还带抖动。旧方案“水位超过 32ms 就每帧
 * 丢 1 个样本”会在水位越过阈值时以 1kHz 频率连续丢样 → 1ms 周期跳变 → 频谱 1k/2k/3k.. 梳状
 * 蜂鸣（用户反馈的“电流音”）。改为分数读指针按水位误差微调步长（±0.2% 内，线性插值），
 * 平滑吸收漂移/抖动，不再丢样。 */
#define VK_RING_TARGET_SAMPLES      1440u   /* 30ms 水位目标 */
#define VK_RATE_ADJ_Q16_MAX         983     /* 步长微调上限 ±1.5% (Q16)：实测采集 47.66k~47.9k/s（-0.2%~-0.7%） */
#define VK_MISS_HOLD_MAX            480u    /* 10ms：连续缺样本超过则不再保持旧样本，防长静音变直流 */

extern volatile uint8_t g_sco_active;   /* ble_app.c：蓝牙 SCO 通话进行中 */
extern volatile int usb_on;             /* main.c：USB 控制器已使能 */
extern volatile uint8_t g_usb_configured; /* dfu_device.c：主机已 SET_CONFIGURATION */
extern int usb_ota_in_progress(void);     /* dfu_device.c：USB OTA 进行中时暂停音频采集 */

/* ---------------- 环形缓冲（单生产者：音频服务线程；单消费者：USB ISR） ---------------- */
static int16_t s_ring[VK_USB_AUDIO_RING_SAMPLES];
static volatile uint32_t s_ring_w = 0;   /* 累计写入样本数（单调递增，回绕安全） */
static volatile uint32_t s_ring_r = 0;   /* 累计读出样本数（整数部分） */
static uint32_t s_ring_frac_q16 = 0;     /* 仅 USB ISR：分数读指针小数部分（Q16） */
static int32_t  s_rate_adj_q16 = 0;      /* 仅 USB ISR：最近一次步长微调量（调试用） */

static volatile uint32_t s_underrun_samples = 0;
static volatile uint32_t s_overrun_samples = 0;
static volatile uint32_t s_capture_opens = 0;
static volatile uint32_t s_stream_starts = 0;
static volatile uint32_t s_stream_packets = 0;

static uint32_t ring_used_raw(void)
{
    return s_ring_w - s_ring_r;
}

static void ring_reset(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    s_ring_w = 0;
    s_ring_r = 0;
    s_ring_frac_q16 = 0;
    s_rate_adj_q16 = 0;
    rt_hw_interrupt_enable(level);
}

/* 保留最新的 n 个样本（丢掉更旧的），用于主机开流瞬间：常开麦时环形缓冲里
 * 一直存着 85ms 前的旧声音，开流时只留最新一小段，既不带旧声也不致开头欠载。 */
static void ring_trim_keep(uint32_t n)
{
    rt_base_t level = rt_hw_interrupt_disable();
    uint32_t w = s_ring_w;
    if ((w - s_ring_r) > n)
        s_ring_r = w - n;
    rt_hw_interrupt_enable(level);
}

static void ring_push(const int16_t *src, uint32_t n)
{
    if (src == RT_NULL || n == 0)
        return;

    rt_base_t level = rt_hw_interrupt_disable();
    uint32_t w = s_ring_w;
    uint32_t r = s_ring_r;
    uint32_t used = w - r;
    uint32_t dropped = 0;

    if (used + n > VK_USB_AUDIO_RING_SAMPLES) {
        dropped = used + n - VK_USB_AUDIO_RING_SAMPLES;
        r += dropped;   /* 丢最旧样本，保持低延迟 */
    }
    for (uint32_t i = 0; i < n; i++)
        s_ring[(w + i) & VK_USB_AUDIO_RING_MASK] = src[i];
    s_ring_w = w + n;
    s_ring_r = r;
    rt_hw_interrupt_enable(level);

    if (dropped) {
        uint32_t prev = s_overrun_samples;
        s_overrun_samples = prev + dropped;
    }
}

/* ---------------- 状态（跨线程/中断的均用 volatile） ---------------- */
static volatile uint8_t  s_mode = VK_USB_AUDIO_MODE_OFF;
static volatile uint8_t  s_key_down = 0;
static volatile uint8_t  s_stream_on = 0;
static volatile uint8_t  s_host_muted = 0;
static volatile int16_t  s_host_volume_q8 = 0;   /* Q8.8 dB, 0 = 0dB, -30*256 = 静音下限(-30dB) */
static volatile uint8_t  s_capture_on = 0;
static volatile uint8_t  s_tone_on = 0;
static volatile uint8_t  s_session_delivered = 0;
static volatile uint8_t  s_last_key_not_ready = 0;
static volatile uint8_t  s_stream_running = 0;

static volatile int32_t  s_gain = 0;
static volatile uint32_t s_tone_phase = 0;
static int16_t  s_last_sample = 0;   /* 仅 USB ISR 访问：欠载时保持上一输出样本，避免硬切零 */
static uint32_t s_miss_streak = 0;   /* 连续缺失样本计数（USB ISR） */

static int16_t s_tone_tab[VK_TONE_LEN];
static int32_t s_vol_gain_tab[31];  /* -30..0 dB -> Q15 线性增益 */
static audio_client_t s_capture_client = RT_NULL;
static rt_thread_t s_thread = RT_NULL;

/* ---------------- 采集回调（audio_server 线程上下文） ---------------- */
static volatile uint32_t s_cb_cnt = 0;    /* 回调次数（调试） */
static volatile uint32_t s_cb_odd = 0;    /* data_len/2 != 160 的次数 */
static volatile uint32_t s_cb_lastn = 0;  /* 最近一次块样本数 */
static volatile uint32_t s_cb_maxn = 0;   /* 最大块样本数 */
static volatile uint32_t s_cb_in = 0;     /* 回调累计输入样本（调试） */
static volatile uint32_t s_cb_out = 0;    /* 回调累计推入 ring 的样本（调试） */
static int usb_audio_record_cb(audio_server_callback_cmt_t cmd, void *userdata, uint32_t reserved)
{
    (void)userdata;
    if (cmd == as_callback_cmd_data_coming) {
        const audio_server_coming_data_t *p = (const audio_server_coming_data_t *)reserved;
        if (p && p->data && p->data_len >= 2) {
            uint32_t n = p->data_len / 2u;
            s_cb_cnt++;
            s_cb_lastn = n;
            if (n > s_cb_maxn) s_cb_maxn = n;
            if (n != 160u) s_cb_odd++;
            s_cb_in += n;
            if (vk_usb_dsp_enabled()) {
                /* 音频增强链：48k 高通 -> 16k WebRTC NS+AGC -> 插值回 48k（10ms 块，见 usb_audio_dsp.c） */
                static int16_t dsp_out[480];
                uint32_t got = vk_usb_dsp_process((const int16_t *)p->data, dsp_out, n);
                if (got) {
                    ring_push(dsp_out, got);
                    s_cb_out += got;
                }
            } else {
                ring_push((const int16_t *)p->data, n);
                s_cb_out += n;
            }
        }
    }
    return 0;
}

/* ---------------- 音频服务线程：采集通道生命周期 ---------------- */
static int capture_open(void)
{
    if (s_capture_on || s_capture_client)
        return 1;

    audio_parameter_t pa;
    memset(&pa, 0, sizeof(pa));
    pa.write_samplerate = VK_CAPTURE_RATE_HZ;
    pa.write_channnel_num = 1;
    pa.write_bits_per_sample = 16;
    pa.write_cache_size = 0;
    pa.read_samplerate = VK_CAPTURE_RATE_HZ;
    pa.read_channnel_num = 1;
    pa.read_bits_per_sample = 16;
    pa.read_cache_size = 0;
    pa.read_which_mic = AUDIO_MIC0_ONLY;
    pa.is_need_3a = 0;              /* 无扬声器场景不做 3A：AEC 无回声路径，避免额外延迟/开销 */
    pa.disable_uplink_agc = 1;

    ring_reset();
    vk_usb_dsp_open();   /* 创建 WebRTC NS/AGC 实例并复位 DSP 状态（每会话全新启动） */
    audio_client_t c = audio_open(AUDIO_TYPE_LOCAL_RECORD, AUDIO_RX, &pa, usb_audio_record_cb, RT_NULL);
    if (c == RT_NULL) {
        rt_kprintf("[USBA] capture open FAILED (rate=%u)\n", (unsigned)VK_CAPTURE_RATE_HZ);
        vk_usb_dsp_close();
        return 0;
    }
    s_capture_client = c;
    s_capture_on = 1;
    s_capture_opens++;
    rt_kprintf("[USBA] capture opened #%u (%uk mono 16bit, usb %uk)\n",
               (unsigned)s_capture_opens, (unsigned)(VK_CAPTURE_RATE_HZ / 1000u),
               (unsigned)(VK_USB_AUDIO_RATE_HZ / 1000u));
    return 1;
}

static void capture_close(void)
{
    if (!s_capture_client) {
        s_capture_on = 0;
        return;
    }
    audio_client_t c = s_capture_client;
    s_capture_client = RT_NULL;
    s_capture_on = 0;
    audio_close(c);
    vk_usb_dsp_close();
    ring_reset();
    rt_kprintf("[USBA] capture closed\n");
}

/* 12-24: 不再常开麦 —— 只有主机实际把 UAC 流切到 alt=1（s_stream_on）才开采集。
 * 以前只要 USB mic 模式 ON + USB 配置好就常开，主机没开麦时也持续采集，
 * 结果 OTA 走 CDC 占用 USB 时音频管道堆满（--audio pipe full）后 audprc 读空，
 * audio_server 反复打印 read error len=0。USB OTA 期间也主动暂停采集，避免抢带宽。 */
static int capture_wanted(void)
{
    if (s_mode != VK_USB_AUDIO_MODE_ON)
        return 0;
    if (!s_stream_on)
        return 0;
    if (!usb_on || !g_usb_configured)
        return 0;
    if (g_sco_active)
        return 0;
    if (usb_ota_in_progress())
        return 0;
    return 1;
}

static void usb_audio_thread_entry(void *param)
{
    (void)param;
    while (1) {
        int want = capture_wanted();
        if (want && !s_capture_on) {
            if (!capture_open())
                rt_thread_mdelay(100);   /* 打开失败（如通话切换瞬间）退避重试，避免刷屏 */
        } else if (!want && s_capture_on) {
            capture_close();
        }
        rt_thread_mdelay(5);
    }
}

/* ---------------- UAC1 数据面（USB 中断上下文） ---------------- */
static inline int16_t clamp16(int32_t v)
{
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

static inline int32_t host_vol_gain_q15(void)
{
    int32_t db = ((int32_t)s_host_volume_q8 + 128) >> 8;   /* 量化到 1 dB 档位，避免 ISR 内浮点 */
    if (db < -30) db = -30;
    if (db > 0) db = 0;
    return s_vol_gain_tab[db + 30];
}

void vk_usb_audio_pcm_pull(int16_t *dst, uint32_t samples)
{
    if (dst == RT_NULL || samples == 0)
        return;

    uint8_t tone = (s_tone_on && s_stream_on && !s_host_muted) ? 1 : 0;
    int32_t target = 0;
    int32_t vol = host_vol_gain_q15();

    if (!s_host_muted) {
        if (tone)
            target = VK_GAIN_MAX;
        else if (s_mode == VK_USB_AUDIO_MODE_ON && s_stream_on && !g_sco_active)
            target = VK_GAIN_MAX;   /* v1.3.70: 麦克风模式常开，主机一开流就出声 */
    }

    if (tone) {
        /* 1 kHz 单音：输出采样率下每周期 VK_TONE_LEN 点；测试时直接过增益渐变，不消耗采集环形缓冲。 */
        int32_t gain = s_gain;
        uint32_t ph = s_tone_phase;
        for (uint32_t i = 0; i < samples; i++) {
            if (gain < target) gain += VK_RAMP_IN_STEP;
            else if (gain > target) gain -= VK_RAMP_OUT_STEP;
            if (gain < 0) gain = 0;
            if (gain > VK_GAIN_MAX) gain = VK_GAIN_MAX;
            int32_t v = ((int32_t)s_tone_tab[ph % VK_TONE_LEN] * gain) >> 15;
            v = (v * vol) >> 15;
            dst[i] = clamp16(v);
            ph++;
        }
        s_gain = gain;
        s_tone_phase = ph;
        s_stream_packets++;
        return;
    }

    if (!s_stream_on)
        target = 0;

    if (target == 0 && s_gain == 0) {
        memset(dst, 0, samples * sizeof(int16_t));
        return;
    }

    int16_t tmp[USBD_UAC1_FRAME_SAMPLES];
    uint32_t n = (samples <= USBD_UAC1_FRAME_SAMPLES) ? samples : USBD_UAC1_FRAME_SAMPLES;
    uint32_t got = 0;
    uint32_t miss = 0;

    /* v1.3.74: 自适应分数速率读（替代旧“水位超 32ms 每帧丢 1 样本”）。
     * 以水位误差 (used - 1440) 微调读取步长 step=base+adj（±1.5%），线性插值出 32 个样本/帧；
     * v1.3.86 起采集 48k → USB 32k，base=1.5（Q16=98304）；水位目标仍以 48k 采集样本计 30ms。
     * 水位高就稍快读、低就稍慢读，平滑吸收采集↔主机 SOF 的时钟偏差与回调块抖动，
     * 不再产生 1kHz 丢样跳变（电流音）也不再整段溢出丢数据。 */
    {
        uint32_t w = s_ring_w;
        uint32_t r = s_ring_r;
        int32_t err = (int32_t)(w - r) - (int32_t)VK_RING_TARGET_SAMPLES;
        int32_t adj = err * 13 / 10;    /* ≈20ppm / 样本水位误差（Q16），1s 左右时间常数 */
        if (adj > VK_RATE_ADJ_Q16_MAX) adj = VK_RATE_ADJ_Q16_MAX;
        if (adj < -VK_RATE_ADJ_Q16_MAX) adj = -VK_RATE_ADJ_Q16_MAX;
        s_rate_adj_q16 = adj;
        uint32_t step = (uint32_t)((int32_t)VK_RESAMPLE_BASE_Q16 + adj);
        uint32_t frac = s_ring_frac_q16;   /* 占 Q16 */
        for (uint32_t i = 0; i < n; i++) {
            if ((w - r) < 2u)
                break;
            int32_t x0 = s_ring[r & VK_USB_AUDIO_RING_MASK];
            int32_t x1 = s_ring[(r + 1u) & VK_USB_AUDIO_RING_MASK];
            /* v1.3.84: 必须用 int64 中间量！(x1-x0) 可达 ±65535，×frac(0..65535) 会溢出 int32 → 高电平高频时插值结果翻转成 ±FS 尖峰（用户听感"一炸一炸/像电流"）。 */
            tmp[i] = clamp16(x0 + (int32_t)(((int64_t)(x1 - x0) * (int64_t)frac) >> 16));
            frac += step;
            r += frac >> 16;
            frac &= 0xFFFFu;
            got++;
        }
        if (r > w - 1u)
            r = (w > 0u) ? (w - 1u) : 0u;   /* 双保险：读指针不越过写指针 */
        s_ring_r = r;
        s_ring_frac_q16 = frac;
    }
    if (got < n) {
        /* 欠载（正常水位 30ms 下不应发生）：重复上一输出样本，避免插零造成咔哒；
         * 连续缺失超过 10ms 则回到零，避免输出直流。 */
        int16_t hold = (s_miss_streak < VK_MISS_HOLD_MAX) ? s_last_sample : 0;
        for (uint32_t i = got; i < n; i++)
            tmp[i] = hold;
        miss = n - got;
        s_miss_streak += miss;
        if (s_miss_streak > VK_MISS_HOLD_MAX)
            s_miss_streak = VK_MISS_HOLD_MAX;   /* 饱和，保持 hold 行为稳定 */
    } else {
        s_miss_streak = 0;
    }
    if (n < samples)
        memset(dst + n, 0, (samples - n) * sizeof(int16_t));

    int32_t gain = s_gain;
    uint8_t delivered = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (gain < target) gain += VK_RAMP_IN_STEP;
        else if (gain > target) gain -= VK_RAMP_OUT_STEP;
        if (gain < 0) gain = 0;
        if (gain > VK_GAIN_MAX) gain = VK_GAIN_MAX;
        int32_t v = ((int32_t)tmp[i] * gain) >> 15;
        v = (v * vol) >> 15;
        int16_t out = clamp16(v);
        dst[i] = out;
        if (i < got)
            s_last_sample = out;
    }
    s_gain = gain;
    if (miss) {
        /* 仅在确实有语音需求（target>0 或仍在淡出）时计欠载 */
        s_underrun_samples = s_underrun_samples + miss;
    }
    if (got > 0 && s_mode == VK_USB_AUDIO_MODE_ON && !s_host_muted)
        delivered = 1;
    if (delivered)
        s_session_delivered = 1;

    s_stream_packets++;
    s_stream_running = 1;
}

void vk_usb_audio_on_stream_state(uint8_t on)
{
    if (on) {
        s_stream_on = 1;
        s_stream_running = 0;
        s_gain = 0;
        s_tone_phase = 0;
        s_last_sample = 0;
        s_miss_streak = 0;
        s_ring_frac_q16 = 0;
        /* v1.3.70 常开麦：主机开流前环形缓冲里攒的是旧音频（且可能已溢出），
         * 开流瞬间只保留最新 30ms（3 个 10ms DSP 块），避免开头放出过期声音又不欠载。 */
        ring_trim_keep(1440u);
        s_stream_starts++;
    } else {
        s_stream_on = 0;
        s_stream_running = 0;
        s_gain = 0;
        s_last_sample = 0;
        s_miss_streak = 0;
    }
}

void vk_usb_audio_set_host_mute(uint8_t mute)
{
    s_host_muted = mute ? 1 : 0;
}

uint8_t vk_usb_audio_get_host_mute(void)
{
    return s_host_muted;
}

void vk_usb_audio_set_host_volume(int16_t vol_q8)
{
    int32_t v = vol_q8;
    if (v < VK_USB_AUDIO_VOL_MIN_Q8) v = VK_USB_AUDIO_VOL_MIN_Q8;
    if (v > VK_USB_AUDIO_VOL_MAX_Q8) v = VK_USB_AUDIO_VOL_MAX_Q8;
    s_host_volume_q8 = (int16_t)v;
}

int16_t vk_usb_audio_get_host_volume(void)
{
    return s_host_volume_q8;
}

/* ---------------- 按键与模式 ---------------- */
void vk_usb_audio_on_key(uint8_t down)
{
    /* v1.3.70: USB 麦克风模式改为常开麦（免按键），C1 只剩调试/状态上报意义：
     * 不再由按键决定采集开关、淡入淡出或“未就绪”标记。 */
    if (down) {
        s_key_down = 1;
        s_last_key_not_ready = 0;
    } else {
        s_key_down = 0;
    }
}

/* v1.3.66: 模式切换(网页 0x08 / usba mode / 上位机) = 重启生效。
 * 麦克风模式要求"真的把蓝牙关掉、停广播" —— 蓝牙栈在开机初始化前就按模式决定
 * 起不起，运行中热拆蓝牙栈(多层异步定时器/协议栈状态)不可靠；写 Flash 后整机重启
 * 进入对应模式最干净：麦克风模式开机不初始化 BT，蓝牙模式开机照旧。
 * 延迟 600ms 再复位，确保 CONF/USB 回包与日志先发完。 */
static void vk_usb_mode_reboot_thread(void *param)
{
    (void)param;
    rt_thread_mdelay(600);
    rt_kprintf("[USBA] rebooting to apply USB audio mode ...\n");
    rt_thread_mdelay(30);
    {
        extern void NVIC_SystemReset(void);
        NVIC_SystemReset();
    }
}

void vk_usb_audio_on_mode_changed(uint8_t mode)
{
    s_mode = (mode == VK_USB_AUDIO_MODE_ON) ? VK_USB_AUDIO_MODE_ON : VK_USB_AUDIO_MODE_OFF;
    s_last_key_not_ready = 0;
    s_session_delivered = 0;
    if (s_mode == VK_USB_AUDIO_MODE_OFF)
        ring_reset();
    rt_kprintf("[USBA] mode -> %s\n", s_mode ? "ON" : "OFF");
    {
        extern volatile uint8_t g_vk_bt_disabled;
        int want_bt_off = (s_mode == VK_USB_AUDIO_MODE_ON) ? 1 : 0;
        if (want_bt_off != (g_vk_bt_disabled ? 1 : 0)) {
            rt_kprintf("[USBA] mode differs from running mode (bt_disabled=%d) -> reboot after 600ms\n",
                       (int)g_vk_bt_disabled);
            rt_thread_t t = rt_thread_create("moderboot", vk_usb_mode_reboot_thread, RT_NULL, 1024, 20, 10);
            if (t) rt_thread_startup(t);
        }
    }
}

uint8_t vk_usb_audio_get_mode(void)
{
    return s_mode;
}

uint8_t vk_usb_audio_get_caps(void)
{
    uint8_t c = VK_USB_AUDIO_CONF_CAP_SUPPORTED;
    if (usb_on && g_usb_configured) c |= VK_USB_AUDIO_CONF_CAP_USB_READY;
    if (s_stream_on)               c |= VK_USB_AUDIO_CONF_CAP_STREAM_ON;
    if (g_sco_active)              c |= VK_USB_AUDIO_CONF_CAP_SCO_ACTIVE;
    if (s_last_key_not_ready)      c |= VK_USB_AUDIO_CONF_CAP_KEY_NOT_RDY;
    if (s_key_down)                c |= VK_USB_AUDIO_CONF_CAP_KEY_DOWN;
    if (s_capture_on)              c |= VK_USB_AUDIO_CONF_CAP_CAPTURE_ON;
    if (s_tone_on)                 c |= VK_USB_AUDIO_CONF_CAP_TONE_ON;
    return c;
}

uint8_t vk_usb_audio_take_last_key_not_ready(void)
{
    return s_last_key_not_ready;
}

void vk_usb_audio_get_status(vk_usb_audio_status_t *st)
{
    if (!st)
        return;
    memset(st, 0, sizeof(*st));
    st->mode = s_mode;
    st->key_down = s_key_down;
    st->stream_on = s_stream_on;
    st->stream_running = s_stream_running;
    st->capture_on = s_capture_on;
    st->sco_active = g_sco_active ? 1 : 0;
    st->muted = s_host_muted;
    st->tone_on = s_tone_on;
    st->last_key_not_ready = s_last_key_not_ready;
    st->ring_used = ring_used_raw();
    st->underrun_samples = s_underrun_samples;
    st->overrun_samples = s_overrun_samples;
    st->capture_opens = s_capture_opens;
    st->stream_starts = s_stream_starts;
    st->stream_packets = s_stream_packets;
}

void vk_usb_audio_init(void)
{
    memset(s_ring, 0, sizeof(s_ring));
    for (int i = 0; i < (int)VK_TONE_LEN; i++)
        s_tone_tab[i] = (int16_t)(3277.0f * sinf(2.0f * 3.14159265358979f * (float)i / (float)VK_TONE_LEN));
    for (int db = -30; db <= 0; db++)
        s_vol_gain_tab[db + 30] = (int32_t)(powf(10.0f, (float)db / 20.0f) * 32768.0f + 0.5f);

    s_mode = (vk_settings_get_usb_audio_mode() == VK_USB_AUDIO_MODE_ON)
                 ? VK_USB_AUDIO_MODE_ON : VK_USB_AUDIO_MODE_OFF;

    if (!s_thread) {
        s_thread = rt_thread_create("usba", usb_audio_thread_entry, RT_NULL,
                                    VK_USB_AUDIO_STACK_SIZE, VK_USB_AUDIO_THREAD_PRIO, 10);
        if (s_thread)
            rt_thread_startup(s_thread);
    }
    rt_kprintf("[USBA] init: mode=%s usb=%u cap=%u mono16 ring=%u samples\n",
               s_mode ? "ON" : "OFF", (unsigned)VK_USB_AUDIO_RATE_HZ,
               (unsigned)VK_CAPTURE_RATE_HZ, (unsigned)VK_USB_AUDIO_RING_SAMPLES);
}

/* ---------------- 调试命令 ---------------- */
static void usba_usage(void)
{
    rt_kprintf("usba — USB audio mode/DSP debug\n");
    rt_kprintf("  usba                   show status\n");
    rt_kprintf("  usba mode <0|1>        set USB audio mode (persisted)\n");
    rt_kprintf("  usba tone <0|1>        1kHz -20dBFS test tone on UAC stream (not persisted)\n");
    rt_kprintf("  usba key <0|1>         simulate C1 press/release (debug, not persisted)\n");
    rt_kprintf("  usba dsp <0|1>         mic enhancement chain: HPF+EQ+gain+limiter (default 1)\n");
    rt_kprintf("  usba ns <0..3|off>     WebRTC NS level 0=LOW..3=VERY_HIGH (default 2)\n");
    rt_kprintf("  usba agc <0..24>       makeup gain dB, 0=off (default 8)\n");
    rt_kprintf("  usba eq <0..12>        presence boost @3kHz dB (default 6, 0=flat)\n");
    rt_kprintf("  usba mid <0..6>        280Hz low-mid cut dB (default 2, 0=off)\n");
}

static int cmd_usba(int argc, char **argv)
{
    if (argc >= 3) {
        int v = (argv[2][0] != '0');
        if (rt_strcmp(argv[1], "mode") == 0) {
            int r = vk_settings_set_usb_audio_mode((uint8_t)(v ? 1 : 0));
            if (r == 0)
                vk_usb_audio_on_mode_changed((uint8_t)(v ? 1 : 0));
            else
                rt_kprintf("[USBA] set mode failed: %d\n", r);
        } else if (rt_strcmp(argv[1], "tone") == 0) {
            s_tone_on = (uint8_t)(v ? 1 : 0);
            s_tone_phase = 0;
            rt_kprintf("[USBA] tone -> %s\n", s_tone_on ? "ON (1kHz/-20dBFS)" : "OFF");
        } else if (rt_strcmp(argv[1], "key") == 0) {
            vk_usb_audio_on_key((uint8_t)(v ? 1 : 0));
            rt_kprintf("[USBA] key -> %s\n", v ? "DOWN" : "UP");
        } else if (rt_strcmp(argv[1], "dsp") == 0) {
            vk_usb_dsp_set_enabled((uint8_t)(v ? 1 : 0));
        } else if (rt_strcmp(argv[1], "ns") == 0) {
            if (strncmp(argv[2], "off", 3) == 0)
                vk_usb_dsp_set_ns_level(-1);
            else
                vk_usb_dsp_set_ns_level(atoi(argv[2]));
        } else if (rt_strcmp(argv[1], "agc") == 0) {
            vk_usb_dsp_set_agc_db(atoi(argv[2]));
        } else if (rt_strcmp(argv[1], "eq") == 0) {
            vk_usb_dsp_set_eq_db(atoi(argv[2]));
        } else if (rt_strcmp(argv[1], "mid") == 0) {
            vk_usb_dsp_set_mid_db(atoi(argv[2]));
        } else {
            usba_usage();
        }
    }

    vk_usb_audio_status_t st;
    vk_usb_audio_get_status(&st);
    uint8_t caps = vk_usb_audio_get_caps();
    rt_kprintf("[USBA] mode=%s key=%u stream=%u run=%u cap=%u sco=%u mute=%u tone=%u not_ready=%u\n",
               st.mode ? "ON" : "OFF", st.key_down, st.stream_on, st.stream_running,
               st.capture_on, st.sco_active, st.muted, st.tone_on, st.last_key_not_ready);
    rt_kprintf("[USBA] ring=%u/%u under=%u over=%u opens=%u starts=%u pkts=%u caps=0x%02x\n",
               (unsigned)st.ring_used, (unsigned)VK_USB_AUDIO_RING_SAMPLES,
               (unsigned)st.underrun_samples, (unsigned)st.overrun_samples,
               (unsigned)st.capture_opens, (unsigned)st.stream_starts,
               (unsigned)st.stream_packets, (unsigned)caps);
    vk_usb_dsp_stat_t ds;
    vk_usb_dsp_get_stat(&ds);
    {
        extern volatile uint32_t g_musb_dbg[16];
        rt_kprintf("[USBA] musb: isr7=%u busy=%u ignor=%u csrl_isr=%02x csrl_busy=%02x adj=%d\n",
                   (unsigned)g_musb_dbg[0], (unsigned)g_musb_dbg[1], (unsigned)g_musb_dbg[6],
                   (unsigned)g_musb_dbg[2], (unsigned)g_musb_dbg[3], (int)s_rate_adj_q16);
        rt_kprintf("[USBA] cb: cnt=%u odd=%u lastn=%u maxn=%u in=%u out=%u\n",
                   (unsigned)s_cb_cnt, (unsigned)s_cb_odd, (unsigned)s_cb_lastn, (unsigned)s_cb_maxn,
                   (unsigned)s_cb_in, (unsigned)s_cb_out);
    }
    rt_kprintf("[USBA] dsp=%u ns=%d agc=%d frames=%u in=%d.%ddBFS out=%d.%ddBFS peak_in=%d peak_out=%d sat=%u\n",
               (unsigned)vk_usb_dsp_enabled(), (int)vk_usb_dsp_get_ns_level(), (int)vk_usb_dsp_get_agc_db(),
               (unsigned)ds.frames, ds.in_db_x10 / 10, (ds.in_db_x10 < 0 ? -ds.in_db_x10 : ds.in_db_x10) % 10,
               ds.out_db_x10 / 10, (ds.out_db_x10 < 0 ? -ds.out_db_x10 : ds.out_db_x10) % 10,
               (int)ds.peak_in, (int)ds.peak_out, (unsigned)ds.agc_sat);
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_usba, usba, USB audio mode/status/tone debug);
