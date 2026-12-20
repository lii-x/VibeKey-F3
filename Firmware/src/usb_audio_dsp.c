#include "usb_audio_dsp.h"
#include "usb_audio_dsp_coef.h"
#include "rtthread.h"
#include <string.h>
#include <math.h>

#define VK_DSP_LOG(fmt, ...)   rt_kprintf("[USBDSP] " fmt "\n", ##__VA_ARGS__)

#include "webrtc/modules/audio_processing/ns/include/noise_suppression_x.h"

/* v1.3.77: 重构增强链。
 * 旧链（WebRTC legacy AGC + NS level 2）实测把 -50dBFS 的输入压到 -80dBFS 输出：
 *   - WebRtcAgc(legacy, fixed digital, thrhold=14) 对低电平信号把 gainTable 直接钳到 g_agc_min，
 *     低电平反而被压没；“AGC” 行为不可控。
 *   - NS level 2 对安静环境噪声几乎全灭，叠加后整段近乎无声，只剩 1kHz 梳状残留 → 听着像电流声。
 * 新链（默认）：48k 二阶高通 120Hz(去 50Hz 工频哼声+隆隆声) → [可选 WebRTC NSX 16k] →
 *   固定增益(默认 +16dB) + 软限幅。行为可预期、不衰减有效信号。 */

/* ---------------- 可调参数（MSH: usba dsp/ns/agc 运行时改） ---------------- */
static volatile uint8_t s_dsp_en    = 1;   /* 总开关（v1.3.87 默认开：USB 失真根因修复后启用完整语音增强链；usba dsp 0 可回原始采集） */
static volatile int     s_ns_level  = -1;  /* 0..3；-1=off（1.3.79 默认关：NSX 只能 16k 域运行，会把 48k 采集砍成 0~8kHz 电话带宽 → 用户听感"像纯损音质"）；需要可在运行时 usba ns 0..3 打开 */
static volatile int     s_gain_db   = 8;   /* 固定增益 dB（0..24，0=只高通不限幅增益）；1.3.78 从 16 降到 8：录音实测 16dB 时人声 rms -16dBFS 太顶、底噪被放大到 -55dBFS */
/* v1.3.84: 重新校准后的音色链（参考开源 USB mic / 语音增强做法：高通 + presence EQ + 防削波限幅）。
 *  1.3.82/83 曾按"原始采集高频 -20dB"做了 4 段 +19dB 高频补偿，但复查发现该结论来自"笔记本内置麦贴着
 *  扬声器"的失真参考（距离/指向性偏差），实际扫频原始曲线 4k 仅 -2.3dB、6.4k +3dB、8k +6.4dB（相对 500Hz），
 *  并没有严重高频滚降；+20dB 补偿反而把安静环境噪声从 -58dBFS 抬到 -30dBFS（强烈嘶声）。
 *  真实短板是 2k~3.2k presence 区下陷约 5dB（发闷/像隔着东西）；高频 8k+ 已偏亮，不需再加。
 *  因此改为：HPF 120Hz → peaking 280Hz(-s_mid_db 去盒音) → peaking 3kHz(+s_eq_db presence)
 *          → high-shelf 9kHz(-3dB 压嘶声/齿音) → +8dB → lookahead 限幅。 */
static volatile int     s_eq_db     = 6;   /* presence peaking @3kHz dB（0..12，默认 6） */
static volatile int     s_mid_db    = 2;   /* 低中频 peaking 衰减 dB（0..6，0=不切） */
#define VK_EQ_PEAK_HZ       280.0f         /* 低中频 peaking 中心频率 */
#define VK_EQ_PEAK_Q        0.8f
#define VK_PRES_HZ          3000.0f        /* presence peaking 中心频率 */
#define VK_PRES_Q           0.85f
#define VK_HISS_HZ          9000.0f        /* 高频嘶声/齿音抑制 high-shelf */
#define VK_HISS_DB          -3.0f
#define VK_HISS_S           0.7f
#define VK_HF_STAGES        2              /* [0]=presence peaking, [1]=hiss shelf */
#define VK_LIM_CEIL         29163.0f       /* 峰值限幅 ceiling = 0.89 FS (~ -1 dBFS) */
#define VK_LIM_REL          0.00021f       /* 限幅增益释放系数/样本（τ≈100ms @48k） */
#define VK_LIM_ATT_STEP     (1.0f / 160.0f) /* 限幅增益下降斜率上限：每样本 0.00625（满 1.0 降幅约 3.3ms） */

/* ---------------- 固定参数 ---------------- */
#define VK_DSP_IN_FRAME    160u            /* 48k 回调每块 160 样本（3.33ms） */
#define VK_DSP_RATIO       3u              /* 48k / 16k */
#define VK_DSP_16K_FRAME   160u            /* 10ms @16k */
#define VK_DSP_BLOCK48     (VK_DSP_16K_FRAME * VK_DSP_RATIO)  /* 480 样本 @48k */

/* 二阶高通（RBJ, fc=120Hz, Q=0.707, fs=48k），系数在 reset 时按公式算一次 */
static float s_hp_b0, s_hp_b1, s_hp_b2, s_hp_a1, s_hp_a2;
/* 低中频 peaking（280Hz）双二阶系数（已归一化 a0=1） */
static float s_pk_b0, s_pk_b1, s_pk_b2, s_pk_a1, s_pk_a2;
/* 4 段 HF 补偿双二阶系数 */
static float s_hf_b0[VK_HF_STAGES], s_hf_b1[VK_HF_STAGES], s_hf_b2[VK_HF_STAGES];
static float s_hf_a1[VK_HF_STAGES], s_hf_a2[VK_HF_STAGES];

typedef struct {
    float    hx1, hx2, hy1, hy2;                       /* 高通状态 */
    float    qx1, qx2, qy1, qy2;                       /* 低中频 peaking 状态 */
    float    fx1[VK_HF_STAGES], fx2[VK_HF_STAGES];     /* HF 补偿各级状态 */
    float    fy1[VK_HF_STAGES], fy2[VK_HF_STAGES];
    int16_t  dec_buf[VK_DSP_TAPS + VK_DSP_BLOCK48];   /* [0..95]=历史, [96..575]=本块 48k */
    int16_t  up_buf[VK_DSP_TAPS_P + VK_DSP_16K_FRAME];/* [0..31]=历史 16k, [32..191]=本块 16k */
    int16_t  stage[VK_DSP_BLOCK48];                   /* 攒 3 块 48k 输入 */
    uint32_t stage_len;
    int16_t  f16_in[VK_DSP_16K_FRAME];
    int16_t  f16_ns[VK_DSP_16K_FRAME];
    int16_t  f48_ns[VK_DSP_BLOCK48];
    int16_t  hp48[VK_DSP_BLOCK48];                    /* 高通后 48k */
    float    lim_g;                                   /* 峰值限幅器当前增益（0..1） */
    uint8_t  lim_primed;                              /* 限幅器延迟线是否已装入第一块 */
    float    lim_x[VK_DSP_BLOCK48];                   /* 当前块增益后 float 样本 */
    float    lim_prev[VK_DSP_BLOCK48];                /* 上一块增益后 float 样本（延迟 1 块输出） */
    float    lim_req_cur[VK_DSP_BLOCK48];             /* 当前块各样本所需增益 */
    float    lim_req_prev[VK_DSP_BLOCK48];            /* 上一块所需增益 → 反向扫后变增益曲线 */
    NsxHandle *nsx;
    uint8_t    nsx_ready;
} vk_usb_dsp_t;

static vk_usb_dsp_t s_dsp;
static vk_usb_dsp_stat_t s_stat;

static inline int16_t clamp16(int32_t v)
{
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

static void hp_design(void)
{
    const float fc = 120.0f, q = 0.70710678f, fs = 48000.0f;
    float w0 = 2.0f * 3.14159265358979f * fc / fs;
    float c = cosf(w0), s = sinf(w0);
    float alpha = s / (2.0f * q);
    float a0 = 1.0f + alpha;
    s_hp_b0 = (1.0f + c) * 0.5f / a0;
    s_hp_b1 = -(1.0f + c) / a0;
    s_hp_b2 = (1.0f + c) * 0.5f / a0;
    s_hp_a1 = -2.0f * c / a0;
    s_hp_a2 = (1.0f - alpha) / a0;
}

/* RBJ peaking biquad（a0 归一化） */
static void bq_peaking(float f0, float db, float q,
                       float *b0, float *b1, float *b2, float *a1, float *a2)
{
    const float fs = 48000.0f, pi = 3.14159265358979f;
    float A = powf(10.0f, db / 40.0f);
    float w0 = 2.0f * pi * f0 / fs;
    float c = cosf(w0), s = sinf(w0);
    float alpha = s / (2.0f * q);
    float a0 = 1.0f + alpha / A;
    *b0 = (1.0f + alpha * A) / a0;
    *b1 = (-2.0f * c) / a0;
    *b2 = (1.0f - alpha * A) / a0;
    *a1 = (-2.0f * c) / a0;
    *a2 = (1.0f - alpha / A) / a0;
}

/* RBJ high-shelf biquad（a0 归一化） */
static void bq_highshelf(float f0, float db, float S,
                         float *b0, float *b1, float *b2, float *a1, float *a2)
{
    const float fs = 48000.0f, pi = 3.14159265358979f;
    float A = powf(10.0f, db / 40.0f);
    float w0 = 2.0f * pi * f0 / fs;
    float c = cosf(w0), s = sinf(w0);
    float k = (A + 1.0f / A) * (1.0f / S - 1.0f) + 2.0f;
    if (k < 0.0f) k = 0.0f;
    float alpha = s * 0.5f * sqrtf(k);
    float t = 2.0f * sqrtf(A) * alpha;
    float a0 = (A + 1.0f) - (A - 1.0f) * c + t;
    *b0 = A * ((A + 1.0f) + (A - 1.0f) * c + t) / a0;
    *b1 = -2.0f * A * ((A - 1.0f) + (A + 1.0f) * c) / a0;
    *b2 = A * ((A + 1.0f) + (A - 1.0f) * c - t) / a0;
    *a1 = 2.0f * ((A - 1.0f) - (A + 1.0f) * c) / a0;
    *a2 = ((A + 1.0f) - (A - 1.0f) * c - t) / a0;
}

/* EQ 设计：280Hz peaking(-s_mid_db) + presence peaking @3kHz(+s_eq_db) + high-shelf @9kHz(-3dB) */
static void eq_design(void)
{
    bq_peaking(VK_EQ_PEAK_HZ, -(float)s_mid_db, VK_EQ_PEAK_Q,
               &s_pk_b0, &s_pk_b1, &s_pk_b2, &s_pk_a1, &s_pk_a2);
    bq_peaking(VK_PRES_HZ, (float)s_eq_db, VK_PRES_Q,
               &s_hf_b0[0], &s_hf_b1[0], &s_hf_b2[0], &s_hf_a1[0], &s_hf_a2[0]);
    bq_highshelf(VK_HISS_HZ, VK_HISS_DB, VK_HISS_S,
                 &s_hf_b0[1], &s_hf_b1[1], &s_hf_b2[1], &s_hf_a1[1], &s_hf_a2[1]);
}

/* 状态复位：高通/滤波历史/攒帧（NS 实例本身在 open 时重建） */
void vk_usb_dsp_reset(void)
{
    hp_design();
    eq_design();
    s_dsp.hx1 = s_dsp.hx2 = s_dsp.hy1 = s_dsp.hy2 = 0.0f;
    s_dsp.qx1 = s_dsp.qx2 = s_dsp.qy1 = s_dsp.qy2 = 0.0f;
    memset(s_dsp.fx1, 0, sizeof(s_dsp.fx1));
    memset(s_dsp.fx2, 0, sizeof(s_dsp.fx2));
    memset(s_dsp.fy1, 0, sizeof(s_dsp.fy1));
    memset(s_dsp.fy2, 0, sizeof(s_dsp.fy2));
    s_dsp.lim_g = 1.0f;
    s_dsp.lim_primed = 0;
    memset(s_dsp.lim_prev, 0, sizeof(s_dsp.lim_prev));
    memset(s_dsp.lim_req_prev, 0, sizeof(s_dsp.lim_req_prev));
    memset(s_dsp.lim_x, 0, sizeof(s_dsp.lim_x));
    memset(s_dsp.lim_req_cur, 0, sizeof(s_dsp.lim_req_cur));
    memset(s_dsp.dec_buf, 0, sizeof(s_dsp.dec_buf));
    memset(s_dsp.up_buf, 0, sizeof(s_dsp.up_buf));
    memset(s_dsp.stage, 0, sizeof(s_dsp.stage));
    s_dsp.stage_len = 0;
    memset(&s_stat, 0, sizeof(s_stat));
}

static void nsx_try_create(void)
{
    if (s_dsp.nsx)
        return;
    if (s_ns_level < 0)
        return;
    s_dsp.nsx = WebRtcNsx_Create();
    if (!s_dsp.nsx) {
        VK_DSP_LOG("nsx create failed");
        return;
    }
    if (0 == WebRtcNsx_Init(s_dsp.nsx, 16000)) {
        WebRtcNsx_set_policy(s_dsp.nsx, s_ns_level);
        s_dsp.nsx_ready = 1;
        VK_DSP_LOG("nsx ready (16k, level=%d)", s_ns_level);
    } else {
        VK_DSP_LOG("nsx init failed");
        WebRtcNsx_Free(s_dsp.nsx);
        s_dsp.nsx = RT_NULL;
        s_dsp.nsx_ready = 0;
    }
}

void vk_usb_dsp_open(void)
{
    vk_usb_dsp_reset();
    nsx_try_create();
    VK_DSP_LOG("dsp open: en=%u ns=%d gain=%ddB", (unsigned)s_dsp_en, s_ns_level, s_gain_db);
}

void vk_usb_dsp_close(void)
{
    if (s_dsp.nsx) {
        WebRtcNsx_Free(s_dsp.nsx);
        s_dsp.nsx = RT_NULL;
    }
    s_dsp.nsx_ready = 0;
    vk_usb_dsp_reset();
}

/* 48k -> 16k：3 倍多相抽取。in48[480] -> out16[160] */
static void down_48k_to_16k(const int16_t *in48, int16_t *out16)
{
    vk_usb_dsp_t *d = &s_dsp;

    memcpy(d->dec_buf, d->dec_buf + VK_DSP_BLOCK48, VK_DSP_TAPS * sizeof(int16_t));
    memcpy(&d->dec_buf[VK_DSP_TAPS], in48, VK_DSP_BLOCK48 * sizeof(int16_t));

    for (uint32_t m = 0; m < VK_DSP_16K_FRAME; m++) {
        const int16_t *p = &d->dec_buf[VK_DSP_TAPS + 3u * m];
        int64_t acc = 0;
        for (uint32_t k = 0; k < VK_DSP_TAPS; k++)
            acc += (int32_t)vk_dec_h[k] * (int32_t)p[-(int32_t)k];
        out16[m] = clamp16((int32_t)((acc + 16384) >> 15));
    }
}

/* 16k -> 48k：3 倍多相插值。in16[160] -> out48[480] */
static void up_16k_to_48k(const int16_t *in16, int16_t *out48)
{
    vk_usb_dsp_t *d = &s_dsp;

    memcpy(d->up_buf, d->up_buf + VK_DSP_16K_FRAME, VK_DSP_TAPS_P * sizeof(int16_t));
    memcpy(&d->up_buf[VK_DSP_TAPS_P], in16, VK_DSP_16K_FRAME * sizeof(int16_t));

    for (uint32_t p = 0; p < VK_DSP_16K_FRAME; p++) {
        const int16_t *xp = &d->up_buf[VK_DSP_TAPS_P + p];
        for (uint32_t r = 0; r < VK_DSP_PHASES; r++) {
            int64_t acc = 0;
            for (uint32_t j = 0; j < VK_DSP_TAPS_P; j++)
                acc += (int32_t)vk_up_h[3u * j + r] * (int32_t)xp[-(int32_t)j];
            out48[3u * p + r] = clamp16((int32_t)((acc + 16384) >> 15));
        }
    }
}

static inline int16_t rms_dbfs_x10(const int16_t *p, uint32_t n)
{
    int64_t sum = 0;
    for (uint32_t i = 0; i < n; i++)
        sum += (int32_t)p[i] * (int32_t)p[i];
    float rms = sqrtf((float)sum / (float)n);
    if (rms < 1.0f) rms = 1.0f;
    float db = 20.0f * log10f(rms / 32768.0f);
    return (int16_t)(db * 10.0f);
}

/* 48k 前端（float biquad 串联）：高通 120Hz → peaking 280Hz(-mid dB) → presence 3kHz → 9kHz 嘶声抑制。
 * in[480] -> out[480]。CPU 有 FPU，48000 样本/s × 6 个双二阶开销可忽略。 */
static void hpf_48k(const int16_t *in, int16_t *out, uint32_t n)
{
    vk_usb_dsp_t *d = &s_dsp;
    float hx1 = d->hx1, hx2 = d->hx2, hy1 = d->hy1, hy2 = d->hy2;
    float qx1 = d->qx1, qx2 = d->qx2, qy1 = d->qy1, qy2 = d->qy2;
    float fx1[VK_HF_STAGES], fx2[VK_HF_STAGES], fy1[VK_HF_STAGES], fy2[VK_HF_STAGES];
    for (int k = 0; k < VK_HF_STAGES; k++) {
        fx1[k] = d->fx1[k]; fx2[k] = d->fx2[k];
        fy1[k] = d->fy1[k]; fy2[k] = d->fy2[k];
    }
    for (uint32_t i = 0; i < n; i++) {
        float x = (float)in[i];
        /* 1) 高通 120Hz */
        float yh = s_hp_b0 * x + s_hp_b1 * hx1 + s_hp_b2 * hx2 - s_hp_a1 * hy1 - s_hp_a2 * hy2;
        hx2 = hx1; hx1 = x; hy2 = hy1; hy1 = yh;
        /* 2) peaking 280Hz（轻切低中频浑声） */
        float yq = s_pk_b0 * yh + s_pk_b1 * qx1 + s_pk_b2 * qx2 - s_pk_a1 * qy1 - s_pk_a2 * qy2;
        qx2 = qx1; qx1 = yh; qy2 = qy1; qy1 = yq;
        /* 3) presence 提升 + 9kHz 嘶声抑制 */
        float y = yq;
        for (int k = 0; k < VK_HF_STAGES; k++) {
            float yn = s_hf_b0[k] * y + s_hf_b1[k] * fx1[k] + s_hf_b2[k] * fx2[k]
                       - s_hf_a1[k] * fy1[k] - s_hf_a2[k] * fy2[k];
            fx2[k] = fx1[k]; fx1[k] = y; fy2[k] = fy1[k]; fy1[k] = yn;
            y = yn;
        }
        int32_t v = (int32_t)(y >= 0.0f ? y + 0.5f : y - 0.5f);
        out[i] = clamp16(v);
    }
    d->hx1 = hx1; d->hx2 = hx2; d->hy1 = hy1; d->hy2 = hy2;
    d->qx1 = qx1; d->qx2 = qx2; d->qy1 = qy1; d->qy2 = qy2;
    for (int k = 0; k < VK_HF_STAGES; k++) {
        d->fx1[k] = fx1[k]; d->fx2[k] = fx2[k];
        d->fy1[k] = fy1[k]; d->fy2[k] = fy2[k];
    }
}

uint32_t vk_usb_dsp_process(const int16_t *in, int16_t *out, uint32_t n)
{
    vk_usb_dsp_t *d = &s_dsp;

    if (in == RT_NULL || out == RT_NULL || n == 0 || n > VK_DSP_IN_FRAME)
        return 0;

    if (d->stage_len + n > VK_DSP_BLOCK48)   /* 异常尺寸：丢弃残留重新攒 */
        d->stage_len = 0;
    memcpy(&d->stage[d->stage_len], in, n * sizeof(int16_t));
    d->stage_len += n;
    if (d->stage_len < VK_DSP_BLOCK48)
        return 0;
    d->stage_len = 0;

    /* 1) 48k 高通（去直流/50Hz 工频/低频隆隆） */
    hpf_48k(d->stage, d->hp48, VK_DSP_BLOCK48);
    const int16_t *cur = d->hp48;

    /* 2) 可选：16k 域 WebRTC NS 轻降噪 */
    if (d->nsx_ready && s_ns_level >= 0) {
        down_48k_to_16k(d->hp48, d->f16_in);
        int16_t *inp[1] = { &d->f16_in[0] };
        int16_t *outp[1] = { &d->f16_ns[0] };
        WebRtcNsx_Process(d->nsx, (const int16_t *const *)inp, 1, (int16_t *const *)outp);
        up_16k_to_48k(d->f16_ns, d->f48_ns);
        cur = d->f48_ns;
    }

    /* 3) 固定增益 → 平滑峰值限幅（v1.3.81，延迟 1 块 10ms）
     * 旧版软削波（asymptote→FS）在近讲/大声时把波形顶成平台（1.3.80 录音峰值 0.97 FS、连续 6~38 样点压平），
     * 产生削波谐波 → 听感"一炸一炸"、像喇叭/罐子音。
     * 新版：真正的 lookahead 峰值限幅——
     *   - req[i] = min(1, CEIL/|x[i]|) 为每个样本所需增益；
     *   - 反向扫一遍（含下一块前瞻）：a[i] = min(req[i], a[i+1] + STEP)，增益按每样本 ≤STEP 的斜率提前平滑下降，
     *     保证输出 |y[i]| = |x[i]|*g[i] ≤ CEIL，波形不被压平、无削波谐波；
     *   - 正向只做慢释放（τ≈100ms）。 */
    float *xcur = d->lim_x;
    float gain_lin = (s_gain_db <= 0) ? 1.0f : powf(10.0f, (float)s_gain_db / 20.0f);
    int32_t pin = 0;
    for (uint32_t i = 0; i < VK_DSP_BLOCK48; i++) {
        float v = (float)cur[i] * gain_lin;
        xcur[i] = v;
        int32_t ina = d->stage[i] < 0 ? -d->stage[i] : d->stage[i];
        if (ina > pin) pin = ina;
    }
    float *reqc = d->lim_req_cur;
    for (uint32_t i = 0; i < VK_DSP_BLOCK48; i++) {
        float a = xcur[i] < 0 ? -xcur[i] : xcur[i];
        reqc[i] = (a > VK_LIM_CEIL) ? (VK_LIM_CEIL / a) : 1.0f;
    }

    if (!d->lim_primed) {
        /* 第一块只入延迟线，不输出（丢开头 10ms） */
        memcpy(d->lim_prev, xcur, sizeof(d->lim_prev));
        memcpy(d->lim_req_prev, reqc, sizeof(d->lim_req_prev));
        d->lim_g = 1.0f;
        d->lim_primed = 1;
        return 0;
    }

    /* 反向扫：先看新块得到块边界处的所需增益，再倒推上一块 */
    float acc = 1.0f;
    for (int32_t i = (int32_t)VK_DSP_BLOCK48 - 1; i >= 0; i--) {
        acc += VK_LIM_ATT_STEP;
        if (acc > 1.0f) acc = 1.0f;
        if (reqc[i] < acc) acc = reqc[i];
    }
    float *gp = d->lim_req_prev;
    /* v1.3.83: 跨块接管 acc（不能重置为 1.0）——上一块最后一个样本的增益必须已按新块首个峰值的需求
     * 提前 STEP 下降，否则块边界处突然大信号（如高音爆发）会以旧增益冲出 ceiling → 硬削 32767 → "一炸一炸"。 */
    for (int32_t i = (int32_t)VK_DSP_BLOCK48 - 1; i >= 0; i--) {
        acc += VK_LIM_ATT_STEP;
        if (acc > 1.0f) acc = 1.0f;
        if (gp[i] < acc) acc = gp[i];
        gp[i] = acc;                          /* 原地变成上一块的增益曲线 a[i] */
    }

    float *xp = d->lim_prev;
    float g = d->lim_g;
    int16_t pout = 0;
    uint32_t lim_blocks = 0;
    for (uint32_t i = 0; i < VK_DSP_BLOCK48; i++) {
        float gr = g + (1.0f - g) * VK_LIM_REL;   /* 慢释放 */
        if (gp[i] < gr) {
            g = gp[i];                            /* 按前瞻曲线平滑下降 */
            lim_blocks = 1;
        } else {
            g = gr;
        }
        float y = xp[i] * g;
        int32_t vi = (int32_t)(y >= 0.0f ? y + 0.5f : y - 0.5f);
        if (vi > 32767) vi = 32767;
        if (vi < -32768) vi = -32768;
        out[i] = (int16_t)vi;
        int32_t oa = vi < 0 ? -vi : vi;
        if (oa > pout) pout = (int16_t)oa;
    }
    d->lim_g = g;

    memcpy(d->lim_prev, xcur, sizeof(d->lim_prev));
    memcpy(d->lim_req_prev, reqc, sizeof(d->lim_req_prev));

    s_stat.frames++;
    s_stat.in_db_x10 = rms_dbfs_x10(d->stage, VK_DSP_BLOCK48);
    s_stat.out_db_x10 = rms_dbfs_x10(out, VK_DSP_BLOCK48);
    s_stat.peak_in = pin;
    s_stat.peak_out = pout;
    s_stat.agc_sat += lim_blocks;
    return VK_DSP_BLOCK48;
}

uint8_t vk_usb_dsp_enabled(void)
{
    return s_dsp_en ? 1 : 0;
}

void vk_usb_dsp_set_enabled(uint8_t en)
{
    s_dsp_en = en ? 1 : 0;
    VK_DSP_LOG("dsp %s", s_dsp_en ? "ON" : "OFF");
}

int vk_usb_dsp_get_ns_level(void)
{
    return s_ns_level;
}

void vk_usb_dsp_set_ns_level(int level)
{
    if (level < 0) {
        s_ns_level = -1;
    } else {
        if (level > 3) level = 3;
        s_ns_level = level;
        nsx_try_create();
        if (s_dsp.nsx_ready && s_dsp.nsx)
            WebRtcNsx_set_policy(s_dsp.nsx, level);
    }
    VK_DSP_LOG("ns -> %d", s_ns_level);
}

int vk_usb_dsp_get_agc_db(void)
{
    return s_gain_db;
}

int vk_usb_dsp_get_eq_db(void)
{
    return s_eq_db;
}

void vk_usb_dsp_set_eq_db(int db)
{
    if (db < 0) db = 0;
    if (db > 12) db = 12;
    s_eq_db = db;
    eq_design();
    VK_DSP_LOG("presence -> +%ddB @3k (hiss shelf -3dB @9k)", s_eq_db);
}

int vk_usb_dsp_get_mid_db(void)
{
    return s_mid_db;
}

void vk_usb_dsp_set_mid_db(int db)
{
    if (db < 0) db = 0;
    if (db > 6) db = 6;
    s_mid_db = db;
    eq_design();
    VK_DSP_LOG("eq mid -> -%ddB @280", s_mid_db);
}

void vk_usb_dsp_set_agc_db(int db)
{
    if (db < 0) db = 0;
    if (db > 24) db = 24;
    s_gain_db = db;
    VK_DSP_LOG("gain -> %ddB", s_gain_db);
}

void vk_usb_dsp_get_stat(vk_usb_dsp_stat_t *st)
{
    if (st)
        memcpy(st, (const void *)&s_stat, sizeof(*st));
}