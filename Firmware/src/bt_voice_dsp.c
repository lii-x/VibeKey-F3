#include "bt_voice_dsp.h"
#include "rtthread.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define BTDSP_LOG(fmt, ...) rt_kprintf("[BTVDSP] " fmt "\n", ##__VA_ARGS__)

/* 0.89 FS：与 USB 增强链一致，给编码器前留足余量，避免 int16 溢出破音 */
#define BT_LIM_CEIL        29163.0f
#define BT_LIM_RELEASE_MS  80.0f

static volatile uint8_t s_en = 1;
static uint32_t s_fs = 0;

/* 双二阶系数（a0 已归一化）：[b0,b1,b2,a1,a2] */
static float s_c_hp[5];
static float s_c_mid[5];
static float s_c_pres[5];
static float s_c_shelf[5];
static float s_shelf_gain;      /* 0=无 shelf */
static float s_pres_hz, s_pres_db, s_mid_hz, s_shelf_hz;

/* 滤波器状态（Transposed DF-II：每级 z1/z2） */
static float s_z_hp[2], s_z_mid[2], s_z_pres[2], s_z_shelf[2];
static float s_lim_g = 1.0f;

static void bq_identity(float *c)
{
    c[0] = 1.0f; c[1] = 0.0f; c[2] = 0.0f; c[3] = 0.0f; c[4] = 0.0f;
}

static void bq_highpass(float fs, float f0, float q, float *c)
{
    const float pi = 3.14159265358979f;
    float w0 = 2.0f * pi * f0 / fs;
    float cs = cosf(w0), sn = sinf(w0);
    float alpha = sn / (2.0f * q);
    float a0 = 1.0f + alpha;
    c[0] = (1.0f + cs) * 0.5f / a0;
    c[1] = -(1.0f + cs) / a0;
    c[2] = (1.0f + cs) * 0.5f / a0;
    c[3] = -2.0f * cs / a0;
    c[4] = (1.0f - alpha) / a0;
}

static void bq_peaking(float fs, float f0, float db, float q, float *c)
{
    const float pi = 3.14159265358979f;
    float A = powf(10.0f, db / 40.0f);
    float w0 = 2.0f * pi * f0 / fs;
    float cs = cosf(w0), sn = sinf(w0);
    float alpha = sn / (2.0f * q);
    float a0 = 1.0f + alpha / A;
    c[0] = (1.0f + alpha * A) / a0;
    c[1] = (-2.0f * cs) / a0;
    c[2] = (1.0f - alpha * A) / a0;
    c[3] = (-2.0f * cs) / a0;
    c[4] = (1.0f - alpha / A) / a0;
}

static void bq_highshelf(float fs, float f0, float db, float S, float *c)
{
    const float pi = 3.14159265358979f;
    float A = powf(10.0f, db / 40.0f);
    float w0 = 2.0f * pi * f0 / fs;
    float cs = cosf(w0), sn = sinf(w0);
    float k = (A + 1.0f / A) * (1.0f / S - 1.0f) + 2.0f;
    if (k < 0.0f) k = 0.0f;
    float alpha = sn * 0.5f * sqrtf(k);
    float t = 2.0f * sqrtf(A) * alpha;
    float a0 = (A + 1.0f) - (A - 1.0f) * cs + t;
    c[0] = A * ((A + 1.0f) + (A - 1.0f) * cs + t) / a0;
    c[1] = -2.0f * A * ((A - 1.0f) + (A + 1.0f) * cs) / a0;
    c[2] = A * ((A + 1.0f) + (A - 1.0f) * cs - t) / a0;
    c[3] = 2.0f * ((A - 1.0f) - (A + 1.0f) * cs) / a0;
    c[4] = ((A + 1.0f) - (A - 1.0f) * cs - t) / a0;
}

static void reset_state(void)
{
    memset(s_z_hp, 0, sizeof(s_z_hp));
    memset(s_z_mid, 0, sizeof(s_z_mid));
    memset(s_z_pres, 0, sizeof(s_z_pres));
    memset(s_z_shelf, 0, sizeof(s_z_shelf));
    s_lim_g = 1.0f;
}

static void design_for_fs(uint32_t fs)
{
    if (fs >= 32000) {
        s_pres_hz = 2500.0f; s_pres_db = 4.0f;
        s_mid_hz = 280.0f;
        s_shelf_hz = 7000.0f; s_shelf_gain = -2.0f;
    } else if (fs >= 16000) {
        s_pres_hz = 2000.0f; s_pres_db = 4.0f;
        s_mid_hz = 280.0f;
        s_shelf_hz = 6500.0f; s_shelf_gain = -2.0f;
    } else {
        s_pres_hz = 1600.0f; s_pres_db = 3.0f;
        s_mid_hz = 250.0f;
        s_shelf_hz = 0.0f; s_shelf_gain = 0.0f;
    }

    bq_highpass((float)fs, 120.0f, 0.70710678f, s_c_hp);
    bq_peaking((float)fs, s_mid_hz, -2.0f, 0.8f, s_c_mid);
    bq_peaking((float)fs, s_pres_hz, s_pres_db, 0.85f, s_c_pres);
    if (s_shelf_gain != 0.0f)
        bq_highshelf((float)fs, s_shelf_hz, s_shelf_gain, 0.7f, s_c_shelf);
    else
        bq_identity(s_c_shelf);

    reset_state();
    s_fs = fs;
    BTDSP_LOG("cfg fs=%u: hpf120 mid%uHz -2dB pres%uHz +%.0fdB shelf%s%uHz -2dB lim0.89FS",
              (unsigned)fs, (unsigned)s_mid_hz, (unsigned)s_pres_hz, (double)s_pres_db,
              s_shelf_gain != 0.0f ? "@" : " off ", (unsigned)s_shelf_hz);
}

static inline float bq_run(float x, const float *c, float *z)
{
    float y = c[0] * x + z[0];
    z[0] = c[1] * x - c[3] * y + z[1];
    z[1] = c[2] * x - c[4] * y;
    return y;
}

void bt_uplink_dsp_process(int16_t *pcm, int nsamples, uint32_t samplerate)
{
    if (!s_en || pcm == RT_NULL || nsamples <= 0 || samplerate == 0)
        return;

    if (samplerate != s_fs)
        design_for_fs(samplerate);

    /* 80ms 释放；攻击即时（无额外帧延迟，峰值绝不越过 ceiling） */
    const float rel = 1.0f - expf(-1.0f / (BT_LIM_RELEASE_MS * 0.001f * (float)samplerate));
    float g = s_lim_g;

    for (int i = 0; i < nsamples; i++) {
        float x = (float)pcm[i];
        float y = bq_run(x, s_c_hp, s_z_hp);
        y = bq_run(y, s_c_mid, s_z_mid);
        y = bq_run(y, s_c_pres, s_z_pres);
        y = bq_run(y, s_c_shelf, s_z_shelf);

        float a = fabsf(y);
        float req = (a > BT_LIM_CEIL) ? (BT_LIM_CEIL / a) : 1.0f;
        if (req < g)
            g = req;
        else
            g += (1.0f - g) * rel;

        float o = y * g;
        int32_t v = (int32_t)(o >= 0.0f ? o + 0.5f : o - 0.5f);
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        pcm[i] = (int16_t)v;
    }
    s_lim_g = g;
}

void bt_uplink_dsp_set_enabled(uint8_t en)
{
    s_en = en ? 1 : 0;
    reset_state();
    BTDSP_LOG("dsp %s", s_en ? "ON" : "OFF");
}

uint8_t bt_uplink_dsp_enabled(void)
{
    return s_en ? 1 : 0;
}

static int cmd_btvdsp(int argc, char **argv)
{
    if (argc >= 2) {
        if (argv[1][0] == '0')
            bt_uplink_dsp_set_enabled(0);
        else
            bt_uplink_dsp_set_enabled(1);
    }
    BTDSP_LOG("state=%s fs=%u", s_en ? "ON" : "OFF", (unsigned)s_fs);
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_btvdsp, btvdsp, bt voice uplink DSP 0/1);