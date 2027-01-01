#include "air_mouse_filter.h"
#include "air_mouse_algo.h"

/* 2*pi，避免依赖 M_PI */
#define AM_TWO_PI 6.28318530718f
#define AM_DT_MIN 0.001f
#define AM_DT_MAX 0.050f

static float am_fabs(float x)
{
    return (x < 0.0f) ? -x : x;
}

/* 一阶低通权重 alpha = dt / (tau + dt), tau = 1/(2*pi*fc) */
static float am_alpha_for_cutoff(float cutoff_hz, float dt)
{
    if (!(cutoff_hz > 0.01f))
        cutoff_hz = 0.01f;
    float tau = 1.0f / (AM_TWO_PI * cutoff_hz);
    return dt / (tau + dt);
}

void am_oneeuro_init(am_oneeuro_t *f, float min_cutoff, float beta,
                     float d_cutoff, float max_cutoff)
{
    if (!f)
        return;
    f->min_cutoff = min_cutoff;
    f->beta = beta;
    f->speed_deadband = 0.0f;
    f->d_cutoff = d_cutoff;
    f->max_cutoff = max_cutoff;
    am_oneeuro_reset(f);
}

void am_oneeuro_reset(am_oneeuro_t *f)
{
    if (!f)
        return;
    f->prev_x = 0.0f;
    f->prev_y = 0.0f;
    f->raw_prev_x = 0.0f;
    f->raw_prev_y = 0.0f;
    f->dx_prev = 0.0f;
    f->dy_prev = 0.0f;
    f->inited = 0;
}

static float am_oneeuro_axis(float x, float *prev, float *raw_prev, float *dprev,
                             float min_cutoff, float beta, float speed_deadband,
                             float d_cutoff, float max_cutoff, float dt)
{
    /* 标准 1€（Casiez 2012）：速度估计用原始输入差分 x[n]-x[n-1]。
     * 旧实现用 x[n]-滤波输出 y[n-1]，稳态运动时 x-y≈tau*v，差分被放大 tau/dt 倍，
     * 截止频率被虚高打开、动态中反而放进手抖；改回原始差分后静止/慢速更稳,
     * 快速换向仍有真实速度把截止频率抬起来，不增加换向滞后。 */
    float dx = (x - *raw_prev) / dt;
    float a_d = am_alpha_for_cutoff(d_cutoff, dt);
    float edx = a_d * dx + (1.0f - a_d) * (*dprev);
    /* 速度门限（speed_deadband）：手部 8~13Hz 微颤/传感器噪声会让 |edx| 常年有
     * 10~25 dps/s，直接乘 beta 会把截止频率一直顶在 5~6Hz（实测 11Hz 只衰减到
     * 0.5，降 fc_min 也没用）。这里只对超过门限的那部分速度开截止：微颤不抬阀，
     * 真正快速挥手（edx 常 >100 dps/s）仍能迅速把截止推到几十 Hz，保持跟手。 */
    float e = am_fabs(edx) - speed_deadband;
    if (e < 0.0f)
        e = 0.0f;
    float cutoff = min_cutoff + beta * e;
    if (cutoff > max_cutoff)
        cutoff = max_cutoff;
    float a = am_alpha_for_cutoff(cutoff, dt);
    float y = a * x + (1.0f - a) * (*prev);
    *prev = y;
    *raw_prev = x;
    *dprev = edx;
    return y;
}

void am_oneeuro_step(am_oneeuro_t *f, float x, float y, float dt,
                     float *out_x, float *out_y)
{
    if (!f) {
        if (out_x) *out_x = x;
        if (out_y) *out_y = y;
        return;
    }
    if (!(dt > AM_DT_MIN))
        dt = AM_DT_MIN;
    if (dt > AM_DT_MAX)
        dt = AM_DT_MAX;

    if (!f->inited) {
        f->prev_x = x;
        f->prev_y = y;
        f->raw_prev_x = x;
        f->raw_prev_y = y;
        f->dx_prev = 0.0f;
        f->dy_prev = 0.0f;
        f->inited = 1;
    } else {
        f->prev_x = am_oneeuro_axis(x, &f->prev_x, &f->raw_prev_x, &f->dx_prev,
                                    f->min_cutoff, f->beta, f->speed_deadband,
                                    f->d_cutoff, f->max_cutoff, dt);
        f->prev_y = am_oneeuro_axis(y, &f->prev_y, &f->raw_prev_y, &f->dy_prev,
                                    f->min_cutoff, f->beta, f->speed_deadband,
                                    f->d_cutoff, f->max_cutoff, dt);
    }
    if (out_x) *out_x = f->prev_x;
    if (out_y) *out_y = f->prev_y;
}

void am_radial_deadzone(float x, float y, am_radial_dz_t *dz,
                        float enter, float exit,
                        float *out_x, float *out_y)
{
    float ox = 0.0f, oy = 0.0f;
    float mag2 = x * x + y * y;
    float enter2 = enter * enter;
    float exit2 = exit * exit;
    uint8_t active = dz ? dz->active : 0;

    if (!active) {
        if (mag2 >= enter2)
            active = 1;
    } else {
        if (mag2 <= exit2)
            active = 0;
    }

    if (active) {
        float mag = am_sqrt_approx(mag2);
        if (mag > exit) {
            float scale = (mag - exit) / mag;
            ox = x * scale;
            oy = y * scale;
        } else {
            active = 0;
        }
    }

    if (dz)
        dz->active = active;
    if (out_x) *out_x = ox;
    if (out_y) *out_y = oy;
}